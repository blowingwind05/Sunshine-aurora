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
  /** @brief Whether this engine instance was launched as a managed service worker. */
  inline bool active() {
#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
    return auroraHostServiceMode();
#else
    return false;
#endif
  }

  /** @brief Accept the current desktop only with runtime authorization in service mode. */
  inline bool desktop_allowed() {
#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
    return !active() || auroraHostServiceDesktopAllowed();
#else
    return true;
#endif
  }

  /**
   * @brief Invalidate queued data from a desktop when capture is lost or policy denies it.
   *
   * The runtime decision and desktop generation are observed under the same lock.
   * A rejected observation latches an invalidation even if the next poll is allowed.
   */
  class desktop_access_t {
  public:
    /**
     * @brief Sample authorization in order with capture invalidation.
     * @param allowed Callable querying current desktop admission.
     * @return Current generation when allowed, or zero while denied.
     */
    template<class Check>
    std::uint64_t observe(Check allowed) {
      std::lock_guard lock {mutex};
      const bool now_allowed = allowed();
      if (!now_allowed && was_allowed) ++generation;
      was_allowed = now_allowed;
      return now_allowed ? generation : 0;
    }

    /** @brief Retire a lost capture even when the runtime still allows the desktop. */
    void invalidate_capture() {
      std::lock_guard lock {mutex};
      ++generation;
    }

  private:
    std::mutex mutex;  ///< Serialize policy observations and capture invalidation.
    std::uint64_t generation = 1;  ///< Nonzero identifier for the current desktop generation.
    bool was_allowed = false;  ///< Previous runtime decision.
  };

  /** @brief Service-wide desktop generation shared by capture, network and input. */
  inline desktop_access_t desktop_access;

  /** @brief Read the allowed generation in service mode, or zero without a service lease. */
  inline std::uint64_t desktop_generation() {
    return active() ? desktop_access.observe(desktop_allowed) : 0;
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
