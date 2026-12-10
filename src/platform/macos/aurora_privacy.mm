/**
 * @file src/platform/macos/aurora_privacy.mm
 * @brief Local AppKit curtain and ScreenCaptureKit exclusion for Aurora.
 */
#include "aurora_privacy.h"
#include "aurora_privacy_artwork.h"
#include "aurora_virtual_monitor.h"
#include "sc_capture.h"

#import <AppKit/AppKit.h>
#import <dispatch/dispatch.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <future>
#include <libproc.h>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <unistd.h>

#include "aurora_privacy_coverage.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/utility.h"

namespace aurora_privacy {
  using namespace std::chrono_literals;

  struct capture_t {
    std::atomic<bool> captured {false};
    CGDirectDisplayID display {};
    SCCapture *stream {};
    CMSampleBufferRef first_frame {};

    ~capture_t() {
      [stream stop];
      if (first_frame) CFRelease(first_frame);
    }
  };

  struct session_t {
    coverage::capture_lifetime lifetime;
    std::atomic<bool> armed {false};
    std::atomic<bool> cleanup_started {false};
    std::atomic<uint64_t> topology_revision {};
    std::atomic<uint64_t> confirmed_topology {};
    std::promise<void> removed;  ///< Signaled after AppKit closes the curtain.
    std::shared_future<void> removal = removed.get_future().share();
    uint64_t generation {};
    std::vector<CGWindowID> window_ids;
    std::mutex capture_mutex;
    capture_ptr capture;
  };

  namespace {
    std::mutex session_mutex;
    std::weak_ptr<session_t> reserved_session;
    uint64_t next_generation {};

    // Read and mutate these only on the AppKit main thread.
    struct curtain_window {
      CGDirectDisplayID display;
      NSWindow *window;
      NSView *artwork = nil;
    };
    std::vector<curtain_window> curtains;
    std::weak_ptr<session_t> curtain_session;
    uint64_t curtain_generation {};
    bool observing_display_changes = false;

    bool confirm_curtain(const session_ptr &session);

    void recheck_display_coverage(bool configuration_complete = true) {
      session_ptr session;
      {
        std::lock_guard lock {session_mutex};
        session = reserved_session.lock();
      }
      if (!session || !session->armed || !session->lifetime.valid()) return;
      const auto revision = session->topology_revision.fetch_add(1) + 1;
      if (!configuration_complete) return;
      dispatch_async(dispatch_get_main_queue(), ^{
        if (revision != session->topology_revision || !session->lifetime.valid()) return;
        if (confirm_curtain(session)) session->confirmed_topology = revision;
        else session->lifetime.invalidate();
      });
    }

    void display_reconfigured(CGDirectDisplayID, CGDisplayChangeSummaryFlags flags, void *) {
      recheck_display_coverage(!(flags & kCGDisplayBeginConfigurationFlag));
    }

    CGDirectDisplayID capture_display(std::string_view configured) {
      auto display = CGMainDisplayID();
      if (!configured.empty()) {
        const auto end = configured.data() + configured.size();
        const auto result = std::from_chars(configured.data(), end, display);
        if (result.ec != std::errc {} || result.ptr != end) return kCGNullDirectDisplay;
      }
      return display && CGDisplayIsActive(display) && !CGDisplayIsAsleep(display) && !CGDisplayIsInMirrorSet(display) ?
        display : kCGNullDirectDisplay;
    }

    CGDirectDisplayID screen_id(NSScreen *screen) {
      return [screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
    }

    NSArray<NSScreen *> *coverable_screens() {
      const auto owned_virtual = [](CGDirectDisplayID id) {
        return CGDisplayVendorNumber(id) == 0x4155 && CGDisplayModelNumber(id) == 0xA701 &&
          display_device::aurora_virtual_monitor_t::owns_capture_id(id);
      };
      NSArray<NSScreen *> *screens = NSScreen.screens;
      CGDirectDisplayID active[64] {};
      uint32_t count {};
      if (CGGetActiveDisplayList(64, active, &count) != kCGErrorSuccess || count >= 64) return nil;
      NSMutableArray<NSScreen *> *physical = [NSMutableArray array];
      for (NSScreen *screen in screens) {
        const auto id = screen_id(screen);
        if (owned_virtual(id)) continue;
        if (!id || std::find(active, active + count, id) == active + count ||
            CGDisplayIsInMirrorSet(id) || NSIsEmptyRect(screen.frame)) return nil;
        [physical addObject:screen];
      }
      const auto expected = std::count_if(active, active + count, [&](auto id) { return !owned_virtual(id); });
      return physical.count && physical.count == static_cast<NSUInteger>(expected) ? physical : nil;
    }

    /** @brief Recheck the identity, opacity, layer and bounds of the existing AppKit window. */
    bool curtain_matches(const session_ptr &session) {
      NSArray<NSScreen *> *screens = coverable_screens();
      if (!session->lifetime.valid() || curtain_generation != session->generation ||
          !screens || screens.count != curtains.size()) return false;
      for (NSScreen *screen in screens) {
        const auto id = screen_id(screen);
        const auto cover = std::ranges::find(curtains, id, &curtain_window::display);
        if (cover == curtains.end()) return false;
        NSWindow *window = cover->window;
        if (!window.isVisible || !window.isOpaque || window.alphaValue != 1 ||
            window.level != CGWindowLevelForKey(kCGMaximumWindowLevelKey) || !NSContainsRect(window.frame, screen.frame) ||
            std::ranges::find(session->window_ids, static_cast<CGWindowID>(window.windowNumber)) == session->window_ids.end()) return false;
      }
      return true;
    }

    /** @brief Verify each curtain against a shared WindowServer snapshot. */
    coverage::result inspect_curtain(const session_ptr &session) {
      if (!curtain_matches(session)) return coverage::result::unconfirmed;

      const auto options = static_cast<CGWindowListOption>(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements);
      NSArray<NSDictionary *> *windows = CFBridgingRelease(CGWindowListCopyWindowInfo(options, kCGNullWindowID));
      const auto level = CGWindowLevelForKey(kCGMaximumWindowLevelKey);
      const auto display_bounds = [](CGDirectDisplayID display) {
        const auto bounds = CGDisplayBounds(display);
        return coverage::rect_t {bounds.origin.x, bounds.origin.y, bounds.size.width, bounds.size.height};
      };
      std::vector<coverage::window_t> observed;
      auto remaining_ids = session->window_ids;
      for (NSDictionary *info in windows) {
        NSNumber *id_value = info[(__bridge NSString *) kCGWindowNumber];
        NSNumber *pid = info[(__bridge NSString *) kCGWindowOwnerPID];
        NSNumber *layer = info[(__bridge NSString *) kCGWindowLayer];
        NSNumber *alpha = info[(__bridge NSString *) kCGWindowAlpha];
        NSDictionary *rect = info[(__bridge NSString *) kCGWindowBounds];
        CGRect bounds {};
        if (!id_value || !pid || !layer || !alpha || !rect ||
            !CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef) rect, &bounds)) {
          return coverage::result::unconfirmed;
        }
        auto &candidate = observed.emplace_back(coverage::window_t {
          id_value.unsignedIntValue, pid.longLongValue, layer.longLongValue, alpha.doubleValue,
          {bounds.origin.x, bounds.origin.y, bounds.size.width, bounds.size.height}
        });
        std::erase(remaining_ids, candidate.id);
        if (remaining_ids.empty()) break;
        if (std::ranges::any_of(curtains, [&](const auto &cover) {
          return coverage::top_status_window(candidate, display_bounds(cover.display));
        })) {
          char path[PROC_PIDPATHINFO_MAXSIZE] {};
          if (proc_pidpath(pid.intValue, path, sizeof(path)) > 0) {
            candidate.owned_by_window_server = std::string_view(path) ==
              "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/WindowServer";
          }
        }
      }
      if (!remaining_ids.empty()) return coverage::result::unconfirmed;

      auto all = coverage::result::covered;
      for (const auto &cover : curtains) {
        const auto result = coverage::inspect(observed, static_cast<CGWindowID>(cover.window.windowNumber),
          getpid(), level, display_bounds(cover.display));
        if (result == coverage::result::unconfirmed) return result;
        if (result == coverage::result::same_layer_overlap) all = result;
      }
      return all;
    }

    /** @brief Confirm initial coverage, reordering the same window once on a known same-layer conflict. */
    bool confirm_curtain(const session_ptr &session) {
      @autoreleasepool {
        const auto started = coverage::clock::now();
        const bool covered = coverage::confirm(
          [&] { return inspect_curtain(session); },
          [&] {
            if (session->lifetime.valid()) {
              for (const auto &cover : curtains) [cover.window orderFrontRegardless];
            }
          }
        );
        if (!covered || !session->lifetime.valid() || !coverage::fresh(started, coverage::clock::now())) {
          return false;
        }
        return true;
      }
    }

    void invalidate_curtain() {
      if (const auto session = curtain_session.lock()) {
        session->lifetime.invalidate();
      }
    }

    /** @brief Order out and close the owning curtain on the AppKit thread. */
    void remove_curtain(uint64_t generation) {
      if (curtain_generation == generation) {
        for (const auto &cover : curtains) {
          [cover.window orderOut:nil];
          [cover.window close];
        }
        curtains.clear();
        curtain_session.reset();
        curtain_generation = 0;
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
                curtain_generation == generation && session && session->lifetime.valid()) {
              for (auto &cover : curtains) {
                NSView *content = cover.window.contentView;
                [cover.artwork removeFromSuperview];
                cover.artwork = image ? create_artwork_view(content.bounds, image) : nil;
                if (cover.artwork) [content addSubview:cover.artwork];
                else [content setNeedsDisplay:YES];
              }
            }
            if (image) CGImageRelease(image);
          });
        }
      });
    }

    bool show_curtain(const session_ptr &session, const std::string &configured_display) {
      if (!session->lifetime.valid() || !curtains.empty() || !observing_display_changes || !CGPreflightScreenCaptureAccess()) {
        return false;
      }
      NSArray<NSScreen *> *screens = coverable_screens();
      const auto display = capture_display(configured_display);
      if (!screens || !display) return false;

      std::vector<curtain_window> pending;
      std::vector<CGWindowID> window_ids;
      pending.reserve(screens.count);
      window_ids.reserve(screens.count);
      auto close_pending = util::fail_guard([&] {
        for (const auto &cover : pending) {
          [cover.window orderOut:nil];
          [cover.window close];
        }
      });
      for (NSScreen *screen in screens) {
        NSWindow *window = [[NSWindow alloc] initWithContentRect:screen.frame
                                                     styleMask:NSWindowStyleMaskBorderless
                                                       backing:NSBackingStoreBuffered
                                                         defer:NO];
        pending.push_back({screen_id(screen), window});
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

        if (!session->lifetime.valid() || !window.isVisible || window.windowNumber <= 0 || !NSContainsRect(window.frame, screen.frame)) {
          return false;
        }
        window_ids.push_back(static_cast<CGWindowID>(window.windowNumber));
      }
      close_pending.disable();
      session->window_ids = std::move(window_ids);
      curtains = std::move(pending);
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
    SCContentFilter *create_filter(const session_ptr &session, CGDirectDisplayID id, coverage::clock::time_point deadline) {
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
        if (candidate.displayID == id) {
          display = candidate;
          break;
        }
      }
      if (!display) {
        return nil;
      }
      // The window ID selects the SCK exclusion. WindowServer independently checks its
      // process, bounds, layer and coverage before capture and while the curtain is active.
      NSMutableArray<SCWindow *> *excluded = [[NSMutableArray alloc] init];
      for (SCWindow *window in shareable.windows) {
        if (std::ranges::find(session->window_ids, window.windowID) != session->window_ids.end()) {
          [excluded addObject:window];
        }
      }
      if (excluded.count == session->window_ids.size()) {
        return [[SCContentFilter alloc] initWithDisplay:display excludingWindows:excluded];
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
                                                            object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *) {
        recheck_display_coverage();
      }];
      auto space_observer = [workspace_notifications addObserverForName:NSWorkspaceActiveSpaceDidChangeNotification
                                                                object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *) {
        if (const auto session = curtain_session.lock(); session && session->lifetime.valid() &&
            curtain_generation == session->generation) {
          for (const auto &cover : curtains) [cover.window orderFrontRegardless];
        }
      }];
      auto session_observer = [workspace_notifications addObserverForName:NSWorkspaceSessionDidResignActiveNotification
                                                                  object:nil queue:NSOperationQueue.mainQueue usingBlock:invalidate];
      auto sleep_observer = [workspace_notifications addObserverForName:NSWorkspaceWillSleepNotification
                                                                object:nil queue:NSOperationQueue.mainQueue usingBlock:invalidate];
      NSTimer *timer = [NSTimer timerWithTimeInterval:0.05 repeats:YES block:^(NSTimer *) {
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
    return CGPreflightScreenCaptureAccess() && capture_display(selected_display);
  }

  capture_ptr prepare_capture(const session_ptr &session, CGDirectDisplayID display, int width, int height, int fps,
                              bool show_cursor, std::chrono::milliseconds timeout) {
    @autoreleasepool {
      if (!session || !session->lifetime.valid() || !display || width <= 0 || height <= 0 ||
          width % 2 || height % 2 || fps <= 0 || fps > INT32_MAX / 10 || timeout <= 0ms) return {};
      const auto deadline = coverage::clock::now() + timeout;
      auto filter = create_filter(session, display, deadline);
      if (!filter && session->lifetime.valid() && remaining(deadline, 50ms) == 50ms) {
        std::this_thread::sleep_for(50ms);
        filter = create_filter(session, display, deadline);
      }
      if (!filter || !wait_for_initial_coverage(session, deadline)) return {};

      auto capture = std::make_shared<capture_t>();
      capture->display = display;
      capture->stream = [[SCCapture alloc] initWithFilter:filter width:width height:height frameRate:fps
                                                 pixelFormat:kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange showsCursor:show_cursor];
      if (![capture->stream startWithin:remaining(deadline, 3s).count()]) return {};
      capture->first_frame = [capture->stream copyLatestSampleBufferWaiting:remaining(deadline, 1s).count()];
      const auto image = capture->first_frame ? CMSampleBufferGetImageBuffer(capture->first_frame) : nullptr;
      if (coverage::clock::now() >= deadline || !image || CVPixelBufferGetWidth(image) != static_cast<size_t>(width) ||
          CVPixelBufferGetHeight(image) != static_cast<size_t>(height) ||
          CVPixelBufferGetPixelFormatType(image) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
          !wait_for_initial_coverage(session, deadline) || [capture->stream failed]) return {};
      return capture;
    }
  }

  bool activate_capture(const session_ptr &session, const capture_ptr &capture, const std::function<bool()> &commit_target) {
    if (!session || !capture) return false;
    const std::lock_guard lock {session->capture_mutex};
    if (!session->lifetime.valid() || session->topology_revision != session->confirmed_topology.load() ||
        [capture->stream failed] || (commit_target && !commit_target())) return false;
    session->capture = capture;
    return true;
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

      const auto capture = prepare_capture(session, capture_display(selected_display), width, height, fps, show_cursor,
        std::chrono::duration_cast<std::chrono::milliseconds>(remaining(deadline, timeout)));
      if (!activate_capture(session, capture)) {
        BOOST_LOG(warning) << "Aurora privacy could not verify the curtain and a filtered frame";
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
    if (const auto capture = current_capture(session)) [capture->stream stop];
    const auto owned = session;
    dispatch_async(dispatch_get_main_queue(), ^{
      remove_curtain(owned->generation);
      const std::lock_guard lock {session_mutex};
      if (reserved_session.lock() == owned) {
        reserved_session.reset();
      }
      owned->armed = false;
      owned->removed.set_value();
    });
  }

  bool wait_released(const session_ptr &session, std::chrono::milliseconds timeout) {
    return session && session->removal.wait_for(timeout) == std::future_status::ready;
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
    const auto capture = current_capture(session);
    return capture && ![capture->stream failed] && session->lifetime.valid();
  }

  bool capture_ready(const session_ptr &session) {
    const auto capture = current_capture(session);
    return capture && capture->captured && healthy(session);
  }

  void confirm_capture(const capture_ptr &capture) {
    capture->captured = true;
  }

  capture_ptr current_capture(const session_ptr &session) {
    if (!session) return {};
    const std::lock_guard lock {session->capture_mutex};
    return session->capture;
  }

  bool frames_allowed(const session_ptr &session, const capture_ptr &capture) {
    return session->lifetime.valid() && session->topology_revision == session->confirmed_topology.load() &&
      current_capture(session) == capture && ![capture->stream failed];
  }

  CGDirectDisplayID display_id(const capture_ptr &capture) {
    return capture->display;
  }

  CMSampleBufferRef copy_first_frame(const capture_ptr &capture) {
    return capture->first_frame ? (CMSampleBufferRef) CFRetain(capture->first_frame) : nullptr;
  }

  CMSampleBufferRef copy_frame(const capture_ptr &capture, std::chrono::nanoseconds timeout) {
    return [capture->stream copyLatestSampleBufferWaiting:timeout.count()];
  }
}
