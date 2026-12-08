/**
 * @file src/aurora_host_service.h
 * @brief Engine policy at the Aurora runtime boundary for Windows service workers.
 */
#pragma once

#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>

#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
  #include "AuroraHostEntry.h"
#endif

namespace aurora::host_service {
#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
  using desktop_kind = AuroraHostServiceDesktop;  ///< Authorized desktop kind from the host runtime.
#else
  /** @brief This build has no service desktop. */
  enum class desktop_kind { Denied };
#endif

  /** @brief Whether this engine instance was launched as a managed service worker. */
  inline bool active() {
#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
    return auroraHostServiceMode();
#else
    return false;
#endif
  }

  /**
   * @brief Retire queued data when the desktop changes, access is denied, or capture is lost.
   *
   * Read the runtime policy under the same lock as the generation update so that
   * capture, network and input observe desktop changes in the same order.
   */
  class desktop_access_t {
  public:
    /**
     * @brief Sample authorization in order with capture invalidation.
     * @param read_desktop Callable returning the desktop admitted by the runtime.
     * @param for_wgc Also apply the current WGC failure backoff.
     * @return Current generation when allowed, or zero while denied.
     */
    template<class ReadDesktop>
    std::uint64_t observe(ReadDesktop read_desktop, bool for_wgc = false) {
      std::lock_guard lock {mutex};
      const auto current = read_desktop();
      if (previous != desktop_kind::Denied && current != previous) {
        ++generation;
        wgc_deferred_through = 0;
      }
      previous = current;
      return current == desktop_kind::Denied || (for_wgc && generation <= wgc_deferred_through) ? 0 : generation;
    }

    /**
     * @brief Fall back to desktop duplication for this capture attempt.
     * @param failed Generation at acquisition, so a stale worker cannot affect a fresh attempt.
     * @param reinitializing A running capture will retire its generation before opening the fallback.
     */
    void defer_wgc(std::uint64_t failed, bool reinitializing) {
      std::lock_guard lock {mutex};
      if (failed == generation && wgc_deferred_through <= failed) {
        wgc_deferred_through = failed + (reinitializing ? 1 : 0);
      }
    }

    /** @brief Give the first admitted stream a fresh backend attempt after startup probes or a previous stream. */
    void begin_capture_session() {
      std::lock_guard lock {mutex};
      ++generation;
      wgc_deferred_through = 0;
    }

    /** @brief Retire a lost capture even when the runtime still allows the desktop. */
    void invalidate_capture() {
      std::lock_guard lock {mutex};
      ++generation;
    }

  private:
    std::mutex mutex;  ///< Serialize policy observations and capture invalidation.
    std::uint64_t generation = 1;  ///< Nonzero identifier for the current desktop generation.
    std::uint64_t wgc_deferred_through = 0;  ///< Last capture generation reserved for DDA fallback.
    desktop_kind previous = desktop_kind::Denied;  ///< Last observed runtime decision.
  };

  /** @brief Service-wide desktop generation shared by capture, network and input. */
  inline desktop_access_t desktop_access;

  /** @brief Read the allowed generation in service mode, or zero without a service lease. */
  inline std::uint64_t desktop_generation() {
#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
    return active() ? desktop_access.observe(auroraHostServiceDesktop) : 0;
#else
    return 0;
#endif
  }

  /** @brief Check admission and record changes even when the caller only needs a boolean. */
  inline bool desktop_allowed() {
    return !active() || desktop_generation() != 0;
  }

  /** @brief Limit host settings to the authenticated console's ordinary desktop in service mode. */
  inline bool ordinary_desktop_allowed() {
#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
    if (!active()) return true;
    bool ordinary = false;
    desktop_access.observe([&] {
      const auto desktop = auroraHostServiceDesktop();
      ordinary = desktop == desktop_kind::Ordinary;
      return desktop;
    });
    return ordinary;
#else
    return true;
#endif
  }

  /**
   * @brief Test admission between data production and consumption.
   * @param generation Generation under which the data was produced.
   * @param current Currently allowed desktop generation.
   * @return True only when the data belongs to the currently admitted desktop.
   */
  inline bool same_desktop(std::uint64_t generation, std::uint64_t current) {
    return generation != 0 && generation == current;
  }

  /**
   * @brief Bound a continuous period without authorized video for one session.
   * @param since Start of the current pause on the control thread.
   * @param ready Whether a current-generation keyframe has been sent.
   * @param now Monotonic observation time.
   * @return True after 30 seconds continuously without an authorized capture.
   */
  inline bool recovery_expired(std::optional<std::chrono::steady_clock::time_point> &since,
                               bool ready, std::chrono::steady_clock::time_point now) {
    if (ready) {
      since.reset();
      return false;
    }
    if (!since) since = now;
    return now - *since >= std::chrono::seconds(30);
  }
}  // namespace aurora::host_service
