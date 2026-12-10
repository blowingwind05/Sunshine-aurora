/**
 * @file src/platform/macos/aurora_privacy_coverage.h
 * @brief Coverage checks for the Mac privacy curtain using WindowServer metadata.
 */
#pragma once

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <vector>

namespace aurora_privacy::coverage {
  using clock = std::chrono::steady_clock;  ///< Clock for startup verification deadlines.
  inline constexpr auto confirmation_timeout = std::chrono::milliseconds {400};  ///< Maximum time to verify an initial snapshot.

  /** @brief Stop accepting filtered frames when coverage ends or the curtain is released. */
  class capture_lifetime {
  public:
    /** @brief Whether protected frames may still be delivered. */
    bool valid() const {
      return active.load();
    }

    /** @brief Stop filtered capture and report whether it was still active. */
    bool invalidate() {
      return active.exchange(false);
    }

  private:
    std::atomic<bool> active {true};  ///< Whether filtered frames are still accepted.
  };

  /** @brief Rectangle in global Quartz screen coordinates. */
  struct rect_t {
    double x, y, width, height;
  };

  /** @brief Public metadata for an onscreen window. */
  struct window_t {
    std::uint32_t id;
    std::int64_t owner_pid;
    std::int64_t layer;
    double alpha;
    rect_t bounds;
    bool owned_by_window_server = false;  ///< Owner identity verified from the native process path.
  };

  /** @brief Whether the curtain covers the display or may be recovered by reordering. */
  enum class result {
    unconfirmed,
    covered,
    same_layer_overlap
  };

  /** @brief Check that the rectangle has meaningful, finite coordinates. */
  inline bool valid_rect(rect_t rect) {
    return std::isfinite(rect.x) && std::isfinite(rect.y) &&
           rect.width >= 0 && rect.height >= 0 &&
           std::isfinite(rect.x + rect.width) && std::isfinite(rect.y + rect.height);
  }

  /** @brief Check overlap of nonempty rectangles, excluding shared edges. */
  constexpr bool overlaps(rect_t a, rect_t b) {
    return a.width > 0 && a.height > 0 && b.width > 0 && b.height > 0 &&
           a.x < b.x + b.width && b.x < a.x + a.width &&
           a.y < b.y + b.height && b.y < a.y + a.height;
  }

  /**
   * @brief Match small native status overlays at the top of the display.
   * @param window An entry in front of the curtain. The inspection also verifies its WindowServer owner.
   * @param display The display rectangle in Quartz coordinates.
   * @return Whether the entry fits the status area in logical points.
   */
  constexpr bool top_status_window(const window_t &window, rect_t display) {
    constexpr double status_extent = 64;
    const auto &bounds = window.bounds;
    return bounds.width <= status_extent && bounds.height <= status_extent &&
           overlaps(bounds, {display.x, display.y, display.width, status_extent});
  }

  /**
   * @brief Find the exact curtain in a front-to-back onscreen snapshot.
   * @param windows WindowServer snapshot in front-to-back order.
   * @param curtain_id ID used for the ScreenCaptureKit exclusion.
   * @param owner_pid PID of the host process.
   * @param layer Expected maximum window layer.
   * @param display Display bounds in the same Quartz coordinate system.
   * @return A covered result requires a full-size opaque curtain, with only the verified system indicator allowed in front.
   */
  inline result inspect(const std::vector<window_t> &windows, std::uint32_t curtain_id, std::int64_t owner_pid, std::int64_t layer, rect_t display) {
    if (curtain_id == 0 || !valid_rect(display) || display.width == 0 || display.height == 0) {
      return result::unconfirmed;
    }
    bool same_layer_overlap = false;
    for (const auto &window : windows) {
      if (window.id == 0 || !std::isfinite(window.alpha) || window.alpha < 0 || window.alpha > 1 || !valid_rect(window.bounds)) {
        return result::unconfirmed;
      }
      if (window.id == curtain_id) {
        const auto &bounds = window.bounds;
        const bool covers_display = bounds.x <= display.x && bounds.y <= display.y &&
          bounds.x + bounds.width >= display.x + display.width && bounds.y + bounds.height >= display.y + display.height;
        if (window.owner_pid != owner_pid || window.layer != layer || window.alpha != 1 || !covers_display) {
          return result::unconfirmed;
        }
        return same_layer_overlap ? result::same_layer_overlap : result::covered;
      }
      if (window.alpha > 0 && overlaps(window.bounds, display)) {
        if (window.owned_by_window_server && top_status_window(window, display)) {
          continue;
        }
        if (window.layer != layer) {
          return result::unconfirmed;
        }
        same_layer_overlap = true;
      }
    }
    return result::unconfirmed;
  }

  /** @brief Allow one reorder for a verified same-layer conflict, then require fresh coverage. */
  template<class Observe, class Reorder>
  bool confirm(Observe observe, Reorder reorder) {
    const auto first = observe();
    if (first == result::same_layer_overlap) {
      reorder();
      return observe() == result::covered;
    }
    return first == result::covered;
  }

  /**
   * @brief Wait for the first verified snapshot after ordering the curtain.
   * @param confirm_once Attempt to confirm the existing window without weakening coverage checks.
   * @param wait_for_retry Wait for the next snapshot, or return false on expiry or invalidation.
   * @return True only after a verified snapshot.
   */
  template<class Confirm, class Wait>
  bool confirm_initial_coverage(Confirm confirm_once, Wait wait_for_retry) {
    do {
      if (confirm_once()) {
        return true;
      }
    } while (wait_for_retry());
    return false;
  }

  /** @brief Whether a WindowServer confirmation completed within the startup verification budget. */
  inline bool fresh(clock::time_point checked, clock::time_point now) {
    return checked != clock::time_point {} && now >= checked && now - checked < confirmation_timeout;
  }
}  // namespace aurora_privacy::coverage
