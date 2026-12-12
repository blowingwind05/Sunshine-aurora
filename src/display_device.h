/**
 * @file src/display_device.h
 * @brief Declarations for display device handling.
 */
#pragma once

// standard includes
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

// lib includes
#include <display_device/display_power_interface.h>
#include <display_device/types.h>

// forward declarations
namespace platf {
  class deinit_t;
}

namespace config {
  struct video_t;
}

namespace rtsp_stream {
  struct launch_session_t;
}

namespace display_device {
  /**
   * @brief Initialize the implementation and perform the initial state recovery (if needed).
   * @param persistence_filepath File location for reading/saving persistent state.
   * @param video_config User's video related configuration.
   * @returns A deinit_t instance that performs cleanup when destroyed.
   *
   * @examples
   * const config::video_t &video_config { config::video };
   * const auto init_guard { init("/my/persitence/file.state", video_config) };
   * @examples_end
   */
  [[nodiscard]] std::unique_ptr<platf::deinit_t> init(const std::filesystem::path &persistence_filepath, const config::video_t &video_config);

  /**
   * @brief Map the output name to a specific display.
   * @param output_name The user-configurable output name.
   * @returns Mapped display name or empty string if the output name could not be mapped.
   *
   * @examples
   * const auto mapped_name_config { map_output_name(config::video.output_name) };
   * const auto mapped_name_custom { map_output_name("{some-device-id}") };
   * @examples_end
   */
  [[nodiscard]] std::string map_output_name(const std::string &output_name);

  /**
   * @brief Ask the platform to wake displays before detection or capture.
   * @param display_name Platform capture selector.
   * @param timeout Maximum time to wait for platform-specific wake detection.
   * @returns True if the display was already available or the wake request succeeded.
   */
  [[nodiscard]] bool wake_display(const std::string &display_name, std::chrono::milliseconds timeout);

#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
  /** @brief Request a one-time wake before opening a capture output, respecting privacy modes. */
  bool aurora_request_capture_display_wake();

  /** @brief Hold the display power requirement on the capture thread, if permitted by privacy. */
  bool aurora_hold_capture_display_awake();

  /** @brief Bound Windows capture setup and allow one reopen if an open capture produces no pixels. */
  class aurora_first_frame_recovery {
  public:
    using clock = std::chrono::steady_clock;  ///< Monotonic timer for capture recovery.
    enum class action {
      keep_capturing,  ///< Wait for a sample or keep streaming.
      reopen,  ///< Discard the stalled capture and enumerate/open again.
      stop,  ///< The ordinary stream used up its startup window.
    };

    /** @brief Service streams already have a control-thread recovery deadline. */
    aurora_first_frame_recovery(clock::time_point started, bool service):
        deadline {service ? clock::time_point::max() : started + std::chrono::seconds(5)} {}

    /** @brief Whether any real desktop sample has arrived in this capture worker. */
    [[nodiscard]] bool waiting() const { return pending; }

    /** @brief Whether startup can still retry output discovery or opening. */
    [[nodiscard]] bool expired(clock::time_point now) const { return pending && now >= deadline; }

    /** @brief Process an acquisition result and reopen once after 1.5 seconds without desktop pixels. */
    action observe(bool captured, clock::time_point opened, clock::time_point now) {
      if (captured) pending = false;
      if (expired(now)) return action::stop;
      if (pending && !reopened && now - opened >= std::chrono::milliseconds(1500)) {
        reopened = true;
        return action::reopen;
      }
      return action::keep_capturing;
    }

  private:
    const clock::time_point deadline;  ///< Ordinary startup deadline.
    bool pending = true;  ///< Cleared after the first desktop sample.
    bool reopened = false;  ///< Limits the extra reopen for silent capture to one per worker.
  };
#endif

  /**
   * @brief Keep displays awake until the returned guard is destroyed.
   * @param reason Short human-readable reason for the power assertion.
   * @returns A guard owning the platform assertion, or nullptr if unsupported or unavailable.
   */
  [[nodiscard]] std::unique_ptr<DisplayPowerGuardInterface> keep_display_awake(const std::string &reason);

  /**
   * @brief Configure the display device based on the user configuration and the session information.
   * @note This is a convenience method for calling similar method of a different signature.
   *
   * @param video_config User's video related configuration.
   * @param session Session information.
   *
   * @examples
   * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
   * const config::video_t &video_config { config::video };
   *
   * configure_display(video_config, *launch_session);
   * @examples_end
   */
  void configure_display(const config::video_t &video_config, const rtsp_stream::launch_session_t &session);

  /**
   * @brief Configure the display device using the provided configuration.
   *
   * In some cases configuring display can fail due to transient issues and
   * we will keep trying every 5 seconds, even if the stream has already started as there was
   * no possibility to apply settings before the stream start.
   *
   * Therefore, there is no return value as we still want to continue with the stream, so that
   * the users can do something about it once they are connected. Otherwise, we might
   * prevent users from logging in at all if we keep failing to apply configuration.
   *
   * @param config Configuration for the display.
   *
   * @examples
   * const SingleDisplayConfiguration valid_config { };
   * configure_display(valid_config);
   * @examples_end
   */
  void configure_display(const SingleDisplayConfiguration &config);

  /**
   * @brief Revert the display configuration and restore the previous state.
   *
   * In case the state could not be restored, by default it will be retried again in 5 seconds
   * (repeating indefinitely until success or until persistence is reset).
   *
   * @examples
   * revert_configuration();
   * @examples_end
   */
  void revert_configuration();

  /**
   * @brief Reset persisted display state and the captured initial state.
   *
   * This is normally used to get out of the "broken" state where the algorithm wants
   * to restore the initial display state, but it is no longer possible.
   *
   * This could happen if the display is no longer available or the hardware was changed
   * and the device ids no longer match.
   *
   * The user then accepts that Sunshine is not able to restore the state and "agrees" to
   * do it manually.
   *
   * @return True if persistence was reset, false otherwise.
   * @note Whether the function succeeds or fails, any of the scheduled "retries" from
   *       other methods will be stopped to not interfere with the user actions.
   *
   * @examples
   * const auto result = reset_persistence();
   * @examples_end
   */
  [[nodiscard]] bool reset_persistence();

  /**
   * @brief Enumerate the available devices.
   * @return A list of devices.
   *
   * @examples
   * const auto devices = enumerate_devices();
   * @examples_end
   */
  [[nodiscard]] EnumeratedDeviceList enumerate_devices();
#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
  [[nodiscard]] EnumeratedDeviceList aurora_virtual_displays();
  [[nodiscard]] bool aurora_display_ready();
  /**
   * @brief Check that the requested output is the only active display.
   * @param device_id ID of the virtual output.
   * @param resolution Optional source size to verify after applying a mode.
   * @return Whether the topology and optional source size match.
   */
  [[nodiscard]] bool aurora_only_display_active(const std::string &device_id, std::optional<Resolution> resolution = std::nullopt);
  /**
   * @brief Configure a virtual display for the session's negotiated video size.
   * @param device_id ID of the virtual output.
   * @param width Negotiated video width in pixels.
   * @param height Negotiated video height in pixels.
   * @return A configuration for the specified output and size, if valid.
   */
  [[nodiscard]] std::optional<SingleDisplayConfiguration> aurora_virtual_display_configuration(const std::string &device_id, int width, int height);
  /**
   * @brief Switch the desktop to a virtual output using the current video size.
   * @param width Negotiated video width in pixels.
   * @param height Negotiated video height in pixels.
   * @return ID of the active virtual output, or an empty string on failure.
   */
  [[nodiscard]] std::string aurora_close_local_displays(int width, int height);
  /** @brief Revert only display-off and run optional lease cleanup once the prior layout is back. */
  [[nodiscard]] bool aurora_restore_local_displays(std::function<void()> completed = {});
  [[nodiscard]] bool aurora_screensaver_supported();
  /** @brief Whether the authorized ordinary service desktop may try WGC. */
  [[nodiscard]] bool aurora_service_wgc_available();
  /** @brief Remove an ordinary-desktop service curtain before returning to DDA. */
  void aurora_release_service_curtain();
  [[nodiscard]] bool aurora_wgc_capture_selected();
  void aurora_try_wgc_for_auto_capture(bool enabled);
  [[nodiscard]] bool aurora_screensaver_active();
  /**
   * @brief Queue an artwork refresh for the active standard Windows curtain.
   * @return True when the active curtain accepts a live refresh.
   */
  [[nodiscard]] bool aurora_screensaver_refresh_artwork();
  [[nodiscard]] bool aurora_screensaver_acquire();
  void aurora_screensaver_release();
#endif

  /**
   * @brief A tag structure indicating that configuration parsing has failed.
   */
  struct failed_to_parse_tag_t {};

  /**
   * @brief A tag structure indicating that configuration is disabled.
   */
  struct configuration_disabled_tag_t {};

  /**
   * @brief Parse the user configuration and the session information.
   * @param video_config User's video related configuration.
   * @param session Session information.
   * @return Parsed single display configuration or
   *         a tag indicating that the parsing has failed or
   *         a tag indicating that the user does not want to perform any configuration.
   *
   * @examples
   * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
   * const config::video_t &video_config { config::video };
   *
   * const auto config { parse_configuration(video_config, *launch_session) };
   * if (const auto *parsed_config { std::get_if<SingleDisplayConfiguration>(&result) }; parsed_config) {
   *    configure_display(*config);
   * }
   * @examples_end
   */
  [[nodiscard]] std::variant<failed_to_parse_tag_t, configuration_disabled_tag_t, SingleDisplayConfiguration> parse_configuration(const config::video_t &video_config, const rtsp_stream::launch_session_t &session);
}  // namespace display_device
