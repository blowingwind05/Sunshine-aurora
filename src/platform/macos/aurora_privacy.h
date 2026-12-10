/**
 * @file src/platform/macos/aurora_privacy.h
 * @brief Lifetime and shared capture object for a protected Aurora session.
 */
#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <string_view>

#include <CoreGraphics/CoreGraphics.h>
#include <CoreMedia/CoreMedia.h>

namespace aurora_privacy {
  struct session_t;
  using session_ptr = std::shared_ptr<session_t>;
  struct capture_t;
  using capture_ptr = std::shared_ptr<capture_t>;

  void run_main_loop(const std::function<bool()> &quitting);
  /** @brief Check whether the current display and screen recording permission allow a curtain. */
  bool supported(std::string_view selected_display);
  /**
   * @brief Cover the local display and prepare a confirmed ScreenCaptureKit stream.
   * @param selected_display Configured capture display, or empty for the main display.
   * @param width Negotiated video frame width.
   * @param height Negotiated video frame height.
   * @param fps Negotiated frame rate.
   * @param show_cursor Whether the captured video should contain the host cursor.
   * @param timeout Total budget for preparing the curtain and verifying capture.
   * @return Armed session or an empty pointer if privacy could not be established.
   */
  session_ptr begin(std::string_view selected_display, int width, int height, int fps,
                    bool show_cursor = true, std::chrono::milliseconds timeout = std::chrono::seconds(15));
  /** @brief Stop filtered capture and schedule removal of the curtain on the AppKit thread. */
  void end(const session_ptr &session);
  /** @brief Wait until AppKit has ordered out and closed the curtain. */
  bool wait_released(const session_ptr &session, std::chrono::milliseconds timeout);
  /**
   * @brief Queue the saved image or default artwork for the active curtain.
   * @param reset Whether to clear the custom artwork.
   * @return True when an update was queued for an active curtain.
   */
  bool refresh_artwork(bool reset);
  session_ptr current();
  /** @brief Whether the initialized filtered capture can still deliver video. */
  bool healthy(const session_ptr &session);
  /** @brief Whether the live filtered capture has delivered a frame after curtain startup. */
  bool capture_ready(const session_ptr &session);
  /** @brief Record that the capture worker accepted a real filtered frame. */
  void confirm_capture(const capture_ptr &capture);
  capture_ptr current_capture(const session_ptr &session);
  /** @brief Gate delivery while physical coverage is being rechecked or a source was replaced. */
  bool frames_allowed(const session_ptr &session, const capture_ptr &capture);
  /** @brief Verify a replacement source with the existing curtain exclusion before changing the active source. */
  capture_ptr prepare_capture(const session_ptr &session, CGDirectDisplayID display, int width, int height, int fps,
                              bool show_cursor, std::chrono::milliseconds timeout);
  /** @brief Publish the verified replacement together with its exact input target. */
  bool activate_capture(const session_ptr &session, const capture_ptr &capture, const std::function<bool()> &commit_target = {});
  CGDirectDisplayID display_id(const capture_ptr &capture);
  CMSampleBufferRef copy_first_frame(const capture_ptr &capture);
  CMSampleBufferRef copy_frame(const capture_ptr &capture, std::chrono::nanoseconds timeout);
}
