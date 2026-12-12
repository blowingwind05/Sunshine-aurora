/**
 * @file src/platform/windows/aurora_session_displays.h
 * @brief Temporary Windows display topology owned by an Aurora stream.
 */
#pragma once

#include "src/aurora_session_displays.h"

namespace aurora::session_display {
  /** @brief Extend the desktop onto an already enumerated, inactive MttVDD output. */
  const backend &windows_backend();

  /** @brief Report the live display-off topology independently of encoder reinitialization. */
  result windows_display_off_inventory(std::string_view device_id, display_mode mode);

  /**
   * @brief Resolve a GDI source name from the capture backend to the inventory ID.
   * @return Zero when there is no unambiguous active source with that name.
   */
  display_id windows_capture_id(std::string_view output_name);

  /** @brief Resolve a stable inventory ID to a capture name only while it has an active, unshared source. */
  std::optional<std::string> windows_capture_name(display_id id);

  /** @brief Publish the capture target held by the sole session that owns a switch. Zero releases it. */
  void set_windows_capture_target(display_id id);

  /** @brief Read the ID held by the exclusive Windows capture route. */
  display_id windows_capture_target();
}
