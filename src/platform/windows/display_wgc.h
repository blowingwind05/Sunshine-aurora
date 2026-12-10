/**
 * @file src/platform/windows/display_wgc.h
 * @brief Windows Graphics Capture handoff for the protected host's ordinary desktop.
 */
#pragma once

#ifdef AURORA_SUNSHINE_HOST
  #include <cstdint>
  #include <memory>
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
  std::shared_ptr<display_t> open_service_wgc(mem_type_e type, const std::string &name, const ::video::config_t &config,
                                            bool defer_on_failure = true);
  /** @brief Whether the active ordinary-desktop WGC reader has delivered a frame in its current generation. */
  bool service_wgc_ready();
  /** @brief Whether this worker can attempt service WGC or should use DDA. */
  bool service_wgc_enabled();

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
}  // namespace platf::dxgi
#endif
