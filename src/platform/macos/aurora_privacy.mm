/**
 * @file src/platform/macos/aurora_privacy.mm
 * @brief Local AppKit curtain and ScreenCaptureKit exclusion for Aurora.
 */
#include "aurora_privacy.h"
#include "aurora_privacy_artwork.h"
#include "sc_capture.h"

#import <AppKit/AppKit.h>
#import <dispatch/dispatch.h>

#include <algorithm>
#include <atomic>
#include <future>
#include <libproc.h>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <unistd.h>

#include "aurora_privacy_coverage.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/utility.h"

namespace aurora_privacy {
  using namespace std::chrono_literals;

  struct session_t {
    coverage::capture_lifetime lifetime;
    std::atomic<bool> armed {false};
    std::atomic<bool> captured {false};
    std::atomic<bool> cleanup_started {false};
    std::promise<bool> removed;
    std::shared_future<bool> removal = removed.get_future().share();
    uint64_t generation {};
    CGDirectDisplayID display {};
    CGWindowID window {};
    std::atomic<coverage::clock::time_point> last_coverage {coverage::clock::time_point {}};  ///< Start time of the latest verified WindowServer snapshot.
    SCCapture *capture {};
    CMSampleBufferRef first_frame {};

    ~session_t() {
      if (first_frame) {
        CFRelease(first_frame);
      }
    }
  };

  namespace {
    std::mutex session_mutex;
    std::weak_ptr<session_t> reserved_session;
    uint64_t next_generation {};

    // Read and mutate these only on the AppKit main thread.
    NSWindow *curtain;
    NSView *curtain_artwork;
    std::weak_ptr<session_t> curtain_session;
    uint64_t curtain_generation {};
    bool observing_display_changes = false;

    void display_reconfigured(CGDirectDisplayID, CGDisplayChangeSummaryFlags, void *) {
      std::lock_guard lock {session_mutex};
      if (auto session = reserved_session.lock()) {
        session->lifetime.invalidate();
      }
    }

    bool has_single_builtin_display(CGDirectDisplayID display) {
      CGDirectDisplayID displays[2] {};
      uint32_t count {};
      return display != kCGNullDirectDisplay &&
             CGGetOnlineDisplayList(2, displays, &count) == kCGErrorSuccess && count == 1 &&
             displays[0] == display && CGDisplayIsBuiltin(display) && CGDisplayIsActive(display) &&
             !CGDisplayIsAsleep(display) && !CGDisplayIsInMirrorSet(display);
    }

    /** @brief Recheck the identity, opacity, layer and bounds of the existing AppKit window. */
    bool curtain_matches(const session_ptr &session) {
      if (!session->lifetime.valid() || curtain_generation != session->generation || !curtain.isVisible || !curtain.isOpaque ||
          curtain.alphaValue != 1 || curtain.windowNumber != session->window ||
          curtain.level != CGWindowLevelForKey(kCGMaximumWindowLevelKey) || !has_single_builtin_display(session->display)) {
        return false;
      }
      NSArray<NSScreen *> *screens = NSScreen.screens;
      NSScreen *screen = screens.firstObject;
      return screens.count == 1 && [screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue] == session->display &&
             NSEqualRects(curtain.frame, screen.frame);
    }

    /** @brief Verify the current curtain and any intersecting windows in front of it. */
    coverage::result inspect_curtain(const session_ptr &session) {
      if (!curtain_matches(session)) {
        BOOST_LOG(debug) << "Aurora privacy curtain AppKit state changed: valid=" << session->lifetime.valid()
                         << ", visible=" << static_cast<bool>(curtain.isVisible) << ", opaque=" << static_cast<bool>(curtain.isOpaque)
                         << ", alpha=" << curtain.alphaValue << ", level=" << curtain.level
                         << ", window=" << curtain.windowNumber << ", generation=" << curtain_generation;
        return coverage::result::unconfirmed;
      }

      const auto options = static_cast<CGWindowListOption>(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements);
      NSArray<NSDictionary *> *windows = CFBridgingRelease(CGWindowListCopyWindowInfo(options, kCGNullWindowID));
      const auto bounds = CGDisplayBounds(session->display);
      const coverage::rect_t display {bounds.origin.x, bounds.origin.y, bounds.size.width, bounds.size.height};
      const auto level = CGWindowLevelForKey(kCGMaximumWindowLevelKey);
      std::vector<coverage::window_t> observed;
      for (NSDictionary *info in windows) {
        NSNumber *id_value = info[(__bridge NSString *) kCGWindowNumber];
        NSNumber *pid = info[(__bridge NSString *) kCGWindowOwnerPID];
        NSNumber *layer = info[(__bridge NSString *) kCGWindowLayer];
        NSNumber *alpha = info[(__bridge NSString *) kCGWindowAlpha];
        NSDictionary *rect = info[(__bridge NSString *) kCGWindowBounds];
        CGRect bounds {};
        if (!id_value || !pid || !layer || !alpha || !rect ||
            !CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef) rect, &bounds)) {
          BOOST_LOG(debug) << "Aurora privacy couldn't read WindowServer metadata ahead of the curtain";
          return coverage::result::unconfirmed;
        }
        observed.push_back({
          id_value.unsignedIntValue, pid.longLongValue, layer.longLongValue, alpha.doubleValue,
          {bounds.origin.x, bounds.origin.y, bounds.size.width, bounds.size.height}
        });
        if (observed.back().id == session->window) {
          break;
        }
        auto &candidate = observed.back();
        if (coverage::recording_indicator_geometry(candidate, display, level)) {
          char path[PROC_PIDPATHINFO_MAXSIZE] {};
          if (proc_pidpath(pid.intValue, path, sizeof(path)) > 0) {
            candidate.owned_by_window_server = std::string_view(path) ==
              "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/WindowServer";
          }
        }
      }
      const auto result = coverage::inspect(observed, session->window, getpid(), level, display);
      if (result != coverage::result::covered) {
        if (observed.empty() || observed.back().id != session->window) {
          BOOST_LOG(debug) << "Aurora privacy curtain absent from the on-screen window snapshot";
        } else {
          const auto &own = observed.back();
          BOOST_LOG(debug) << "Aurora privacy curtain metadata: pid=" << own.owner_pid << ", layer=" << own.layer
                           << ", alpha=" << own.alpha << ", bounds=" << own.bounds.x << ',' << own.bounds.y << ','
                           << own.bounds.width << ',' << own.bounds.height;
          for (const auto &window : observed) {
            if (window.id == session->window) break;
            if (window.alpha > 0 && coverage::overlaps(window.bounds, display) &&
                !(window.owned_by_window_server && coverage::recording_indicator_geometry(window, display, level))) {
              BOOST_LOG(debug) << "Aurora privacy overlapping window: pid=" << window.owner_pid << ", layer=" << window.layer
                               << ", alpha=" << window.alpha << ", bounds=" << window.bounds.x << ',' << window.bounds.y
                               << ',' << window.bounds.width << ',' << window.bounds.height;
            }
          }
        }
      }
      return result;
    }

    /** @brief Reorder the same window once on a known same-level conflict and refresh the confirmation. */
    bool confirm_curtain(const session_ptr &session) {
      @autoreleasepool {
        const auto started = coverage::clock::now();
        const bool covered = coverage::confirm(
          [&] { return inspect_curtain(session); },
          [&] {
            if (session->lifetime.valid()) {
              BOOST_LOG(debug) << "Aurora privacy reordering the same curtain window " << session->window;
              [curtain orderFrontRegardless];
            }
          }
        );
        if (!covered || !session->lifetime.valid() || !coverage::fresh(started, coverage::clock::now())) {
          return false;
        }
        session->last_coverage = started;
        return true;
      }
    }

    void invalidate_curtain() {
      if (const auto session = curtain_session.lock()) {
        session->lifetime.invalidate();
      }
    }

    /** @brief Close the owning curtain; the release worker verifies it is off screen. */
    void remove_curtain(uint64_t generation) {
      if (curtain_generation == generation) {
        [curtain orderOut:nil];
        [curtain close];
        curtain = nil;
        curtain_artwork = nil;
        curtain_session.reset();
        curtain_generation = 0;
      }
    }

    /** @brief Check that the removed window is absent from the on-screen WindowServer snapshot. */
    bool curtain_is_gone(CGWindowID window) {
      if (!window) return true;
      @autoreleasepool {
        NSArray<NSDictionary *> *windows = CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID));
        if (!windows) return false;
        for (NSDictionary *info in windows) {
          NSNumber *number = info[(__bridge NSString *) kCGWindowNumber];
          if (!number || number.unsignedIntValue == window) return false;
        }
        return true;
      }
    }

    /**
     * @brief Load optional artwork off the AppKit thread and install it on the owning curtain.
     * @param generation The curtain generation that requested the artwork.
     * @param reset Whether to clear the custom artwork and show the standard curtain.
     */
    void load_curtain_artwork(uint64_t generation, bool reset = false) {
      // Keep UI updates in request order even when one image takes longer to decode.
      static dispatch_queue_t artwork_queue = dispatch_queue_create_with_target(
        "org.aurora.privacy-artwork", DISPATCH_QUEUE_SERIAL, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
      dispatch_async(artwork_queue, ^{
        @autoreleasepool {
          const auto image = reset ? nullptr : load_artwork(platf::aurora_profile());
          if (!image && !reset) {
            return;
          }
          dispatch_async(dispatch_get_main_queue(), ^{
            if (const auto session = curtain_session.lock();
                curtain_generation == generation && session && session->lifetime.valid() && curtain.isVisible) {
              NSView *content = curtain.contentView;
              if (image) {
                NSView *replacement = create_artwork_view(content.bounds, image);
                if (curtain_artwork) {
                  [content replaceSubview:curtain_artwork with:replacement];
                } else {
                  [content addSubview:replacement];
                }
                curtain_artwork = replacement;
              } else {
                [curtain_artwork removeFromSuperview];
                curtain_artwork = nil;
                [content setNeedsDisplay:YES];
              }
            }
            if (image) CGImageRelease(image);
          });
        }
      });
    }

    bool show_curtain(const session_ptr &session, const std::string &configured_display) {
      if (!session->lifetime.valid() || curtain || !observing_display_changes || !CGPreflightScreenCaptureAccess()) {
        return false;
      }
      NSArray<NSScreen *> *screens = NSScreen.screens;
      const auto display = CGMainDisplayID();
      if (screens.count != 1 || !has_single_builtin_display(display) ||
          (!configured_display.empty() && configured_display != std::to_string(display))) {
        return false;
      }

      NSScreen *screen = screens.firstObject;
      if ([screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue] != display ||
          NSIsEmptyRect(screen.frame)) {
        return false;
      }

      NSWindow *window = [[NSWindow alloc] initWithContentRect:screen.frame
                                                   styleMask:NSWindowStyleMaskBorderless
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
      window.releasedWhenClosed = NO;
      window.opaque = YES;
      window.backgroundColor = NSColor.blackColor;
      window.hasShadow = NO;
      window.ignoresMouseEvents = YES;
      window.hidesOnDeactivate = NO;
      window.level = CGWindowLevelForKey(kCGMaximumWindowLevelKey);
      window.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                  NSWindowCollectionBehaviorFullScreenAuxiliary |
                                  NSWindowCollectionBehaviorStationary |
                                  NSWindowCollectionBehaviorIgnoresCycle;
      [window orderFrontRegardless];

      if (!session->lifetime.valid() || !window.isVisible || window.windowNumber <= 0 || !NSEqualRects(window.frame, screen.frame)) {
        [window orderOut:nil];
        return false;
      }
      session->display = display;
      session->window = static_cast<CGWindowID>(window.windowNumber);
      curtain = window;
      curtain_generation = session->generation;
      curtain_session = session;
      load_curtain_artwork(session->generation);
      return true;
    }

    /** @brief Use the smaller of the operation budget and the time remaining for activation. */
    std::chrono::nanoseconds remaining(coverage::clock::time_point deadline, std::chrono::nanoseconds limit) {
      return std::clamp(std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - coverage::clock::now()), 0ns, limit);
    }

    /**
     * @brief Verify the curtain before requesting frames from the filtered stream.
     * @param session The session that owns the visible curtain.
     * @param deadline The overall activation deadline.
     * @return Whether WindowServer confirmed complete coverage within the verification budget.
     */
    bool wait_for_initial_coverage(const session_ptr &session, coverage::clock::time_point deadline) {
      const auto verification_deadline = std::min(deadline, coverage::clock::now() + 1s);
      return coverage::confirm_initial_coverage(
        [&] {
          const auto budget = remaining(verification_deadline, 1s);
          if (!session->lifetime.valid() || budget == 0ns) return false;
          const auto confirmation = std::make_shared<std::promise<bool>>();
          auto confirmed = confirmation->get_future();
          dispatch_async(dispatch_get_main_queue(), ^{
            confirmation->set_value(confirm_curtain(session));
          });
          return confirmed.wait_for(budget) == std::future_status::ready && confirmed.get() &&
                 session->lifetime.valid() && coverage::clock::now() < verification_deadline;
        },
        [&] {
          const auto pause = remaining(verification_deadline, 50ms);
          if (!session->lifetime.valid() || pause == 0ns) return false;
          std::this_thread::sleep_for(pause);
          return session->lifetime.valid() && coverage::clock::now() < verification_deadline;
        }
      );
    }

    /** @brief Select the capture display and exclude the curtain later verified by WindowServer. */
    SCContentFilter *create_filter(const session_ptr &session, coverage::clock::time_point deadline) {
      if (remaining(deadline, 3s) == 0ns) return nil;
      dispatch_semaphore_t ready = dispatch_semaphore_create(0);
      __block SCShareableContent *shareable;
      [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                                onScreenWindowsOnly:YES
                                                  completionHandler:^(SCShareableContent *content, NSError *error) {
        if (!error) {
          shareable = content;
        }
        dispatch_semaphore_signal(ready);
      }];
      if (dispatch_semaphore_wait(ready, dispatch_time(DISPATCH_TIME_NOW, remaining(deadline, 3s).count())) != 0 ||
          !session->lifetime.valid() || !shareable) {
        return nil;
      }

      SCDisplay *display = nil;
      for (SCDisplay *candidate in shareable.displays) {
        if (candidate.displayID == session->display) {
          display = candidate;
          break;
        }
      }
      if (!display) {
        return nil;
      }
      // The window ID selects the SCK exclusion. WindowServer independently checks its
      // process, bounds, layer and coverage before capture and while the curtain is active.
      for (SCWindow *window in shareable.windows) {
        if (window.windowID == session->window) {
          return [[SCContentFilter alloc] initWithDisplay:display excludingWindows:@[window]];
        }
      }
      // Some catalogs omit the individual curtain but still list its owning host.
      for (SCRunningApplication *application in shareable.applications) {
        if (application.processID == getpid()) {
          return [[SCContentFilter alloc] initWithDisplay:display excludingApplications:@[application] exceptingWindows:@[]];
        }
      }
      return nil;
    }
  }

  void run_main_loop(const std::function<bool()> &quitting) {
    @autoreleasepool {
      [NSApplication sharedApplication];
      [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
      observing_display_changes = CGDisplayRegisterReconfigurationCallback(display_reconfigured, nullptr) == kCGErrorSuccess;
      NSNotificationCenter *app_notifications = NSNotificationCenter.defaultCenter;
      NSNotificationCenter *workspace_notifications = NSWorkspace.sharedWorkspace.notificationCenter;
      auto invalidate = ^(NSNotification *) { invalidate_curtain(); };
      auto display_observer = [app_notifications addObserverForName:NSApplicationDidChangeScreenParametersNotification
                                                            object:nil queue:NSOperationQueue.mainQueue usingBlock:invalidate];
      auto space_observer = [workspace_notifications addObserverForName:NSWorkspaceActiveSpaceDidChangeNotification
                                                                object:nil queue:NSOperationQueue.mainQueue usingBlock:invalidate];
      auto session_observer = [workspace_notifications addObserverForName:NSWorkspaceSessionDidResignActiveNotification
                                                                  object:nil queue:NSOperationQueue.mainQueue usingBlock:invalidate];
      auto sleep_observer = [workspace_notifications addObserverForName:NSWorkspaceWillSleepNotification
                                                                object:nil queue:NSOperationQueue.mainQueue usingBlock:invalidate];
      NSTimer *timer = [NSTimer timerWithTimeInterval:0.05 repeats:YES block:^(NSTimer *) {
        if (const auto session = curtain_session.lock(); session && session->lifetime.valid()) {
          const auto last = session->last_coverage.load();
          const auto now = coverage::clock::now();
          if (!curtain_matches(session) ||
              (session->armed && last != coverage::clock::time_point {} &&
               (!coverage::fresh(last, now) || (now - last >= coverage::snapshot_interval && !confirm_curtain(session))))) {
            BOOST_LOG(warning) << "Aurora privacy could not confirm local curtain coverage";
            session->lifetime.invalidate();
          }
        }
        if (quitting()) {
          invalidate_curtain();
          [NSApp stop:nil];
          [NSApp postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                             location:NSZeroPoint modifierFlags:0 timestamp:0
                                         windowNumber:0 context:nil subtype:0 data1:0 data2:0]
                   atStart:NO];
        }
      }];
      [NSRunLoop.mainRunLoop addTimer:timer forMode:NSRunLoopCommonModes];
      if (!quitting()) {
        [NSApp run];
      }
      [timer invalidate];
      if (observing_display_changes) {
        CGDisplayRemoveReconfigurationCallback(display_reconfigured, nullptr);
        observing_display_changes = false;
      }
      [app_notifications removeObserver:display_observer];
      [workspace_notifications removeObserver:space_observer];
      [workspace_notifications removeObserver:session_observer];
      [workspace_notifications removeObserver:sleep_observer];
      // Keep the curtain ordered until workers have stopped. WindowServer removes
      // the window when the host exits, including on forced termination.
    }
  }

  bool supported(std::string_view selected_display) {
    const auto display = CGMainDisplayID();
    return CGPreflightScreenCaptureAccess() && has_single_builtin_display(display) &&
           (selected_display.empty() || selected_display == std::to_string(display));
  }

  session_ptr begin(std::string_view selected_display, int width, int height, int fps,
                    bool show_cursor, std::chrono::milliseconds timeout) {
    @autoreleasepool {
      if (width <= 0 || height <= 0 || width % 2 || height % 2 || fps <= 0 ||
          fps > INT32_MAX / 10 || timeout <= 0ms || !supported(selected_display)) {
        return {};
      }
      const auto deadline = coverage::clock::now() + timeout;

      auto session = std::make_shared<session_t>();
      {
        std::lock_guard lock {session_mutex};
        if (!reserved_session.expired()) {
          return {};
        }
        session->generation = ++next_generation;
        reserved_session = session;
      }
      auto cleanup = util::fail_guard([&]() { end(session); });
      auto result = std::make_shared<std::promise<bool>>();
      auto shown = result->get_future();
      const std::string configured_display {selected_display};
      dispatch_async(dispatch_get_main_queue(), ^{
        result->set_value(show_curtain(session, configured_display));
      });
      if (shown.wait_for(remaining(deadline, 2s)) != std::future_status::ready || !shown.get()) {
        BOOST_LOG(warning) << "Aurora privacy could not show the curtain on the selected display";
        return {};
      }

      SCContentFilter *filter = create_filter(session, deadline);
      if (!filter && session->lifetime.valid() && remaining(deadline, 50ms) == 50ms) {
        std::this_thread::sleep_for(50ms);
        filter = create_filter(session, deadline);
      }
      if (!filter || !session->lifetime.valid()) {
        BOOST_LOG(warning) << "Aurora privacy could not select a ScreenCaptureKit filter for its display and curtain";
        return {};
      }

      // The excluded ID must also be the opaque, unobstructed curtain seen by WindowServer.
      if (!wait_for_initial_coverage(session, deadline)) {
        BOOST_LOG(warning) << "Aurora privacy could not verify the excluded curtain within its activation budget";
        return {};
      }
      BOOST_LOG(debug) << "Aurora privacy verified excluded curtain window " << session->window;

      session->capture = [[SCCapture alloc] initWithFilter:filter width:width height:height frameRate:fps
                                               pixelFormat:kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange showsCursor:show_cursor];
      if (![session->capture startWithin:remaining(deadline, 3s).count()]) {
        BOOST_LOG(warning) << "Aurora privacy could not start the filtered capture";
        return {};
      }
      session->first_frame = [session->capture copyLatestSampleBufferWaiting:remaining(deadline, 1s).count()];
      const auto image = session->first_frame ? CMSampleBufferGetImageBuffer(session->first_frame) : nullptr;
      if (coverage::clock::now() >= deadline || !image || CVPixelBufferGetWidth(image) != static_cast<size_t>(width) ||
          CVPixelBufferGetHeight(image) != static_cast<size_t>(height) ||
          CVPixelBufferGetPixelFormatType(image) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
        BOOST_LOG(warning) << "Aurora privacy could not confirm a filtered frame at the negotiated format";
        return {};
      }

      // Starting ScreenCaptureKit can briefly change WindowServer's window list.
      // Check again before publishing a session or delivering any protected frames.
      if (!wait_for_initial_coverage(session, deadline) || !healthy(session)) {
        BOOST_LOG(warning) << "Aurora privacy could not confirm the curtain after filtered capture started";
        return {};
      }

      session->armed = true;
      cleanup.disable();
      return session;
    }
  }

  void end(const session_ptr &session) {
    if (!session || session->cleanup_started.exchange(true)) {
      return;
    }
    session->lifetime.invalidate();
    [session->capture stop];
    const auto owned = session;
    dispatch_async(dispatch_get_main_queue(), ^{
      remove_curtain(owned->generation);
      const auto window = owned->window;
      dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        const auto deadline = coverage::clock::now() + 750ms;
        auto removed = curtain_is_gone(window);
        while (!removed && coverage::clock::now() < deadline) {
          std::this_thread::sleep_for(10ms);
          removed = curtain_is_gone(window);
        }
        if (removed) {
          std::lock_guard lock {session_mutex};
          if (reserved_session.lock() == owned) {
            reserved_session.reset();
          }
          owned->armed = false;
        } else {
          BOOST_LOG(warning) << "Aurora privacy could not confirm that the curtain was removed";
        }
        owned->removed.set_value(removed);
      });
    });
  }

  bool request_release(const session_ptr &session) {
    if (!healthy(session) || !session->lifetime.request_release()) return false;
    end(session);
    return true;
  }

  bool wait_released(const session_ptr &session, std::chrono::milliseconds timeout) {
    return session && session->lifetime.release_requested() &&
           session->removal.wait_for(timeout) == std::future_status::ready && session->removal.get();
  }

  bool refresh_artwork(bool reset) {
    const auto session = current();
    if (!session || !session->lifetime.valid()) return false;
    load_curtain_artwork(session->generation, reset);
    return true;
  }

  session_ptr current() {
    std::lock_guard lock {session_mutex};
    auto session = reserved_session.lock();
    return session && session->armed ? session : nullptr;
  }

  bool healthy(const session_ptr &session) {
    if (!session || !session->lifetime.valid()) {
      return false;
    }
    const auto last = session->last_coverage.load();
    if (!coverage::fresh(last, coverage::clock::now())) {
      if (session->lifetime.invalidate()) {
        BOOST_LOG(warning) << "Aurora privacy curtain coverage confirmation expired";
      }
      return false;
    }
    if ([session->capture failed]) {
      session->lifetime.invalidate();
      return false;
    }
    return session->lifetime.valid();
  }

  bool capture_ready(const session_ptr &session) {
    return session && session->captured && healthy(session);
  }

  void confirm_capture(const session_ptr &session) {
    session->captured = true;
  }

  CGDirectDisplayID display_id(const session_ptr &session) {
    return session->display;
  }

  CMSampleBufferRef copy_first_frame(const session_ptr &session) {
    return healthy(session) && session->first_frame ?
      (CMSampleBufferRef) CFRetain(session->first_frame) : nullptr;
  }

  CMSampleBufferRef copy_frame(const session_ptr &session, std::chrono::nanoseconds timeout) {
    return [session->capture copyLatestSampleBufferWaiting:timeout.count()];
  }
}
