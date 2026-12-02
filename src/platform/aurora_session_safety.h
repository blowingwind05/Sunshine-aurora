/**
 * @file src/platform/aurora_session_safety.h
 * @brief Local interactive-session safety actions for the Aurora host.
 */
#pragma once

namespace platf::aurora_safety {
  /**
   * @brief Check for an interactive console and permission to request a lock, without prompting.
   *
   * @return True when the platform preflight passes. The OS may still reject the request.
   */
  bool lock_available();

  /**
   * @brief Request that the OS lock the current interactive console.
   *
   * @return True when the request was submitted. Lock completion is asynchronous.
   */
  bool lock_desktop();

  /**
   * @brief Check the current default render output for mute support without changing its state.
   *
   * @return True when the endpoint mute can be queried and appears usable.
   */
  bool output_mute_available();

  /**
   * @brief Set the current default render output's persistent mute state without changing volume.
   *
   * Resolve the output after restoring normal audio routing at session end. Mute applies
   * to the endpoint selected for this call and is left in effect after the host exits.
   *
   * @param muted Desired endpoint mute state.
   * @return True when the endpoint reports the requested state.
   */
  bool set_output_muted(bool muted);
}  // namespace platf::aurora_safety
