/**
 * @file src/platform/windows/aurora_session_displays_detail.h
 * @brief Injectable display configuration access for the Windows display backend.
 */
#pragma once

#include "aurora_session_displays.h"

#include <display_device/windows/win_api_layer_interface.h>

namespace aurora::session_display::windows_detail {
  struct display_state;

  class windows_display_backend final: public backend {
  public:
    using driver_match = std::function<bool(const DISPLAYCONFIG_PATH_INFO &)>;
    windows_display_backend(std::shared_ptr<display_device::WinApiLayerInterface> api, driver_match is_mttvdd);

    bool available() const override;
    std::optional<std::vector<display>> topology() const override;
    result display_off_inventory(std::string_view device_id, display_mode mode) const;
    std::unique_ptr<lease> create(display_mode mode, status &failure) const override;
    bool supports_mixed_aspect() const override { return true; }
    display_id capture_id(std::string_view name) const;
    std::optional<std::string> capture_name(display_id id) const;

  private:
    std::shared_ptr<display_state> state;
  };
}
