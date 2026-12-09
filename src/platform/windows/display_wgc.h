/**
 * @file src/platform/windows/display_wgc.h
 * @brief Windows Graphics Capture handoff for the protected host's ordinary desktop.
 */
#pragma once

#ifdef AURORA_SUNSHINE_HOST
  #include <Windows.h>
  #include <array>
  #include <chrono>
  #include <cstdint>
  #include <functional>
  #include <memory>
  #include <optional>
  #include <string>

  #include "src/aurora_host_service.h"

namespace video {
  struct config_t;
}

namespace platf {
  enum class mem_type_e : int;
  class display_t;
}

namespace platf::dxgi {
  /** @brief Return the current capture generation only while Default owns input and WGC may run. */
  inline std::uint64_t service_wgc_generation() {
    if (!aurora::host_service::active()) return 0;
    auto desktop = aurora::host_service::desktop_kind::Denied;
    const auto generation = aurora::host_service::desktop_access.observe([&] {
      desktop = auroraHostServiceDesktop();
      return desktop;
    }, true);
    return desktop == aurora::host_service::desktop_kind::Ordinary ? generation : 0;
  }

  /** @brief Open the existing WGC backend under the ordinary service desktop lease. */
  std::shared_ptr<display_t> open_service_wgc(mem_type_e type, const std::string &name, const ::video::config_t &config);
  /** @brief Whether the live ordinary WGC capture is producing real frames. */
  bool service_wgc_ready();
  /** @brief Whether this worker can attempt service WGC or should use DDA. */
  bool service_wgc_enabled();
  /** @brief Whether the current live capture has confirmed exclusion for the shown curtain. */
  bool service_wgc_privacy_verified();

  /**
   * @brief Set the curtain's physical-cursor preference on the live cursorless service worker.
   * @param hide Whether the visible privacy curtain requests a hidden physical cursor.
   */
  void set_service_wgc_hide_physical_cursor(bool hide);

  /**
   * @brief Check whether the live desktop WGC capture has verified cursor exclusion.
   * @return Whether the active in-process capture excludes the cursor.
   */
  bool wgc_excludes_cursor();

  /** @brief One short exclusion check on the monitor actually being streamed. */
  struct wgc_privacy_probe {
    static constexpr int side = 16;  ///< Width and height of the test region in device pixels.
    static constexpr std::array<COLORREF, 4> colors {
      RGB(241, 29, 137), RGB(17, 211, 65), RGB(43, 79, 227), RGB(251, 187, 21)
    };  ///< Four reference quadrants, painted under the excluded curtain.
    std::uint64_t id = 0;  ///< Unique check identifier on the live backend.
    RECT screen {};  ///< Test region in desktop coordinates.

    /** @brief Match four captured BGRA pixels in quadrant order, ignoring alpha. */
    [[nodiscard]] static bool matches(const std::array<std::uint32_t, 4> &pixels) {
      for (std::size_t i = 0; i < colors.size(); ++i) {
        const auto expected = (std::uint32_t {GetRValue(colors[i])} << 16) |
                              (std::uint32_t {GetGValue(colors[i])} << 8) | GetBValue(colors[i]);
        if ((pixels[i] & 0xFFFFFFu) != expected) return false;
      }
      return true;
    }
  };

  /** @brief Pause WGC publication and begin checking the current capture target. */
  std::optional<wgc_privacy_probe> begin_wgc_privacy_probe();
  /** @brief Paint the pattern behind the shown curtain and check the resulting capture. */
  bool verify_wgc_privacy_probe(const wgc_privacy_probe &probe, std::chrono::milliseconds timeout, const std::function<bool()> &paint);
  /** @brief Resume publication after marker removal, or retire this WGC backend on failure. */
  bool finish_wgc_privacy_probe(const wgc_privacy_probe &probe, bool verified);
  /** @brief Clear a proof when the corresponding curtain closes. */
  void release_wgc_privacy_probe(const wgc_privacy_probe &probe);
}
#endif
