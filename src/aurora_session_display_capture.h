/**
 * @file src/aurora_session_display_capture.h
 * @brief Per-stream request and acknowledgement contract for an exact capture target.
 */
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <utility>

#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
  #include "aurora_host_service.h"
#endif

namespace aurora::session_display {
#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
  /** @brief A desktop kind and epoch from the same service admission sample. */
  struct service_capture_desktop {
    host_service::desktop_kind kind = host_service::desktop_kind::Denied;
    std::uint64_t epoch = 0;
  };

  /** @brief Sample the existing Windows service policy for capture routing. */
  inline service_capture_desktop current_service_capture_desktop() {
    service_capture_desktop desktop;
    desktop.epoch = host_service::desktop_access.observe([&] {
      desktop.kind = auroraHostServiceDesktop();
      return desktop.kind;
    });
    return desktop;
  }
#endif

  using display_id = std::uint32_t;  ///< Exact display identity reported by a platform backend. Zero is reserved.

  /** @brief Encoded dimensions and nominal cadence, or a native mode when creating an output. */
  struct display_mode {
    unsigned width = 0, height = 0, fps = 0;
    bool operator==(const display_mode &) const = default;
  };

  /** @brief A request may be acknowledged only by its assigned generation and exact target. */
  struct switch_request {
    std::uint32_t generation;  ///< Nonzero, never reused within this stream.
    display_id id;  ///< Requested native target.
    display_mode mode {};  ///< Nonempty only for a same-output media reconfiguration.
    bool operator==(const switch_request &) const = default;
  };

  /** @brief A coherent snapshot of the capture worker's last confirmation and pending work. */
  struct capture_state {
    bool enabled = false;  ///< The stream can participate in this contract.
    bool inventory_safe = false;  ///< Ordinary capture excludes all staged session leases.
    bool source_lost = false;  ///< The capture worker reported a changed or unknown source.
    display_id active = 0;  ///< Host-confirmed target, independent of the client presentation state.
    std::optional<switch_request> pending;  ///< Queued or in progress.
    std::optional<std::uint32_t> first_frame;  ///< First successfully transmitted real target IDR.
    display_id failed = 0;  ///< Last rejected target, cleared by a new command.
    display_mode video_mode {};  ///< Latest media mode confirmed by presentation.
  };

  /** @brief Result of asking the current stream to switch to a specific display. */
  enum class submit_result { confirmed, pending, busy, unavailable };

  /** @brief Track which packets came from a converted real sample in one encoder instance. */
  class encoded_display_source {
  public:
    /** @brief Mark the first successful conversion and whether its capture excludes staged displays. */
    bool observe(display_id id, std::int64_t pts, bool ordinary, std::uint32_t generation = 0) {
      const bool first = id && !source;
      if (first) {
        source = id;
        first_real_pts = pts;
        inventory_safe = ordinary;
        source_generation = generation;
      }
      if (source && id == source && generation == source_generation) {
        real_pts[next++ % real_pts.size()] = pts;
      }
      return first;
    }

    /** @brief Attribute packets at or after the first real input PTS, including encoded duplicates. */
    display_id for_packet(std::int64_t pts) const {
      return source && pts >= first_real_pts ? source : 0;
    }

    /** @brief Whether an attributed packet is from capture that excludes staged displays. */
    bool allows_inventory() const {
      return inventory_safe;
    }

    /** @brief Attribute the packet to its encoder generation only when backed by the new real source. */
    std::uint32_t generation_for_packet(std::int64_t pts) const {
      return for_packet(pts) ? source_generation : 0;
    }

    /** @brief Distinguish actual converted samples from dummy and repeated encoder input. */
    bool is_real_sample(std::int64_t pts) const {
      return std::find(real_pts.begin(), real_pts.begin() + std::min(next, real_pts.size()), pts) !=
             real_pts.begin() + std::min(next, real_pts.size());
    }

  private:
    display_id source = 0;
    std::int64_t first_real_pts = 0;
    bool inventory_safe = false;
    std::uint32_t source_generation = 0;
    std::array<std::int64_t, 64> real_pts {};
    std::size_t next = 0;
  };

  /** @brief Owned by one stream and shared only with its capture/input paths. */
  class capture_target {
  public:
    /** @brief Arm the contract during eligible session allocation, before workers start. */
    void enable() {
      const std::lock_guard lock {mutex};
      state.enabled = true;
    }

    /**
     * @brief Record the last sent capture source for inventory without live capture switching.
     * @param id Exact display that supplied the last transmitted frame, or zero when unknown.
     */
    void set_inventory_source(display_id id) {
      const std::lock_guard lock {mutex};
      if (!state.enabled || exclusive || state.pending) return;
      state.active = id;
      state.inventory_safe = id != 0;
      source = id;
      ordinary_source = id != 0;
    }

    /** @brief Identify the input viewport expected for an exact captured output. */
    std::uint32_t viewport_generation(display_id id) const {
      const std::lock_guard lock {mutex};
      if (!id || !state.enabled || state.source_lost) return 0;
      if (switching && state.pending && state.pending->id == id) return state.pending->generation;
      return state.active == id ? active_generation : 0;
    }

    /** @brief Bind the first real converted source, and reject a later change before it can be encoded. */
    bool observe_source(display_id id, bool ordinary, std::uint32_t *observed_generation = nullptr,
                        std::uint32_t media_generation = 0) {
      const std::lock_guard lock {mutex};
      if (!state.enabled || state.source_lost) return false;
      if (state.pending && switching && id == state.pending->id && !ordinary) {
        // A same-ID capturer can still have old samples queued during reinitialization.
        if (state.pending->mode.width && media_generation != state.pending->generation) return true;
        target_observed = true;
        if (observed_generation) *observed_generation = state.pending->generation;
        return true;
      }
      if (!id || (source && (source != id || ordinary_source != ordinary))) {
        state.active = 0;
        state.inventory_safe = false;
        state.source_lost = true;
        return false;
      }
      source = id;
      ordinary_source = ordinary;
      if (observed_generation) *observed_generation = active_generation;
      return true;
    }

    /** @brief Publish a host-sent real target that does not guarantee staged display exclusion. */
    bool report_initial(display_id id) {
      const std::lock_guard lock {mutex};
      if (!id || !state.enabled || state.source_lost || source != id || state.active) return false;
      state.active = id;
      return true;
    }

    /**
     * @brief Report the ordinary source after the host sends a packet with the verified ID.
     */
    bool report_inventory_ready(display_id id) {
      const std::lock_guard lock {mutex};
      if (!id || !state.enabled || state.source_lost || source != id || !ordinary_source ||
          exclusive || state.pending || state.inventory_safe) return false;
      state.active = id;
      state.inventory_safe = true;
      return true;
    }

    /** @brief Suspend staging if the ordinary source or its lease exclusion can no longer be verified. */
    void suspend_inventory() {
      const std::lock_guard lock {mutex};
      state.inventory_safe = false;
      state.active = 0;
    }

    /** @brief Claim the next target once. The worker must confirm, reject, or stop the stream. */
    std::optional<switch_request> take_pending() {
      const std::lock_guard lock {mutex};
      if (taken || !state.pending || std::chrono::steady_clock::now() >= deadline) return {};
      taken = true;
      return state.pending;
    }

    /**
     * @brief Reject an unsupported selection while capture and input still use the confirmed source.
     * @param request Claimed selection whose capture has not begun.
     * @return True if the old route was preserved and the failure can be reported.
     */
    bool reject_before_capture(const switch_request &request) {
      const std::lock_guard lock {mutex};
      if (!taken || switching || state.source_lost || !state.active || state.pending != request) return false;
      reject_pending();
      return true;
    }

    /** @brief Recover the confirmed route if an unstarted media request missed its deadline. */
    void expire_queued_media(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
      const std::lock_guard lock {mutex};
      if (state.pending && state.pending->mode.width && !switching && now >= deadline) reject_pending();
    }

    /** @brief Begin after the input queue is frozen and the optional prepared capture has activated successfully. */
    bool begin(const switch_request &request, const std::function<bool()> &activate = {}) {
      const std::lock_guard lock {mutex};
      if (!taken || switching || state.source_lost || state.pending != request || std::chrono::steady_clock::now() >= deadline) return false;
      if (activate && !activate()) return false;
      switching = true;
      return true;
    }

    /** @brief Reject stale or dummy video as the capture worker and sender cross the generation boundary. */
    bool video_allowed(display_id id, std::uint32_t generation, bool real_idr,
                       std::uint64_t desktop_epoch = 0, bool locked = false) const {
      const std::lock_guard lock {mutex};
      if (state.source_lost) return false;
      // Lock-screen video never participates in the ordinary display handoff.
      if (locked) return desktop_epoch && !generation;
      if (state.pending && switching) {
        return target_observed && id == state.pending->id && generation == state.pending->generation &&
               (!state.first_frame ? real_idr :
                first_frame_epoch == desktop_epoch || (state.pending->mode.width && real_idr));
      }
      return generation == active_generation && (!generation || id == state.active);
    }

    /** @brief Publish the first frame and record exact frame membership only after all frame datagrams were sent. */
    void video_sent(display_id id, std::uint32_t generation, std::uint32_t frame, bool real_idr, std::uint64_t desktop_epoch = 0) {
      const std::lock_guard lock {mutex};
      if (!switching || !target_observed || !state.pending || state.pending->id != id || state.pending->generation != generation ||
          std::chrono::steady_clock::now() >= deadline) return;
      if (!state.first_frame || first_frame_epoch != desktop_epoch) {
        if (!real_idr || (state.first_frame && !state.pending->mode.width)) return;
        state.first_frame = frame;
        first_frame_epoch = desktop_epoch;
        next_frame = 0;
      }
      if (first_frame_epoch == desktop_epoch) sent_frames[next_frame++ % sent_frames.size()] = frame;
    }

    /** @brief Validate an encrypted presentation barrier before reopening the exact target's input. */
    bool presented(std::uint32_t generation, std::uint32_t frame, const std::function<bool(display_id)> &enable_input,
                   std::uint64_t desktop_epoch = 0) {
      const std::lock_guard lock {mutex};
      if (!generation || !switching || state.source_lost || !state.pending || state.pending->generation != generation ||
          !state.first_frame || first_frame_epoch != desktop_epoch || std::chrono::steady_clock::now() >= deadline) return false;
      const auto end = sent_frames.begin() + std::min(next_frame, sent_frames.size());
      if (std::find(sent_frames.begin(), end, frame) == end || !enable_input(state.pending->id)) return false;
      state.active = source = state.pending->id;
      ordinary_source = false;
      active_generation = generation;
      if (state.pending->mode.width) {
        state.video_mode = state.pending->mode;
        active_media_generation = generation;
      }
      state.pending.reset();
      state.first_frame.reset();
      taken = switching = target_observed = false;
      next_frame = 0;
      return true;
    }

    /** @brief Queue a target, collapsing retries for the pending or confirmed target. */
    submit_result submit(display_id id, display_mode mode = {}) {
      const std::lock_guard lock {mutex};
      if (!id || !state.enabled || !state.active || state.source_lost) return submit_result::unavailable;
      if (state.pending) return state.pending->id == id && state.pending->mode == mode ? submit_result::pending : submit_result::busy;
      if (mode.width && state.active != id) return submit_result::unavailable;
      if (state.active == id && (!mode.width || state.video_mode == mode)) return submit_result::confirmed;
      if (generation == std::numeric_limits<std::uint32_t>::max()) return submit_result::unavailable;
      state.failed = 0;
      state.pending = switch_request {++generation, id, mode};
      deadline = std::chrono::steady_clock::now() + std::chrono::seconds {15};
      exclusive = true;
      return submit_result::pending;
    }

    /** @brief Snapshot the media configuration to use when opening a new capture instance. */
    std::pair<display_mode, std::uint32_t> media_settings(bool ordinary = true) const {
      const std::lock_guard lock {mutex};
      if (ordinary && switching && state.pending && state.pending->mode.width)
        return {state.pending->mode, state.pending->generation};
      return {state.video_mode, active_media_generation};
    }

    /** @brief Read the latest public capture state without entering the stream registry. */
    capture_state snapshot() const {
      const std::lock_guard lock {mutex};
      return state;
    }

    /** @brief Keep other sessions off this capture while a remote override owns the stream. */
    bool owns_override() const {
      const std::lock_guard lock {mutex};
      return exclusive;
    }

    /**
     * @brief Release the exact route and queued switches while keeping the client-confirmed video mode.
     * @note The next switch still receives a generation newer than any canceled request.
     */
    void clear_capture_override() {
      const std::lock_guard lock {mutex};
      state = {.enabled = state.enabled, .video_mode = state.video_mode};
      source = 0;
      ordinary_source = false;
      active_generation = 0;
      taken = switching = target_observed = exclusive = false;
      first_frame_epoch = 0;
      next_frame = 0;
    }

    /** @brief Detect a switch without confirmation before it can remain pending indefinitely. */
    bool expired(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) const {
      const std::lock_guard lock {mutex};
      return state.pending && now >= deadline;
    }

    /** @brief Revoke queued work and ignore later acknowledgements during teardown. */
    void close() {
      const std::lock_guard lock {mutex};
      state = {};
      source = 0;
      active_generation = active_media_generation = 0;
      ordinary_source = false;
      taken = switching = target_observed = false;
      next_frame = 0;
    }

  private:
    /** @brief Drop unstarted work while retaining ownership of a previously confirmed exact route. */
    void reject_pending() {
      state.failed = state.pending->id;
      state.pending.reset();
      taken = false;
      exclusive = active_generation != 0;
    }

    mutable std::mutex mutex;
    capture_state state;
    display_id source = 0;  ///< Exact source observed by the encoder before sender confirmation.
    bool ordinary_source = false;  ///< Whether the source came from the ordinary, stage-excluding path.
    std::chrono::steady_clock::time_point deadline {};
    std::uint32_t generation = 0;
    std::uint32_t active_generation = 0;
    std::uint32_t active_media_generation = 0;  ///< Survives later display selections.
    std::uint64_t first_frame_epoch = 0;  ///< Desktop epoch of the pending handoff's first sent frame.
    std::array<std::uint32_t, 4096> sent_frames {};  ///< Bounds membership even across the RTP frame-number wrap.
    std::size_t next_frame = 0;
    bool taken = false;
    bool switching = false;
    bool target_observed = false;
    bool exclusive = false;  ///< Once switched, retain exclusive capture until workers join.
  };
}
