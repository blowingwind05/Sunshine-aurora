/**
 * @file src/platform/windows/aurora_session_displays.h
 * @brief Temporary Windows display topology owned by an Aurora stream.
 */
#pragma once

#include "src/aurora_session_displays.h"

namespace aurora::session_display {
  /** @brief Extend the desktop onto an already enumerated, inactive MttVDD output. */
  const backend &windows_backend();

  /**
   * @brief Resolve a GDI source name from the capture backend to the inventory ID.
   * @return Zero when there is no unambiguous active source with that name.
   */
  display_id windows_capture_id(std::string_view output_name);
}
