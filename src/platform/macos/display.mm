/**
 * @file src/platform/macos/display.mm
 * @brief Definitions for display capture on macOS.
 */

// standard includes
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>

// local includes
#include "src/config.h"
#include "src/display_device.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/platform/macos/av_img_t.h"
#include "src/platform/macos/av_video.h"
#include "src/platform/macos/misc.h"
#include "src/platform/macos/nv12_zero_device.h"
#ifdef AURORA_SUNSHINE_HOST
  #import <AppKit/NSEvent.h>
  #import <ApplicationServices/ApplicationServices.h>
  #include "src/platform/macos/aurora_capture_geometry.h"
  #include "src/platform/macos/aurora_capture_target.h"
  #include "src/platform/macos/aurora_virtual_monitor.h"
  #include "src/platform/aurora_session_safety.h"
  #import "src/platform/macos/sc_capture.h"
#endif
#ifdef AURORA_MACOS_PRIVACY_PREVIEW
  #include "src/platform/macos/aurora_privacy.h"
#endif

// Avoid conflict between AVFoundation and libavutil both defining AVMediaType
/**
 * @def AVMediaType
 * @brief Macro for AV media type.
 */
#define AVMediaType AVMediaType_FFmpeg
#include "src/video.h"
#undef AVMediaType

namespace platf {
  using namespace std::literals;

  namespace {
    std::optional<CGDirectDisplayID> parse_display_id(std::string_view display_name) {
      if (display_name.empty()) {
        return std::nullopt;
      }

      CGDirectDisplayID display_id {};
      const auto *const begin {display_name.data()};
      const auto *const end {display_name.data() + display_name.size()};
      const auto [ptr, ec] {std::from_chars(begin, end, display_id)};
      if (ec != std::errc {} || ptr != end) {
        return std::nullopt;
      }

      return display_id;
    }

    OSType videotoolbox_pixel_format(const video::config_t &config) {
      const auto colorspace {video::colorspace_from_client_config(config, false)};
      return colorspace.bit_depth == 10 ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    }
  }  // namespace

#ifdef AURORA_SUNSHINE_HOST
  namespace {
    constexpr auto exact_capture_name = "aurora:exact-display"sv;  ///< Capture entry distinct from the encoder probe name.
    // Moonlight orders left, middle, right, X1 and X2. Quartz orders left, right, middle, X1 and X2.
    constexpr std::array<CGMouseButton, 5> pointer_buttons {
      kCGMouseButtonLeft, kCGMouseButtonCenter, kCGMouseButtonRight, static_cast<CGMouseButton>(3), static_cast<CGMouseButton>(4)
    };

    /** @brief One immutable target revision plus its guarded capture readiness. */
    struct exact_target_t {
      CGDirectDisplayID id;
      mac_capture::geometry_t geometry;
      std::optional<std::uint32_t> virtual_serial;
      unsigned capture_fps = 0;  ///< Explicit cadence for an exact media reconfiguration.
      bool ready = false;
      bool failed = false;
      bool input_enabled = false;
      std::optional<mac_capture::point_t> pointer;  ///< Last valid remote Quartz point on this revision.
      std::array<bool, pointer_buttons.size()> buttons {};  ///< Quartz events already posted by this revision.
      int last_click_button = -1;
      int click_count = 0;
      std::chrono::steady_clock::time_point last_click {};
      mac_capture::point_t last_click_position {};
      double scroll_vertical = 0;
      double scroll_horizontal = 0;
      std::optional<CFUUIDBytes> display_uuid;
    };

    std::mutex exact_mutex;  ///< Protects the exclusive selection and readiness.
    const aurora_capture_target_t *exact_owner = nullptr;  ///< Session guard that owns the pin.
    std::shared_ptr<exact_target_t> exact_target;  ///< Never cleared implicitly on capture failure.
    std::shared_ptr<display_t> prepared_media_capture;  ///< Unconsumed capture owned by the current exact guard.

    /** @brief Read the actual active display geometry without a primary-display fallback. */
    std::optional<mac_capture::geometry_t> exact_geometry(CGDirectDisplayID id, const mac_capture::geometry_t *verified_virtual = nullptr) {
      if (!id || !CGDisplayIsOnline(id) || !CGDisplayIsActive(id) ||
          CGDisplayIsAsleep(id) || CGDisplayIsInMirrorSet(id)) {
        return std::nullopt;
      }
      const auto mode = CGDisplayCopyDisplayMode(id);
      const auto width = mode ? CGDisplayModeGetPixelWidth(mode) : 0;
      const auto height = mode ? CGDisplayModeGetPixelHeight(mode) : 0;
      if (mode) CGDisplayModeRelease(mode);
      const auto bounds = CGDisplayBounds(id);
      return mac_capture::capture_geometry(bounds.origin.x, bounds.origin.y, bounds.size.width, bounds.size.height,
        width, height, verified_virtual);
    }

    std::optional<CFUUIDBytes> display_uuid(CGDirectDisplayID id) {
      const auto uuid = CGDisplayCreateUUIDFromDisplayID(id);
      if (!uuid) return std::nullopt;
      const auto bytes = CFUUIDGetUUIDBytes(uuid);
      CFRelease(uuid);
      return bytes;
    }

    /** @brief Require exact lease evidence for a known or Aurora-branded virtual display. */
    std::shared_ptr<exact_target_t> prepare_exact_target(CGDirectDisplayID id, const aurora_capture_lease_check &owns_virtual,
      bool preflight_only = false) {
      if (!id ||
          !(preflight_only ? CGPreflightScreenCaptureAccess() : is_screen_capture_allowed())) {
        return {};
      }
      using display_device::aurora_virtual_monitor_t;
      const bool managed = aurora_virtual_monitor_t::owns_capture_id(id);
      const bool aurora_branded = CGDisplayVendorNumber(id) == 0x4155 && CGDisplayModelNumber(id) == 0xA701;
      std::optional<mac_capture::geometry_t> verified_virtual;
      std::optional<std::uint32_t> virtual_serial;
      if (owns_virtual) {
        if (!managed || !owns_virtual(id)) {
          return {};
        }
        const auto ready = aurora_virtual_monitor_t::enumerate_owned();
        if (!ready) return {};
        const auto found = std::find_if(ready->begin(), ready->end(), [id](const auto &display) { return display.id == id; });
        if (found == ready->end()) return {};
        verified_virtual = mac_capture::make_geometry(found->x, found->y, found->logical_width, found->logical_height,
          found->width, found->height);
        if (!verified_virtual) return {};
        virtual_serial = CGDisplaySerialNumber(id);
      } else if (managed || aurora_branded) {
        return {};
      }
      const auto geometry = exact_geometry(id, verified_virtual ? &*verified_virtual : nullptr);
      if (!geometry || (verified_virtual && !mac_capture::same_geometry(*geometry, *verified_virtual))) return {};
      auto target = std::make_shared<exact_target_t>(exact_target_t {id, *geometry, virtual_serial});
      target->display_uuid = display_uuid(id);
      return target;
    }

    /** @brief Read the current pinned revision for enumeration or capture open. */
    std::shared_ptr<exact_target_t> current_exact_target() {
      std::lock_guard lock {exact_mutex};
      return exact_target;
    }

    std::optional<mac_capture::geometry_t> current_target_geometry(const exact_target_t &target) {
      if (target.virtual_serial && CGDisplaySerialNumber(target.id) != *target.virtual_serial) return {};
      return exact_geometry(target.id, target.virtual_serial ? &target.geometry : nullptr);
    }

    /** @brief Test whether the current capture and the coordinate map still match the selected display. */
    bool target_geometry_matches(const exact_target_t &target) {
      const auto current = current_target_geometry(target);
      return current && mac_capture::same_geometry(*current, target.geometry);
    }

    /** @brief Map each Quartz button to down, up or dragged event types. */
    CGEventType pointer_event_type(CGMouseButton button, bool release, bool drag) {
      if (button == kCGMouseButtonLeft) {
        return drag ? kCGEventLeftMouseDragged : release ? kCGEventLeftMouseUp : kCGEventLeftMouseDown;
      }
      if (button == kCGMouseButtonRight) {
        return drag ? kCGEventRightMouseDragged : release ? kCGEventRightMouseUp : kCGEventRightMouseDown;
      }
      return drag ? kCGEventOtherMouseDragged : release ? kCGEventOtherMouseUp : kCGEventOtherMouseDown;
    }

    /** @brief Post an already bounded event. A forced release keeps the old anchor without moving the cursor. */
    bool post_pointer(const exact_target_t &target, mac_capture::point_t point, CGEventRef event, bool move) {
      if (!event) {
        return false;
      }
      const auto local = CGPointMake(point.x - target.geometry.x, point.y - target.geometry.y);
      const bool posted = CGPreflightPostEventAccess() &&
        (!move || CGDisplayMoveCursorToPoint(target.id, local) == kCGErrorSuccess);
      if (posted) {
        CGEventSetLocation(event, CGPointMake(point.x, point.y));
        CGEventPost(kCGHIDEventTap, event);
      }
      CFRelease(event);
      return posted;
    }

    /** @brief Create a mouse event with the correct drag/button identity and click count. */
    CGEventRef make_pointer_event(CGEventType type, CGMouseButton button, mac_capture::point_t point, int clicks) {
      const auto event = CGEventCreateMouseEvent(nullptr, type, CGPointMake(point.x, point.y), button);
      if (event) {
        CGEventSetIntegerValueField(event, kCGMouseEventButtonNumber, button);
        CGEventSetIntegerValueField(event, kCGMouseEventClickState, clicks);
      }
      return event;
    }

    /** @brief End held gestures at the old point with the selection mutex held. */
    void pause_pointer(exact_target_t &target, bool retain_admission = false) {
      if (!retain_admission) target.input_enabled = false;
      if (target.pointer) {
        for (std::size_t i = 0; i < target.buttons.size(); ++i) {
          if (target.buttons[i]) {
            const auto button = pointer_buttons[i];
            post_pointer(target, *target.pointer,
                         make_pointer_event(pointer_event_type(button, true, false), button, *target.pointer, target.click_count), false);
          }
        }
      }
      target.buttons.fill(false);
      target.pointer.reset();
      target.last_click_button = -1;
      target.click_count = 0;
      target.scroll_vertical = 0;
      target.scroll_horizontal = 0;
    }

    /** @brief A selected revision may inject only while armed, frame-ready and at its original geometry. */
    bool pointer_ready(exact_target_t &target) {
      if (!target.input_enabled) {
        return false;
      }
      if (!target.ready || target.failed || !target_geometry_matches(target)) {
        pause_pointer(target, !target.failed);
        return false;
      }
      return true;
    }

    /** @brief Mark the old revision unavailable without touching a newer selection. */
    void mark_exact_failed(const std::shared_ptr<exact_target_t> &target) {
      std::lock_guard lock {exact_mutex};
      target->failed = true;
      target->ready = false;
      pause_pointer(*target);
    }

    /** @brief Retire the old capture and touch port while keeping the admitted output selected. */
    bool rebuild_target_geometry(exact_target_t &target, const mac_capture::geometry_t &geometry) {
      const auto uuid = display_uuid(target.id);
      if (!target.display_uuid || !uuid || std::memcmp(&*target.display_uuid, &*uuid, sizeof(*uuid)) != 0) return false;
      auto replacement = std::make_shared<exact_target_t>(exact_target_t {target.id, geometry, target.virtual_serial});
      replacement->display_uuid = uuid;
      replacement->capture_fps = target.capture_fps;
      replacement->input_enabled = target.input_enabled;
      pause_pointer(target);
      exact_target = std::move(replacement);
      return true;
    }
  }

  std::unique_ptr<aurora_capture_target_t> aurora_select_capture_target(CGDirectDisplayID id, const aurora_capture_lease_check &owns_virtual) {
    auto requested = prepare_exact_target(id, owns_virtual);
    if (!requested) {
      return {};
    }
    std::unique_ptr<aurora_capture_target_t> guard {new aurora_capture_target_t};
    std::lock_guard lock {exact_mutex};
    if (exact_owner) {
      return {};
    }
    exact_owner = guard.get();
    exact_target = std::move(requested);
    return guard;
  }

  bool aurora_capture_target_t::switch_to(CGDirectDisplayID id, const aurora_capture_lease_check &owns_virtual) {
    auto requested = prepare_exact_target(id, owns_virtual);
    if (!requested) {
      return false;
    }
    std::lock_guard lock {exact_mutex};
    if (exact_owner != this) {
      return false;
    }
    pause_pointer(*exact_target);
    exact_target = std::move(requested);
    return true;
  }

  bool aurora_capture_target_t::enable_absolute_input(CGDirectDisplayID id) {
    std::lock_guard lock {exact_mutex};
    if (exact_owner != this || exact_target->id != id || !exact_target->ready ||
        exact_target->failed || !target_geometry_matches(*exact_target) || !CGPreflightPostEventAccess()) {
      return false;
    }
    exact_target->input_enabled = true;
    return true;
  }

  void aurora_capture_target_t::disable_absolute_input() {
    std::lock_guard lock {exact_mutex};
    if (exact_owner == this) {
      pause_pointer(*exact_target);
    }
  }

  aurora_capture_target_t::~aurora_capture_target_t() {
    std::shared_ptr<display_t> retired;
    {
      std::lock_guard lock {exact_mutex};
      if (exact_owner == this) {
        pause_pointer(*exact_target);
        retired = std::move(prepared_media_capture);
        exact_target.reset();
        exact_owner = nullptr;
      }
    }
  }

  bool aurora_capture_target_active() {
    return static_cast<bool>(current_exact_target());
  }

  CGDirectDisplayID aurora_capture_target_ready() {
    std::lock_guard lock {exact_mutex};
    return exact_target && exact_target->ready && !exact_target->failed && target_geometry_matches(*exact_target) ?
             exact_target->id : kCGNullDirectDisplay;
  }

  bool aurora_capture_absolute_mouse(const touch_port_t &port, float x, float y, bool *delivered) {
    if (delivered) {
      *delivered = false;
    }
    std::lock_guard lock {exact_mutex};
    if (!exact_target) {
      return false;
    }
    auto &target = *exact_target;
    if (!pointer_ready(target)) {
      return true;
    }
    const auto point = mac_capture::absolute_point(target.geometry, port.offset_x, port.offset_y,
                                                   port.logical_width, port.logical_height, x, y);
    if (!point) {
      return true;
    }
    const auto held = std::find(target.buttons.begin(), target.buttons.end(), true);
    const bool dragging = held != target.buttons.end();
    const auto button = dragging ? pointer_buttons[held - target.buttons.begin()] : kCGMouseButtonLeft;
    const auto type = dragging ? pointer_event_type(button, false, true) : kCGEventMouseMoved;
    if (post_pointer(target, *point, make_pointer_event(type, button, *point, dragging ? target.click_count : 0), true)) {
      target.pointer = point;
      if (delivered) {
        *delivered = true;
      }
    }
    return true;
  }

  bool aurora_capture_relative_mouse(int dx, int dy) {
    std::lock_guard lock {exact_mutex};
    if (!exact_target || !pointer_ready(*exact_target)) return false;
    auto &target = *exact_target;
    const auto &geometry = target.geometry;
    const auto previous = target.pointer.value_or(mac_capture::point_t {
      geometry.x + geometry.width / 2.0, geometry.y + geometry.height / 2.0
    });
    const auto point = mac_capture::absolute_point(geometry, geometry.x, geometry.y, geometry.width, geometry.height,
      previous.x + dx, previous.y + dy);
    if (!point) return false;
    const auto held = std::find(target.buttons.begin(), target.buttons.end(), true);
    const auto dragging = held != target.buttons.end();
    const auto button = dragging ? pointer_buttons[held - target.buttons.begin()] : kCGMouseButtonLeft;
    auto event = make_pointer_event(dragging ? pointer_event_type(button, false, true) : kCGEventMouseMoved,
      button, *point, dragging ? target.click_count : 0);
    if (event) {
      CGEventSetIntegerValueField(event, kCGMouseEventDeltaX, dx);
      CGEventSetIntegerValueField(event, kCGMouseEventDeltaY, dy);
    }
    if (!post_pointer(target, *point, event, true)) return false;
    target.pointer = point;
    return true;
  }

  bool aurora_capture_button_mouse(int button, bool release) {
    std::lock_guard lock {exact_mutex};
    if (!exact_target) {
      return false;
    }
    auto &target = *exact_target;
    if (!pointer_ready(target) || !target.pointer || button < 1 || button > static_cast<int>(pointer_buttons.size())) {
      return true;
    }
    const auto index = static_cast<std::size_t>(button - 1);
    if (target.buttons[index] == !release) {
      return true;
    }
    const auto point = *target.pointer;
    const auto now = std::chrono::steady_clock::now();
    auto clicks = target.click_count;
    if (!release) {
      const bool repeat = button == target.last_click_button &&
        now - target.last_click <= std::chrono::duration<double> {[NSEvent doubleClickInterval]} &&
        std::hypot(point.x - target.last_click_position.x, point.y - target.last_click_position.y) <= 4.0;
      clicks = repeat ? std::min(target.click_count + 1, 3) : 1;
    }
    const auto quartz_button = pointer_buttons[index];
    if (post_pointer(target, point, make_pointer_event(pointer_event_type(quartz_button, release, false), quartz_button, point, clicks), true)) {
      target.buttons[index] = !release;
      if (!release) {
        target.last_click = now;
        target.last_click_button = button;
        target.last_click_position = point;
        target.click_count = clicks;
      }
    }
    return true;
  }

  bool aurora_capture_scroll(int vertical, int horizontal) {
    std::lock_guard lock {exact_mutex};
    if (!exact_target) {
      return false;
    }
    auto &target = *exact_target;
    if (pointer_ready(target) && target.pointer && (vertical || horizontal)) {
      const auto v = mac_capture::scroll_pixels(vertical, target.scroll_vertical);
      const auto h = mac_capture::scroll_pixels(horizontal, target.scroll_horizontal);
      if (v || h) {
        const auto event = CGEventCreateScrollWheelEvent(nullptr, kCGScrollEventUnitPixel, 2, v, h);
        if (event) {
          CGEventSetIntegerValueField(event, kCGScrollWheelEventIsContinuous, 1);
        }
        post_pointer(target, *target.pointer, event, true);
      }
    }
    return true;
  }

  void aurora_capture_pause_pointer() {
    std::lock_guard lock {exact_mutex};
    if (exact_target) {
      pause_pointer(*exact_target);
    }
  }
#endif

  namespace {
    /** @brief Latest sample from an AVFoundation delegate with a bounded consumer wait. */
    struct av_samples_t {
      std::mutex mutex;
      std::condition_variable changed;
      std::shared_ptr<av_sample_buf_t> latest;

      void put(CMSampleBufferRef sample) {
        if (!sample || !CMSampleBufferIsValid(sample) || !CMSampleBufferDataIsReady(sample) ||
            !CMSampleBufferGetImageBuffer(sample)) {
          return;
        }
        {
          std::lock_guard lock {mutex};
          latest = std::make_shared<av_sample_buf_t>(sample);
        }
        changed.notify_one();
      }

      std::shared_ptr<av_sample_buf_t> take() {
        std::unique_lock lock {mutex};
        changed.wait_for(lock, 50ms, [&] { return static_cast<bool>(latest); });
        return std::exchange(latest, nullptr);
      }
    };
  }

  /**
   * @brief macOS display capture source and image buffers.
   */
  struct av_display_t: public display_t {
    AVVideo *av_capture {};  ///< AV capture.
    CGDirectDisplayID display_id {};  ///< Display ID.
    std::unique_ptr<display_device::DisplayPowerGuardInterface> display_power_guard;  ///< Display power guard.

    ~av_display_t() override {
      [av_capture release];
    }

    /** @brief Subscribe a sink that owns its inbox and never calls the video worker or AVVideo. */
    bool start_live_output(const std::shared_ptr<av_samples_t> &inbox) {
      return [av_capture startBufferedCapture:^(CMSampleBufferRef sample) { inbox->put(sample); }];
    }

    capture_e capture(const push_captured_image_cb_t &push, const pull_free_image_cb_t &pull, bool *) override {
      const auto should_reinit = [] {
#ifdef AURORA_MACOS_PRIVACY_PREVIEW
        if (aurora_privacy::current()) return true;
#endif
#ifdef AURORA_SUNSHINE_HOST
        return static_cast<bool>(current_exact_target());
#else
        return false;
#endif
      };
      if (should_reinit()) {
        return capture_e::reinit;
      }

      const auto inbox = std::make_shared<av_samples_t>();
      if (!start_live_output(inbox)) {
        return capture_e::error;
      }
      auto stop_output = util::fail_guard([&] { [av_capture stopBufferedCapture]; });

      while (true) {
        // A selection wakes reinit even on an idle output. Do not forward a buffered old frame.
        if (should_reinit()) {
          return capture_e::reinit;
        }
        auto sample = inbox->take();
        if (should_reinit()) {
          return capture_e::reinit;
        }

        if (!sample) {
          // Both Mac encoders use the async worker. A no-image tick services its queue without
          // waiting for an image pool slot or fabricating a sample.
          if (!push({}, false)) {
            return capture_e::ok;
          }
          continue;
        }
        std::shared_ptr<img_t> image;
        if (!pull(image)) {
          return capture_e::ok;
        }

        auto &out = static_cast<av_img_t &>(*image);
        auto pixel = std::make_shared<av_pixel_buf_t>(sample->buf);
        out.pixel_buffer.reset();
        out.sample_buffer = std::move(sample);
        out.pixel_buffer = std::move(pixel);
        out.data = out.pixel_buffer->data();
        out.width = static_cast<int>(CVPixelBufferGetWidth(out.pixel_buffer->buf));
        out.height = static_cast<int>(CVPixelBufferGetHeight(out.pixel_buffer->buf));
        out.row_pitch = static_cast<int>(CVPixelBufferGetBytesPerRow(out.pixel_buffer->buf));
        out.pixel_pitch = out.row_pitch / out.width;
#ifdef AURORA_SUNSHINE_HOST
        out.source_display_id = display_id;
        out.ordinary_display_source = true;
#endif
        if (should_reinit()) {
          return capture_e::reinit;
        }
        if (!push(std::move(image), true)) {
          return capture_e::ok;
        }
      }
    }

    /**
     * @brief Allocate an image buffer compatible with this display backend.
     *
     * @return Allocated img object, or null when unavailable.
     */
    std::shared_ptr<img_t> alloc_img() override {
      return std::make_shared<av_img_t>();
    }

    /**
     * @brief Create AVCodec encode device.
     *
     * @param pix_fmt Sunshine pixel format to convert or allocate for.
     * @return Constructed AVCodec encode device object.
     */
    std::unique_ptr<avcodec_encode_device_t> make_avcodec_encode_device(pix_fmt_e pix_fmt) override {
      if (pix_fmt == pix_fmt_e::yuv420p) {
        av_capture.pixelFormat = kCVPixelFormatType_32BGRA;

        return std::make_unique<avcodec_encode_device_t>();
      } else if (pix_fmt == pix_fmt_e::nv12 || pix_fmt == pix_fmt_e::p010) {
        auto device = std::make_unique<nv12_zero_device>();

        device->init(static_cast<void *>(av_capture), pix_fmt, setResolution, setPixelFormat);

        return device;
      } else {
        BOOST_LOG(error) << "Unsupported Pixel Format."sv;
        return nullptr;
      }
    }

    /**
     * @brief Populate a fallback image when real capture data is unavailable.
     *
     * @param img Image or frame object to read from or populate.
     * @return Capture status reported to the streaming pipeline.
     */
    int dummy_img(img_t *img) override {
      if (!platf::is_screen_capture_allowed()) {
        // If we don't have the screen capture permission, this function will hang
        // indefinitely without doing anything useful. Exit instead to avoid this.
        // A non-zero return value indicates failure to the calling function.
        return 1;
      }

      const bool captured = [av_capture probeCapture:^(CMSampleBufferRef sampleBuffer) {
#ifdef AURORA_SUNSHINE_HOST
        if (!sampleBuffer || !CMSampleBufferIsValid(sampleBuffer) || !CMSampleBufferDataIsReady(sampleBuffer) ||
            !CMSampleBufferGetImageBuffer(sampleBuffer)) {
          return true;
        }
#endif
        auto new_sample_buffer = std::make_shared<av_sample_buf_t>(sampleBuffer);
        auto new_pixel_buffer = std::make_shared<av_pixel_buf_t>(new_sample_buffer->buf);

        auto av_img = (av_img_t *) img;
#ifdef AURORA_SUNSHINE_HOST
        av_img->source_display_id = 0;
        av_img->ordinary_display_source = false;
#endif

        auto old_data_retainer = std::make_shared<temp_retain_av_img_t>(
          av_img->sample_buffer,
          av_img->pixel_buffer,
          img->data
        );

        av_img->sample_buffer = new_sample_buffer;
        av_img->pixel_buffer = new_pixel_buffer;
        img->data = new_pixel_buffer->data();

        img->width = (int) CVPixelBufferGetWidth(new_pixel_buffer->buf);
        img->height = (int) CVPixelBufferGetHeight(new_pixel_buffer->buf);
        img->row_pitch = (int) CVPixelBufferGetBytesPerRow(new_pixel_buffer->buf);
        img->pixel_pitch = img->row_pitch / img->width;

        old_data_retainer = nullptr;

        // returning false here stops capture backend
        return false;
      }];

      return captured ? 0 : -1;
    }

    /**
     * A bridge from the pure C++ code of the hwdevice_t class to the pure Objective C code.
     *
     * display --> an opaque pointer to an object of this class
     * width --> the intended capture width
     * height --> the intended capture height
     * @param display Display object or identifier associated with the operation.
     * @param width Frame or display width in pixels.
     * @param height Frame or display height in pixels.
     */
    static void setResolution(void *display, int width, int height) {
      [static_cast<AVVideo *>(display) setFrameWidth:width frameHeight:height];
    }

    /**
     * @brief Set pixel format.
     *
     * @param display Display object or identifier associated with the operation.
     * @param pixelFormat Pixel format.
     */
    static void setPixelFormat(void *display, OSType pixelFormat) {
      static_cast<AVVideo *>(display).pixelFormat = pixelFormat;
    }
  };

#ifdef AURORA_SUNSHINE_HOST
  namespace {
    /** @brief VideoToolbox capture bound to one exact Mac display selection. */
    struct exact_mac_display_t: av_display_t {
      std::shared_ptr<exact_target_t> target;
      std::shared_ptr<av_samples_t> samples = std::make_shared<av_samples_t>();
      std::shared_ptr<av_sample_buf_t> first_frame;
      std::chrono::steady_clock::time_point first_frame_received {};
      SCCapture *sc_capture {};
      OSType format {};
      int output_width {}, output_height {};
      bool staging_media = false;  ///< Candidate is inspecting samples without owning the active guard.
      std::shared_ptr<exact_target_t> previous;  ///< Exact target revision expected at activation, if one exists.
      std::unique_ptr<video::encode_session_t> prepared_encoder;  ///< Encoder proven against a candidate sample.

      explicit exact_mac_display_t(std::shared_ptr<exact_target_t> requested):
          target {std::move(requested)} {}

      ~exact_mac_display_t() override {
        [sc_capture stop];
        [sc_capture release];
        std::lock_guard lock {exact_mutex};
        target->ready = false;
        pause_pointer(*target, !target->failed);
      }

      /** @brief Report intentional retargeting separately from failure or guard teardown. */
      capture_e status(bool live = false) const {
        std::lock_guard lock {exact_mutex};
        if (staging_media ? exact_target != previous : exact_target != target) {
          return exact_target ? capture_e::reinit : capture_e::error;
        }
        const auto geometry = current_target_geometry(*target);
        const bool matches = geometry && mac_capture::same_geometry(*geometry, target->geometry);
  #ifdef AURORA_MACOS_PRIVACY_PREVIEW
        if (live && matches && aurora_privacy::current()) return capture_e::reinit;
  #endif
        if (live && !staging_media && !target->failed && geometry && !matches && rebuild_target_geometry(*target, *geometry)) {
          return capture_e::reinit;
        }
        if (target->failed || [sc_capture failed] || !matches) {
          target->ready = false;
          target->failed = true;
          pause_pointer(*target);
          return capture_e::error;
        }
        return capture_e::ok;
      }

      /** @brief Verify this sample matches the selected AVCapture output. */
      bool valid_frame(const std::shared_ptr<av_sample_buf_t> &sample) const {
        const auto image = sample && CMSampleBufferDataIsReady(sample->buf) ? CMSampleBufferGetImageBuffer(sample->buf) : nullptr;
        return image && CVPixelBufferGetWidth(image) == static_cast<size_t>(output_width) &&
               CVPixelBufferGetHeight(image) == static_cast<size_t>(output_height) &&
               CVPixelBufferGetPixelFormatType(image) == format;
      }

      /** @brief Exclude blank, suspended and placeholder ScreenCaptureKit samples from the initial proof. */
      bool complete_frame(const av_sample_buf_t &sample) const {
        const auto attachments = CMSampleBufferGetSampleAttachmentsArray(sample.buf, false);
        if (!attachments || !CFArrayGetCount(attachments)) return false;
        const auto metadata = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0));
        if (!metadata || CFGetTypeID(metadata) != CFDictionaryGetTypeID()) return false;
        const auto status = static_cast<CFNumberRef>(CFDictionaryGetValue(metadata, (__bridge CFStringRef) SCStreamFrameInfoStatus));
        int state = -1;
        return status && CFGetTypeID(status) == CFNumberGetTypeID() &&
               CFNumberGetValue(status, kCFNumberIntType, &state) && state == SCFrameStatusComplete;
      }

      std::shared_ptr<av_sample_buf_t> take_frame() {
        if (!sc_capture) return samples->take();
        const auto frame = [sc_capture copyLatestSampleBufferWaiting:50 * NSEC_PER_MSEC];
        if (!frame) return {};
        auto sample = std::make_shared<av_sample_buf_t>(frame);
        CFRelease(frame);
        return sample;
      }

      /** @brief Bind the selected source and wait for a real, matching first frame before publication. */
      bool open(const video::config_t &config) {
        const bool compatible = mac_capture::compatible_output(target->geometry, config.width, config.height);
        if (status() != capture_e::ok || config.framerate <= 0 || config.width <= 0 || config.height <= 0 ||
            config.width % 2 || config.height % 2) {
          return false;
        }
        const auto &geometry = target->geometry;
        display_id = target->id;
        offset_x = geometry.x;
        offset_y = geometry.y;
        width = env_width = geometry.pixel_width;
        height = env_height = geometry.pixel_height;
        logical_width = env_logical_width = geometry.width;
        logical_height = env_logical_height = geometry.height;
        output_width = config.width;
        output_height = config.height;
        format = videotoolbox_pixel_format(config);
        if (!staging_media) display_power_guard = display_device::keep_display_awake("Aurora exact display capture");

        @autoreleasepool {
          @try {
            // Exact capture uses a client-drawn cursor after the presentation barrier, even
            // when the stream originally negotiated relative pointer mode.
            if (target->virtual_serial || target->capture_fps || !compatible) {
              // Stage a separate ScreenCaptureKit stream without reconfiguring the live source.
              sc_capture = [[SCCapture alloc] initWithDisplayID:display_id width:output_width height:output_height
                                                    frameRate:config.framerate pixelFormat:format exactCadence:target->capture_fps != 0];
              if (!sc_capture || ![sc_capture start]) {
                BOOST_LOG(warning) << "Aurora ScreenCaptureKit could not start on exact display " << display_id;
                return false;
              }
            } else {
              av_capture = [[AVVideo alloc] initWithDisplay:display_id frameRate:config.framerate excludeCursor:YES
                                                 pixelWidth:geometry.pixel_width pixelHeight:geometry.pixel_height];
              if (!av_capture) return false;
              [av_capture setFrameWidth:output_width frameHeight:output_height];
              av_capture.pixelFormat = format;
              if (!start_live_output(samples)) return false;
            }
          } @catch (NSException *) {
            return false;
          }
        }
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (std::chrono::steady_clock::now() < deadline && status() == capture_e::ok) {
          if (auto sample = take_frame()) {
            if (!valid_frame(sample) || (target->capture_fps && !complete_frame(*sample))) {
              continue;
            }
            std::lock_guard lock {exact_mutex};
            if ((staging_media ? exact_target != previous : exact_target != target) || target->failed || !target_geometry_matches(*target)) {
              return false;
            }
            first_frame = std::move(sample);
            first_frame_received = std::chrono::steady_clock::now();
            target->ready = true;
            return true;
          }
        }
        return false;
      }

      /** @brief Transfer one verified CoreVideo image into Sunshine's encoder buffer. */
      void use_frame(std::shared_ptr<av_sample_buf_t> sample, img_t &image) const {
        auto &out = static_cast<av_img_t &>(image);
        auto pixel = std::make_shared<av_pixel_buf_t>(sample->buf);
        out.pixel_buffer.reset();
        out.sample_buffer = std::move(sample);
        out.pixel_buffer = std::move(pixel);
        out.data = out.pixel_buffer->data();
        out.width = output_width;
        out.height = output_height;
        out.row_pitch = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(out.pixel_buffer->buf, 0));
        out.pixel_pitch = format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ? 2 : 1;
      }

      int dummy_img(img_t *image) override {
        if (status() != capture_e::ok || !first_frame) {
          return -1;
        }
        use_frame(first_frame, *image);
        static_cast<av_img_t &>(*image).source_display_id = 0;
        static_cast<av_img_t &>(*image).ordinary_display_source = false;
        return 0;
      }

      std::unique_ptr<avcodec_encode_device_t> make_avcodec_encode_device(pix_fmt_e pix_fmt) override {
        const auto required = format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ? pix_fmt_e::p010 : pix_fmt_e::nv12;
        if (pix_fmt != required) {
          return nullptr;
        }
        auto device = std::make_unique<nv12_zero_device>();
        device->init(this, pix_fmt, [](void *, int, int) {}, [](void *, int) {});
        return device;
      }

      capture_e capture(const push_captured_image_cb_t &push, const pull_free_image_cb_t &pull, bool *) override {
        auto stop = util::fail_guard([&] { mark_exact_failed(target); });
        auto sample = first_frame;
        while (true) {
          const auto current = status(true);
          if (current != capture_e::ok) {
            if (current == capture_e::reinit) stop.disable();
            return current;
          }
          if (!sample) {
            sample = take_frame();
            if (!sample) {
              // A static desktop need not produce another frame. Keep the worker
              // responsive to retargeting and report actual failures via status().
              if (!push({}, false)) {
                stop.disable();
                return capture_e::ok;
              }
              continue;
            }
          }
          if (!valid_frame(sample)) {
            return capture_e::error;
          }
          std::shared_ptr<img_t> image;
          if (!pull(image)) {
            return capture_e::ok;
          }
          const auto before_push = status(true);
          if (before_push != capture_e::ok) {
            if (before_push == capture_e::reinit) stop.disable();
            return before_push;
          }
          use_frame(std::move(sample), *image);
          static_cast<av_img_t &>(*image).source_display_id = display_id;
          static_cast<av_img_t &>(*image).ordinary_display_source = false;
          if (!push(std::move(image), true)) {
            // The existing switch mailbox may have asked for a rebuild of this revision.
            stop.disable();
            return capture_e::ok;
          }
        }
      }
    };
  }

  bool aurora_media_capture_available() {
    return CGPreflightScreenCaptureAccess() && aurora_safety::lock_available();
  }

  /** @brief Require a known high-refresh source for 120/144 FPS, even if the pixel dimensions have not changed. */
  static bool media_capture_rate_available(const exact_target_t &target) {
    const auto mode = CGDisplayCopyDisplayMode(target.id);
    double refresh = mode ? CGDisplayModeGetRefreshRate(mode) : 0.0;
    if (mode) CGDisplayModeRelease(mode);
    if ((!std::isfinite(refresh) || refresh <= 0) && target.virtual_serial) {
      const auto owned = display_device::aurora_virtual_monitor_t::enumerate_owned();
      if (owned) {
        const auto found = std::ranges::find_if(*owned, [&](const auto &entry) { return entry.id == target.id; });
        if (found != owned->end()) refresh = found->refresh_rate;
      }
    }
    return std::isfinite(refresh) && refresh > 0 ? refresh >= target.capture_fps * 0.99 : target.capture_fps <= 60;
  }

  std::shared_ptr<display_t> aurora_prepare_media_capture(const aurora_capture_target_t *owner, CGDirectDisplayID id,
    const aurora_capture_lease_check &owns_virtual, const video::config_t &config, std::uint32_t generation,
    const std::function<std::unique_ptr<video::encode_session_t>(display_t &)> &prepare_encoder) {
    if (!generation || config.dynamicRange || config.chromaSamplingType || !aurora_media_capture_available()) return {};
    auto target = prepare_exact_target(id, owns_virtual, true);
    if (!target) return {};
    target->capture_fps = config.framerate;
    if (!media_capture_rate_available(*target)) return {};
    auto prepared = std::make_shared<exact_mac_display_t>(std::move(target));
    prepared->staging_media = true;
    prepared->aurora_media_generation = generation;
    {
      std::lock_guard lock {exact_mutex};
      if (exact_owner != owner || prepared_media_capture ||
          (exact_target && (exact_target->id != id || !exact_target->ready || exact_target->failed))) return {};
      prepared->previous = exact_target;
    }
    if (!prepared->open(config)) return {};
    prepared->prepared_encoder = prepare_encoder(*prepared);
    return prepared->prepared_encoder && prepared->status() == capture_e::ok ? prepared : nullptr;
  }

  bool aurora_activate_media_capture(std::unique_ptr<aurora_capture_target_t> &owner, const std::shared_ptr<display_t> &candidate) {
    const auto prepared = std::dynamic_pointer_cast<exact_mac_display_t>(candidate);
    if (!prepared || !prepared->prepared_encoder || !aurora_media_capture_available() ||
        !media_capture_rate_available(*prepared->target)) return false;
    auto power = display_device::keep_display_awake("Aurora exact display capture");
    const std::lock_guard lock {exact_mutex};
    if (!prepared->staging_media || exact_owner != owner.get() || prepared_media_capture ||
        exact_target != prepared->previous || !prepared->target->ready || prepared->target->failed ||
        (exact_target && (!exact_target->ready || exact_target->failed)) ||
        std::chrono::steady_clock::now() - prepared->first_frame_received > 2s ||
        [prepared->sc_capture failed] || !target_geometry_matches(*prepared->target)) return false;

    if (!owner) owner.reset(new aurora_capture_target_t);
    if (exact_target) pause_pointer(*exact_target);
    exact_owner = owner.get();
    exact_target = prepared->target;
    prepared->staging_media = false;
    prepared->previous.reset();
    prepared->display_power_guard = std::move(power);
    prepared_media_capture = prepared;
    return true;
  }

  std::shared_ptr<display_t> aurora_take_media_capture(std::uint32_t generation) {
    const std::lock_guard lock {exact_mutex};
    if (!prepared_media_capture || prepared_media_capture->aurora_media_generation != generation) return {};
    return std::exchange(prepared_media_capture, nullptr);
  }

  std::unique_ptr<video::encode_session_t> aurora_take_media_encoder(display_t &display) {
    auto *exact = dynamic_cast<exact_mac_display_t *>(&display);
    return exact ? std::move(exact->prepared_encoder) : nullptr;
  }
#endif

#ifdef AURORA_MACOS_PRIVACY_PREVIEW
  struct privacy_display_t: public display_t {
    aurora_privacy::session_ptr privacy;
    aurora_privacy::capture_ptr capture_view;
    std::shared_ptr<exact_target_t> target;
    int output_width {}, output_height {};
    std::unique_ptr<display_device::DisplayPowerGuardInterface> display_power_guard;

    ~privacy_display_t() override {
      if (!target) return;
      std::lock_guard lock {exact_mutex};
      target->ready = false;
      pause_pointer(*target, !target->failed);
    }

    int use_sample(CMSampleBufferRef sample, img_t &out) const {
      auto image = sample ? CMSampleBufferGetImageBuffer(sample) : nullptr;
      if (!image || CVPixelBufferGetWidth(image) != static_cast<size_t>(output_width) ||
          CVPixelBufferGetHeight(image) != static_cast<size_t>(output_height) ||
          CVPixelBufferGetPixelFormatType(image) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
        return -1;
      }
      auto &av_image = static_cast<av_img_t &>(out);
      auto pixel_buffer = std::make_shared<av_pixel_buf_t>(sample);
      av_image.pixel_buffer.reset();
      av_image.sample_buffer = std::make_shared<av_sample_buf_t>(sample);
      av_image.pixel_buffer = std::move(pixel_buffer);
      av_image.source_display_id = aurora_privacy::display_id(capture_view);
      av_image.ordinary_display_source = !target;
      out.width = output_width;
      out.height = output_height;
      out.row_pitch = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(image, 0));
      out.pixel_pitch = 1;
      out.data = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(image, 0));
      return 0;
    }

    capture_e capture(const push_captured_image_cb_t &push_image, const pull_free_image_cb_t &pull_image, bool *) override {
      bool first = true;
      while (aurora_privacy::healthy(privacy) && aurora_privacy::current_capture(privacy) == capture_view) {
        if (!aurora_privacy::frames_allowed(privacy, capture_view)) {
          if (!push_image({}, false)) return capture_e::ok;
          std::this_thread::sleep_for(20ms);
          continue;
        }
        auto sample = std::exchange(first, false) ? aurora_privacy::copy_first_frame(capture_view) : aurora_privacy::copy_frame(capture_view, 50ms);
        auto release_sample = util::fail_guard([sample]() {
          if (sample) CFRelease(sample);
        });
        if (!aurora_privacy::frames_allowed(privacy, capture_view)) continue;
        if (!sample) {
          if (!push_image({}, false)) return capture_e::ok;
          continue;
        }
        std::shared_ptr<img_t> image;
        if (!pull_image(image)) {
          return capture_e::ok;
        }
        if (!aurora_privacy::frames_allowed(privacy, capture_view)) continue;
        if (use_sample(sample, *image) != 0) break;
        if (!push_image(std::move(image), true)) {
          return capture_e::ok;
        }
        aurora_privacy::confirm_capture(capture_view);
      }
      if (aurora_privacy::healthy(privacy) && aurora_privacy::current_capture(privacy) != capture_view)
        return capture_e::reinit;
      aurora_privacy::end(privacy);
      while (!aurora_privacy::wait_released(privacy, 50ms)) {
        if (!push_image({}, false)) {
          return capture_e::ok;
        }
      }
      return capture_e::reinit;
    }

    std::shared_ptr<img_t> alloc_img() override {
      return std::make_shared<av_img_t>();
    }

    int dummy_img(img_t *image) override {
      auto sample = aurora_privacy::copy_first_frame(capture_view);
      if (!sample) return -1;
      auto release_sample = util::fail_guard([sample]() { CFRelease(sample); });
      return use_sample(sample, *image);
    }

    std::unique_ptr<avcodec_encode_device_t> make_avcodec_encode_device(pix_fmt_e format) override {
      if (format != pix_fmt_e::nv12) return nullptr;
      auto device = std::make_unique<nv12_zero_device>();
      // The capture stream is already running at the negotiated dimensions and format.
      device->init(this, format, [](void *, int, int) {}, [](void *, int) {});
      return device;
    }
  };
#endif

#ifdef AURORA_SUNSHINE_HOST
  bool aurora_can_exclude_client_cursor(const std::string &display_name) {
    if (config::aurora_privacy_screensaver) {
      return false;
    }
  #ifdef AURORA_MACOS_PRIVACY_PREVIEW
    if (aurora_privacy::current()) {
      return false;
    }
  #endif
    @autoreleasepool {
      if (const auto pinned = current_exact_target()) {
        return target_geometry_matches(*pinned) &&
               (pinned->virtual_serial || [AVVideo canExcludeCursorForDisplay:pinned->id]);
      }
      return [AVVideo canExcludeCursorForDisplay:parse_display_id(display_name).value_or(CGMainDisplayID())];
    }
  }
#endif

  std::shared_ptr<display_t> display(platf::mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config) {
    if (hwdevice_type != platf::mem_type_e::system && hwdevice_type != platf::mem_type_e::videotoolbox) {
      BOOST_LOG(error) << "Could not initialize display with the given hw device type."sv;
      return nullptr;
    }

#ifdef AURORA_MACOS_PRIVACY_PREVIEW
    auto privacy = aurora_privacy::current();
#endif
#ifdef AURORA_SUNSHINE_HOST
    if (display_name == exact_capture_name
  #ifdef AURORA_MACOS_PRIVACY_PREVIEW
        && !privacy
  #endif
    ) {
      auto pinned = current_exact_target();
      if (!pinned) {
        return nullptr;
      }
      if (hwdevice_type != mem_type_e::videotoolbox) {
        mark_exact_failed(pinned);
        return nullptr;
      }
      {
        std::lock_guard lock {exact_mutex};
        if (pinned != exact_target) return nullptr;
        const auto geometry = current_target_geometry(*pinned);
        if (!pinned->failed && geometry && !mac_capture::same_geometry(*geometry, pinned->geometry) &&
            rebuild_target_geometry(*pinned, *geometry)) pinned = exact_target;
      }
      auto exact = std::make_shared<exact_mac_display_t>(pinned);
      if (!exact->open(config)) {
        mark_exact_failed(pinned);
        BOOST_LOG(warning) << "Aurora exact display did not yield a matching capture frame for CGDirectDisplayID " << pinned->id;
        return nullptr;
      }
      return exact;
    }
#endif

#ifdef AURORA_MACOS_PRIVACY_PREVIEW
    if (privacy) {
      if (hwdevice_type != mem_type_e::videotoolbox || !aurora_privacy::healthy(privacy)) {
        return nullptr;
      }
      const auto capture_view = aurora_privacy::current_capture(privacy);
      if (!capture_view) return nullptr;
      const auto display_id = aurora_privacy::display_id(capture_view);
      const bool selected = display_name == exact_capture_name;
      if (!selected && !display_name.empty() && display_name != std::to_string(display_id)) {
        return nullptr;
      }
      auto display = std::make_shared<privacy_display_t>();
      display->privacy = std::move(privacy);
      display->capture_view = capture_view;
      display->display_power_guard = display_device::keep_display_awake("Aurora protected capture");
      display->width = display->output_width = config.width;
      display->height = display->output_height = config.height;
      const auto bounds = CGDisplayBounds(display_id);
      display->offset_x = static_cast<int>(bounds.origin.x);
      display->offset_y = static_cast<int>(bounds.origin.y);
      display->env_width = display->logical_width = static_cast<int>(bounds.size.width);
      display->env_height = display->logical_height = static_cast<int>(bounds.size.height);
      display->env_logical_width = display->logical_width;
      display->env_logical_height = display->logical_height;
      if (selected) {
        std::lock_guard lock {exact_mutex};
        if (!exact_target || exact_target->id != display_id || exact_target->failed || !target_geometry_matches(*exact_target)) return nullptr;
        display->target = exact_target;
        display->width = display->env_width = exact_target->geometry.pixel_width;
        display->height = display->env_height = exact_target->geometry.pixel_height;
        exact_target->ready = true;
      }
      return display;
    }
#endif

    auto display = std::make_shared<av_display_t>();

    BOOST_LOG(debug) << "Waking display for capture selector ["sv << display_name << ']';
    if (!display_device::wake_display(display_name, 1s)) {
      BOOST_LOG(debug) << "Display wake attempt did not expose the requested display ["sv << display_name << ']';
    }

    display->display_power_guard = display_device::keep_display_awake("Sunshine display capture");
    if (display->display_power_guard) {
      BOOST_LOG(debug) << "Keeping display awake for capture"sv;
    } else {
      BOOST_LOG(debug) << "Unable to create display sleep prevention assertion"sv;
    }

    // Default to main display
    display->display_id = CGMainDisplayID();

    if (const auto configured_display_id {parse_display_id(display_name)}) {
      display->display_id = *configured_display_id;
    } else if (!display_name.empty()) {
      BOOST_LOG(warning) << "Configured display ["sv << display_name
                         << "] is not a valid macOS capture display id. Falling back to main display ["sv
                         << display->display_id << "]."sv;
    }

    // Print all displays available with their names and ids
    BOOST_LOG(debug) << "Detecting displays"sv;
    for (const auto &device : display_device::enumerate_devices()) {
      if (device.m_display_name.empty()) {
        continue;
      }

      BOOST_LOG(debug) << "Detected display: "sv << device.m_friendly_name
                       << " (id: "sv << device.m_display_name << ") connected: true"sv;
    }

    BOOST_LOG(info) << "Configuring selected display ("sv << display->display_id << ") to stream"sv;

#ifdef AURORA_SUNSHINE_HOST
    if (display_device::aurora_virtual_monitor_t::owns_capture_id(display->display_id)) {
      return nullptr;
    }
#endif
    display->av_capture = [[AVVideo alloc] initWithDisplay:display->display_id frameRate:config.framerate excludeCursor:config.aurora_client_cursor];

    if (!display->av_capture) {
      BOOST_LOG(error) << "Video setup failed."sv;
      return nullptr;
    }

    display->width = display->av_capture.frameWidth;
    display->height = display->av_capture.frameHeight;
    // We also need set env_width and env_height for absolute mouse coordinates
    display->env_width = display->width;
    display->env_height = display->height;

    if (hwdevice_type == platf::mem_type_e::videotoolbox) {
      const auto pixel_format {videotoolbox_pixel_format(config)};
      [display->av_capture setFrameWidth:config.width frameHeight:config.height];
      display->av_capture.pixelFormat = pixel_format;
    }

    return display;
  }

  std::vector<std::string> display_names(mem_type_e hwdevice_type) {
    std::vector<std::string> display_names;
    if (hwdevice_type != platf::mem_type_e::system && hwdevice_type != platf::mem_type_e::videotoolbox) {
      return display_names;
    }

#ifdef AURORA_SUNSHINE_HOST
    if (current_exact_target()) {
      // refresh_displays feeds this entry to display(), distinct from the legacy encoder probe name.
      // Keep the entry if the exact ID disappears so reinit cannot fall back.
      return {std::string {exact_capture_name}};
    }
#endif

    const auto devices {display_device::enumerate_devices()};
    display_names.reserve(devices.size());
    for (const auto &device : devices) {
      if (!device.m_display_name.empty()) {
#ifdef AURORA_SUNSHINE_HOST
        const auto id = parse_display_id(device.m_display_name);
        if (id && display_device::aurora_virtual_monitor_t::owns_capture_id(*id)) {
          continue;
        }
#endif
        display_names.emplace_back(device.m_display_name);
      }
    }

    return display_names;
  }

#ifdef AURORA_SUNSHINE_HOST
  std::optional<std::pair<std::size_t, std::size_t>> aurora_capture_size() {
    {
      std::lock_guard lock {exact_mutex};
      if (exact_target) {
        if (!exact_target->ready || exact_target->failed || !target_geometry_matches(*exact_target)) {
          return std::nullopt;
        }
        return std::pair {static_cast<std::size_t>(exact_target->geometry.pixel_width),
                          static_cast<std::size_t>(exact_target->geometry.pixel_height)};
      }
    }

    // Match video::refresh_displays when starting a new capture. An explicitly
    // configured output may be woken later, so omit geometry while it is unknown.
    const auto outputs = display_names(mem_type_e::videotoolbox);
    if (outputs.empty()) {
      return std::nullopt;
    }

    const auto configured = display_device::map_output_name(config::video.output_name);
    const auto selected = config::video.output_name.empty() ?
      outputs.begin() : std::find(outputs.begin(), outputs.end(), configured);
    if (selected == outputs.end()) {
      return std::nullopt;
    }

    const auto id = parse_display_id(*selected);
    if (!id || !CGDisplayIsActive(*id)) {
      return std::nullopt;
    }

    const auto mode = CGDisplayCopyDisplayMode(*id);
    if (!mode) {
      return std::nullopt;
    }

    const auto width = CGDisplayModeGetPixelWidth(mode);
    const auto height = CGDisplayModeGetPixelHeight(mode);
    CFRelease(mode);
    if (!width || !height) {
      return std::nullopt;
    }
    return std::pair {width, height};
  }
#endif

  /**
   * @brief Report whether encoder backends should be probed again before streaming.
   *
   * @return Always `true` because macOS GPU changes are not tracked by this backend.
   */
  bool needs_encoder_reenumeration() {
    // We don't track GPU state, so we will always reenumerate. Fortunately, it is fast on macOS.
    return true;
  }
}  // namespace platf
