/**
 * @file src/display_device.cpp
 * @brief Definitions for display device handling.
 */
// header include
#include "display_device.h"

// standard includes
#include <algorithm>
#include <cctype>
#include <cwchar>
#include <mutex>
#include <regex>
#include <string_view>
#include <unordered_set>

// lib includes
#include <boost/algorithm/string.hpp>
#include <display_device/audio_context_interface.h>
#include <display_device/file_settings_persistence.h>
#include <display_device/json.h>
#include <display_device/retry_scheduler.h>
#include <display_device/settings_manager_interface.h>

// local includes
#include "audio.h"
#include "platform/common.h"
#include "rtsp.h"
#include "utility.h"

// platform-specific includes
#ifdef _WIN32
  #include <display_device/windows/settings_manager.h>
  #include <display_device/windows/win_api_layer.h>
  #include <display_device/windows/win_display_device.h>
  #if defined(AURORA_SUNSHINE_HOST)
    #include "AuroraHostPrivacyOverlay.h"
    #include "aurora_privacy_appearance.h"
    #include "platform/windows/aurora_physical_cursor.h"
    #include "platform/windows/display_wgc.h"
    #include <atomic>
    #include <display_device/windows/win_api_utils.h>
    #include <future>
    #include <set>
    #include <thread>
    #include <dwmapi.h>
    #include <setupapi.h>
    #include "AuroraHostPrivacyImage.h"
  #endif
#endif

#ifdef __APPLE__
  #include <display_device/macos/display_power.h>
  #include <display_device/macos/mac_api_layer.h>
  #include <display_device/macos/mac_display_device.h>
  #include <display_device/macos/settings_manager.h>
#endif

namespace display_device {
  namespace {
    constexpr std::chrono::milliseconds DEFAULT_RETRY_INTERVAL {5000};

    /**
     * @brief A global for the settings manager interface and other settings whose lifetime is managed by `display_device::init(...)`.
     */
    struct {
      std::mutex mutex {};
      std::chrono::milliseconds config_revert_delay {0};
      std::unique_ptr<RetryScheduler<SettingsManagerInterface>> sm_instance {nullptr};
    } DD_DATA;

#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
    std::atomic<bool> aurora_display_off_active = false;  ///< Suppress power requests until privacy topology is reverted.
#endif

    /**
     * @brief Helper class for capturing audio context when the API demands it.
     *
     * The capture is needed to be done in case some of the displays are going
     * to be deactivated before the stream starts. In this case the audio context
     * will be captured for this display and can be restored once it is turned back.
     */
    class sunshine_audio_context_t: public AudioContextInterface {
    public:
      [[nodiscard]] bool capture() override {
        return context_scheduler.execute([](auto &audio_context) {
          // Explicitly releasing the context first in case it was not release yet so that it can be potentially cleaned up.
          audio_context = boost::none;
          audio_context = audio_context_t {};

          // Always say that we have captured it successfully as otherwise the settings change procedure will be aborted.
          return true;
        });
      }

      [[nodiscard]] bool isCaptured() const override {
        return context_scheduler.execute([](const auto &audio_context) {
          if (audio_context) {
            // In case we still have context we need to check whether it was released or not.
            // If it was released we can pretend that we no longer have it as it will be immediately cleaned up in `capture` method before we acquire new context.
            return !audio_context->released;
          }

          return false;
        });
      }

      void release() override {
        context_scheduler.schedule([](auto &audio_context, auto &stop_token) {
          if (audio_context) {
            audio_context->released = true;

            const auto *audio_ctx_ptr = audio_context->audio_ctx_ref.get();
            if (audio_ctx_ptr && !audio::is_audio_ctx_sink_available(*audio_ctx_ptr) && audio_context->retry_counter > 0) {
              // It is possible that the audio sink is not immediately available after the display is turned on.
              // Therefore, we will hold on to the audio context a little longer, until it is either available
              // or we time out.
              --audio_context->retry_counter;
              return;
            }
          }

          audio_context = boost::none;
          stop_token.requestStop();
        },
                                   SchedulerOptions {.m_sleep_durations = {2s}});
      }

    private:
      struct audio_context_t {
        /**
         * @brief A reference to the audio context that will automatically extend the audio session.
         * @note It is auto-initialized here for convenience.
         */
        decltype(audio::get_audio_ctx_ref()) audio_ctx_ref {audio::get_audio_ctx_ref()};

        /**
         * @brief Will be set to true if the capture was released, but we still have to keep the context around, because the device is not available.
         */
        bool released {false};

        /**
         * @brief How many times to check if the audio sink is available before giving up.
         */
        int retry_counter {15};
      };

      RetryScheduler<boost::optional<audio_context_t>> context_scheduler {std::make_unique<boost::optional<audio_context_t>>(boost::none)};
    };

    /**
     * @brief Convert string to unsigned int.
     * @note For random reason there is std::stoi, but not std::stou...
     * @param value String to be converted
     * @return Parsed unsigned integer.
     */
    unsigned int stou(const std::string &value) {
      unsigned long result {std::stoul(value)};
      if (result > std::numeric_limits<unsigned int>::max()) {
        throw std::out_of_range("stou");
      }
      return (int) result;
    }

#ifdef __APPLE__
    bool is_unsigned_integer(std::string_view value) {
      return !value.empty() && std::ranges::all_of(value, [](unsigned char character) {
        return std::isdigit(character);
      });
    }
#endif

    std::string_view apply_result_name(SettingsManagerInterface::ApplyResult result) {
      using enum SettingsManagerInterface::ApplyResult;

      switch (result) {
        case Ok:
          return "Ok";
        case ApiTemporarilyUnavailable:
          return "ApiTemporarilyUnavailable";
        case DevicePrepFailed:
          return "DevicePrepFailed";
        case PrimaryDevicePrepFailed:
          return "PrimaryDevicePrepFailed";
        case DisplayModePrepFailed:
          return "DisplayModePrepFailed";
        case HdrStatePrepFailed:
          return "HdrStatePrepFailed";
        case PersistenceSaveFailed:
          return "PersistenceSaveFailed";
      }

      return "Unknown";
    }

    /**
     * @brief Parse resolution value from the string.
     * @param input String to be parsed.
     * @param output Reference to output variable to fill in.
     * @returns True on successful parsing (empty string allowed), false otherwise.
     *
     * @examples
     * std::optional<Resolution> resolution;
     * if (parse_resolution_string("1920x1080", resolution)) {
     *   if (resolution) {
     *     BOOST_LOG(info) << "Value was specified";
     *   }
     *   else {
     *     BOOST_LOG(info) << "Value was empty";
     *   }
     * }
     * @examples_end
     */
    bool parse_resolution_string(const std::string &input, std::optional<Resolution> &output) {
      const std::string trimmed_input {boost::algorithm::trim_copy(input)};
      const std::regex resolution_regex {R"(^(\d+)x(\d+)$)"};

      if (std::smatch match; std::regex_match(trimmed_input, match, resolution_regex)) {
        try {
          output = Resolution {
            stou(match[1].str()),
            stou(match[2].str())
          };
          return true;
        } catch (const std::out_of_range &) {
          BOOST_LOG(error) << "Failed to parse resolution string " << trimmed_input << " (number out of range).";
        } catch (const std::exception &err) {
          BOOST_LOG(error) << "Failed to parse resolution string " << trimmed_input << ":\n"
                           << err.what();
        }
      } else {
        if (trimmed_input.empty()) {
          output = std::nullopt;
          return true;
        }

        BOOST_LOG(error) << "Failed to parse resolution string " << trimmed_input << R"(. It must match a "1920x1080" pattern!)";
      }

      return false;
    }

    /**
     * @brief Parse refresh rate value from the string.
     * @param input String to be parsed.
     * @param output Reference to output variable to fill in.
     * @param allow_decimal_point Specify whether the decimal point is allowed or not.
     * @returns True on successful parsing (empty string allowed), false otherwise.
     *
     * @examples
     * std::optional<FloatingPoint> refresh_rate;
     * if (parse_refresh_rate_string("59.95", refresh_rate)) {
     *   if (refresh_rate) {
     *     BOOST_LOG(info) << "Value was specified";
     *   }
     *   else {
     *     BOOST_LOG(info) << "Value was empty";
     *   }
     * }
     * @examples_end
     */
    bool parse_refresh_rate_string(const std::string &input, std::optional<FloatingPoint> &output, const bool allow_decimal_point = true) {
      static const auto is_zero {[](const auto &character) {
        return character == '0';
      }};
      const std::string trimmed_input {boost::algorithm::trim_copy(input)};
      const std::regex refresh_rate_regex {allow_decimal_point ? R"(^(\d+)(?:\.(\d+))?$)" : R"(^(\d+)$)"};

      if (std::smatch match; std::regex_match(trimmed_input, match, refresh_rate_regex)) {
        try {
          // Here we are trimming zeros from the string to possibly reduce out of bounds case
          std::string trimmed_match_1 {boost::algorithm::trim_left_copy_if(match[1].str(), is_zero)};
          if (trimmed_match_1.empty()) {
            trimmed_match_1 = "0"s;  // Just in case ALL the string is full of zeros, we want to leave one
          }

          std::string trimmed_match_2;
          if (allow_decimal_point && match[2].matched) {
            trimmed_match_2 = boost::algorithm::trim_right_copy_if(match[2].str(), is_zero);
          }

          if (!trimmed_match_2.empty()) {
            // We have a decimal point and will have to split it into numerator and denominator.
            // For example:
            //   59.995:
            //     numerator = 59995
            //     denominator = 1000

            // We are essentially removing the decimal point here: 59.995 -> 59995
            const std::string numerator_str {trimmed_match_1 + trimmed_match_2};
            const auto numerator {stou(numerator_str)};

            // Here we are counting decimal places and calculating denominator: 10^decimal_places
            const auto denominator {static_cast<unsigned int>(std::pow(10, trimmed_match_2.size()))};

            output = Rational {numerator, denominator};
          } else {
            // We do not have a decimal point, just a valid number.
            // For example:
            //   60:
            //     numerator = 60
            //     denominator = 1
            output = Rational {stou(trimmed_match_1), 1};
          }
          return true;
        } catch (const std::out_of_range &) {
          BOOST_LOG(error) << "Failed to parse refresh rate string " << trimmed_input << " (number out of range).";
        } catch (const std::exception &err) {
          BOOST_LOG(error) << "Failed to parse refresh rate string " << trimmed_input << ":\n"
                           << err.what();
        }
      } else {
        if (trimmed_input.empty()) {
          output = std::nullopt;
          return true;
        }

        BOOST_LOG(error) << "Failed to parse refresh rate string " << trimmed_input << ". Must have a pattern of " << (allow_decimal_point ? R"("123" or "123.456")" : R"("123")") << "!";
      }

      return false;
    }

    /**
     * @brief Parse device preparation option from the user configuration and the session information.
     * @param video_config User's video related configuration.
     * @returns Parsed device preparation value we need to use.
     *          Empty optional if no preparation nor configuration shall take place.
     *
     * @examples
     * const config::video_t &video_config { config::video };
     * const auto device_prep_option = parse_device_prep_option(video_config);
     * @examples_end
     */
    std::optional<SingleDisplayConfiguration::DevicePreparation> parse_device_prep_option(const config::video_t &video_config) {
      using enum config::video_t::dd_t::config_option_e;
      using enum SingleDisplayConfiguration::DevicePreparation;

      switch (video_config.dd.configuration_option) {
        case verify_only:
          return VerifyOnly;
        case ensure_active:
          return EnsureActive;
        case ensure_primary:
          return EnsurePrimary;
        case ensure_only_display:
          return EnsureOnlyDisplay;
        case disabled:
          break;
      }

      return std::nullopt;
    }

    /**
     * @brief Parse resolution option from the user configuration and the session information.
     * @param video_config User's video related configuration.
     * @param session Session information.
     * @param config A reference to a display config object that will be modified on success.
     * @returns True on successful parsing, false otherwise.
     *
     * @examples
     * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
     * const config::video_t &video_config { config::video };
     *
     * SingleDisplayConfiguration config;
     * const bool success = parse_resolution_option(video_config, *launch_session, config);
     * @examples_end
     */
    bool parse_resolution_option(const config::video_t &video_config, const rtsp_stream::launch_session_t &session, SingleDisplayConfiguration &config) {
      using resolution_option_e = config::video_t::dd_t::resolution_option_e;

      switch (video_config.dd.resolution_option) {
        case resolution_option_e::automatic:
          {
            if (!session.enable_sops) {
              BOOST_LOG(warning) << R"(Sunshine is configured to change resolution automatically, but the "Optimize game settings" is not set in the client! Resolution will not be changed.)";
            } else if (session.width >= 0 && session.height >= 0) {
              config.m_resolution = Resolution {
                static_cast<unsigned int>(session.width),
                static_cast<unsigned int>(session.height)
              };
            } else {
              BOOST_LOG(error) << "Resolution provided by client session config is invalid: " << session.width << "x" << session.height;
              return false;
            }
            break;
          }
        case resolution_option_e::manual:
          {
            if (!session.enable_sops) {
              BOOST_LOG(warning) << R"(Sunshine is configured to change resolution manually, but the "Optimize game settings" is not set in the client! Resolution will not be changed.)";
            } else {
              if (!parse_resolution_string(video_config.dd.manual_resolution, config.m_resolution)) {
                BOOST_LOG(error) << "Failed to parse manual resolution string!";
                return false;
              }

              if (!config.m_resolution) {
                BOOST_LOG(error) << "Manual resolution must be specified!";
                return false;
              }
            }
            break;
          }
        case resolution_option_e::disabled:
          break;
      }

      return true;
    }

    /**
     * @brief Parse refresh rate option from the user configuration and the session information.
     * @param video_config User's video related configuration.
     * @param session Session information.
     * @param config A reference to a config object that will be modified on success.
     * @returns True on successful parsing, false otherwise.
     *
     * @examples
     * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
     * const config::video_t &video_config { config::video };
     *
     * SingleDisplayConfiguration config;
     * const bool success = parse_refresh_rate_option(video_config, *launch_session, config);
     * @examples_end
     */
    bool parse_refresh_rate_option(const config::video_t &video_config, const rtsp_stream::launch_session_t &session, SingleDisplayConfiguration &config) {
      using refresh_rate_option_e = config::video_t::dd_t::refresh_rate_option_e;

      switch (video_config.dd.refresh_rate_option) {
        case refresh_rate_option_e::automatic:
          {
            if (session.fps >= 0) {
              config.m_refresh_rate = Rational {static_cast<unsigned int>(session.fps), 1};
            } else {
              BOOST_LOG(error) << "FPS value provided by client session config is invalid: " << session.fps;
              return false;
            }
            break;
          }
        case refresh_rate_option_e::manual:
          {
            if (!parse_refresh_rate_string(video_config.dd.manual_refresh_rate, config.m_refresh_rate)) {
              BOOST_LOG(error) << "Failed to parse manual refresh rate string!";
              return false;
            }

            if (!config.m_refresh_rate) {
              BOOST_LOG(error) << "Manual refresh rate must be specified!";
              return false;
            }
            break;
          }
        case refresh_rate_option_e::disabled:
          break;
      }

      return true;
    }

    /**
     * @brief Parse HDR option from the user configuration and the session information.
     * @param video_config User's video related configuration.
     * @param session Session information.
     * @returns Parsed HDR state value we need to switch to.
     *          Empty optional if no action is required.
     *
     * @examples
     * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
     * const config::video_t &video_config { config::video };
     * const auto hdr_option = parse_hdr_option(video_config, *launch_session);
     * @examples_end
     */
    std::optional<HdrState> parse_hdr_option(const config::video_t &video_config, const rtsp_stream::launch_session_t &session) {
      using hdr_option_e = config::video_t::dd_t::hdr_option_e;

      switch (video_config.dd.hdr_option) {
        case hdr_option_e::automatic:
          return session.enable_hdr ? HdrState::Enabled : HdrState::Disabled;
        case hdr_option_e::disabled:
          break;
      }

      return std::nullopt;
    }

    /**
     * @brief Indicates which remapping fields and config structure shall be used.
     */
    enum class remapping_type_e {
      mixed,  ///! Both reseolution and refresh rate may be remapped
      resolution_only,  ///! Only resolution will be remapped
      refresh_rate_only  ///! Only refresh rate will be remapped
    };

    /**
     * @brief Determine the ramapping type from the user config.
     * @param video_config User's video related configuration.
     * @returns Enum value if remapping can be performed, null optional if remapping shall be skipped.
     */
    std::optional<remapping_type_e> determine_remapping_type(const config::video_t &video_config) {
      using dd_t = config::video_t::dd_t;
      const bool auto_resolution {video_config.dd.resolution_option == dd_t::resolution_option_e::automatic};
      const bool auto_refresh_rate {video_config.dd.refresh_rate_option == dd_t::refresh_rate_option_e::automatic};

      if (auto_resolution && auto_refresh_rate) {
        return remapping_type_e::mixed;
      }

      if (auto_resolution) {
        return remapping_type_e::resolution_only;
      }

      if (auto_refresh_rate) {
        return remapping_type_e::refresh_rate_only;
      }

      return std::nullopt;
    }

    /**
     * @brief Enumerates supported contains remapping data parsed from the string options.
     */
    struct parsed_remapping_entry_t {
      std::optional<Resolution> requested_resolution;
      std::optional<FloatingPoint> requested_fps;
      std::optional<Resolution> final_resolution;
      std::optional<FloatingPoint> final_refresh_rate;
    };

    /**
     * @brief Check if resolution is to be mapped based on remmaping type.
     * @param type Remapping type to check.
     * @returns True if resolution is to be mapped, false otherwise.
     */
    bool is_resolution_mapped(const remapping_type_e type) {
      return type == remapping_type_e::resolution_only || type == remapping_type_e::mixed;
    }

    /**
     * @brief Check if FPS is to be mapped based on remmaping type.
     * @param type Remapping type to check.
     * @returns True if FPS is to be mapped, false otherwise.
     */
    bool is_fps_mapped(const remapping_type_e type) {
      return type == remapping_type_e::refresh_rate_only || type == remapping_type_e::mixed;
    }

    /**
     * @brief Parse the remapping entry from the config into an internal structure.
     * @param entry Entry to parse.
     * @param type Specify which entry fields should be parsed.
     * @returns Parsed structure or null optional if a necessary field could not be parsed.
     */
    std::optional<parsed_remapping_entry_t> parse_remapping_entry(const config::video_t::dd_t::mode_remapping_entry_t &entry, const remapping_type_e type) {
      parsed_remapping_entry_t result {};

      if (is_resolution_mapped(type) && (!parse_resolution_string(entry.requested_resolution, result.requested_resolution) || !parse_resolution_string(entry.final_resolution, result.final_resolution))) {
        return std::nullopt;
      }

      if (is_fps_mapped(type) && (!parse_refresh_rate_string(entry.requested_fps, result.requested_fps, false) || !parse_refresh_rate_string(entry.final_refresh_rate, result.final_refresh_rate))) {
        return std::nullopt;
      }

      return result;
    }

    /**
     * @brief Remap the the requested display mode based on the config.
     * @param video_config User's video related configuration.
     * @param session Session information.
     * @param config A reference to a config object that will be modified on success.
     * @returns True if the remapping was performed or skipped, false if remapping has failed due to invalid config.
     *
     * @examples
     * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
     * const config::video_t &video_config { config::video };
     *
     * SingleDisplayConfiguration config;
     * const bool success = remap_display_mode_if_needed(video_config, *launch_session, config);
     * @examples_end
     */
    bool remap_display_mode_if_needed(const config::video_t &video_config, const rtsp_stream::launch_session_t &session, SingleDisplayConfiguration &config) {
      const auto remapping_type {determine_remapping_type(video_config)};
      if (!remapping_type) {
        return true;
      }

      const auto &remapping_list {[&]() {
        using enum remapping_type_e;

        switch (*remapping_type) {
          case resolution_only:
            return video_config.dd.mode_remapping.resolution_only;
          case refresh_rate_only:
            return video_config.dd.mode_remapping.refresh_rate_only;
          case mixed:
          default:
            return video_config.dd.mode_remapping.mixed;
        }
      }()};

      if (remapping_list.empty()) {
        BOOST_LOG(debug) << "No values are available for display mode remapping.";
        return true;
      }
      BOOST_LOG(debug) << "Trying to remap display modes...";

      const auto entry_to_string {[type = *remapping_type](const config::video_t::dd_t::mode_remapping_entry_t &entry) {
        const bool mapping_resolution {is_resolution_mapped(type)};
        const bool mapping_fps {is_fps_mapped(type)};

        // clang-format off
        return (mapping_resolution ? "  - requested resolution: "s + entry.requested_resolution + "\n" : "") +
               (mapping_fps ?        "  - requested FPS: "s + entry.requested_fps + "\n" : "") +
               (mapping_resolution ? "  - final resolution: "s + entry.final_resolution + "\n" : "") +
               (mapping_fps ?        "  - final refresh rate: "s + entry.final_refresh_rate : "");
        // clang-format on
      }};

      for (const auto &entry : remapping_list) {
        const auto parsed_entry {parse_remapping_entry(entry, *remapping_type)};
        if (!parsed_entry) {
          BOOST_LOG(error) << "Failed to parse remapping entry from:\n"
                           << entry_to_string(entry);
          return false;
        }

        if (!parsed_entry->final_resolution && !parsed_entry->final_refresh_rate) {
          BOOST_LOG(error) << "At least one final value must be set for remapping display modes! Entry:\n"
                           << entry_to_string(entry);
          return false;
        }

        if (!session.enable_sops && (parsed_entry->requested_resolution || parsed_entry->final_resolution)) {
          BOOST_LOG(warning) << R"(Skipping remapping entry, because the "Optimize game settings" is not set in the client! Entry:\n)"
                             << entry_to_string(entry);
          continue;
        }

        // Note: at this point config should already have parsed resolution set.
        if (parsed_entry->requested_resolution && parsed_entry->requested_resolution != config.m_resolution) {
          BOOST_LOG(verbose) << "Skipping remapping because requested resolutions do not match! Entry:\n"
                             << entry_to_string(entry);
          continue;
        }

        // Note: at this point config should already have parsed refresh rate set.
        if (parsed_entry->requested_fps && parsed_entry->requested_fps != config.m_refresh_rate) {
          BOOST_LOG(verbose) << "Skipping remapping because requested FPS do not match! Entry:\n"
                             << entry_to_string(entry);
          continue;
        }

        BOOST_LOG(info) << "Remapping requested display mode. Entry:\n"
                        << entry_to_string(entry);
        if (parsed_entry->final_resolution) {
          config.m_resolution = parsed_entry->final_resolution;
        }
        if (parsed_entry->final_refresh_rate) {
          config.m_refresh_rate = parsed_entry->final_refresh_rate;
        }
        break;
      }

      return true;
    }

    /**
     * @brief Construct a settings manager interface to manage display device settings.
     * @param persistence_filepath File location for saving persistent state.
     * @param video_config User's video related configuration.
     * @return An interface or nullptr if the OS does not support the interface.
     */
    std::unique_ptr<SettingsManagerInterface> make_settings_manager([[maybe_unused]] const std::filesystem::path &persistence_filepath, [[maybe_unused]] const config::video_t &video_config) {
#ifdef _WIN32
      return std::make_unique<SettingsManager>(
        std::make_shared<WinDisplayDevice>(std::make_shared<WinApiLayer>()),
        std::make_shared<sunshine_audio_context_t>(),
        std::make_unique<PersistentState>(
          std::make_shared<FileSettingsPersistence>(persistence_filepath)
        ),
        WinWorkarounds {
          .m_hdr_blank_delay = video_config.dd.wa.hdr_toggle_delay != std::chrono::milliseconds::zero() ? std::make_optional(video_config.dd.wa.hdr_toggle_delay) : std::nullopt
        }
      );
#elif defined(__APPLE__)
      return std::make_unique<MacSettingsManager>(
        std::make_shared<MacDisplayDevice>(std::make_shared<MacApiLayer>()),
        std::make_shared<sunshine_audio_context_t>(),
        std::make_unique<MacPersistentState>(
          std::make_shared<FileSettingsPersistence>(persistence_filepath)
        ),
        MacWorkarounds {}
      );
#else
      return nullptr;
#endif
    }

    std::unique_ptr<DisplayPowerInterface> make_display_power() {
#ifdef __APPLE__
      return std::make_unique<MacDisplayPower>(std::make_shared<MacApiLayer>());
#else
      return nullptr;
#endif
    }

    /**
     * @brief Defines the "revert config" algorithms.
     */
    enum class revert_option_e {
      try_once,  ///< Try reverting once and then abort.
      try_indefinitely,  ///< Keep trying to revert indefinitely.
      try_indefinitely_with_delay  ///< Keep trying to revert indefinitely, but delay the first try by some amount of time.
    };

    /**
     * @brief Reverts the configuration based on the provided option.
     * @note This is function does not lock mutex.
     */
    void revert_configuration_unlocked(const revert_option_e option) {
      if (!DD_DATA.sm_instance) {
        // Platform is not supported, nothing to do.
        return;
      }

      // Note: by default the executor function is immediately executed in the calling thread. With delay, we want to avoid that.
      SchedulerOptions scheduler_option {.m_sleep_durations = {DEFAULT_RETRY_INTERVAL}};
      if (option == revert_option_e::try_indefinitely_with_delay && DD_DATA.config_revert_delay > std::chrono::milliseconds::zero()) {
        scheduler_option.m_sleep_durations = {DD_DATA.config_revert_delay, DEFAULT_RETRY_INTERVAL};
        scheduler_option.m_execution = SchedulerOptions::Execution::ScheduledOnly;
      }

      DD_DATA.sm_instance->schedule([try_once = (option == revert_option_e::try_once), tried_out_devices = StringSet {}](auto &settings_iface, auto &stop_token) mutable {
        if (try_once) {
          [[maybe_unused]] const auto result = settings_iface.revertSettings();
#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
          if (result == SettingsManagerInterface::RevertResult::Ok) aurora_display_off_active = false;
#endif
          stop_token.requestStop();
          return;
        }

        auto available_devices {[&settings_iface]() {
          const auto devices {settings_iface.enumAvailableDevices()};
          StringSet parsed_devices;

          std::transform(
            std::begin(devices),
            std::end(devices),
            std::inserter(parsed_devices, std::end(parsed_devices)),
            [](const auto &device) {
              return device.m_device_id + " - " + device.m_friendly_name;
            }
          );

          return parsed_devices;
        }()};
        if (available_devices == tried_out_devices) {
          BOOST_LOG(debug) << "Skipping reverting configuration, because no newly added/removed devices were detected since last check. Currently available devices:\n"
                           << toJson(available_devices);
          return;
        }

        using enum SettingsManagerInterface::RevertResult;
        if (const auto result {settings_iface.revertSettings()}; result == Ok) {
#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
          aurora_display_off_active = false;
#endif
          stop_token.requestStop();
          return;
        } else if (result == ApiTemporarilyUnavailable) {
          // Do nothing and retry next time
          return;
        }

        // If we have failed to revert settings then we will try to do it next time only if a device was added/removed
        BOOST_LOG(warning) << "Failed to revert display device configuration (will retry once devices are added or removed). Enabling all of the available devices:\n"
                           << toJson(available_devices);
        tried_out_devices.swap(available_devices);
      },
                                    scheduler_option);
    }
  }  // namespace

  std::unique_ptr<platf::deinit_t> init(const std::filesystem::path &persistence_filepath, const config::video_t &video_config) {
    std::lock_guard lock {DD_DATA.mutex};
    // We can support re-init without any issues, however we should make sure to clean up first!
    revert_configuration_unlocked(revert_option_e::try_once);
    DD_DATA.config_revert_delay = video_config.dd.config_revert_delay;
    DD_DATA.sm_instance = nullptr;

    // If we fail to create settings manager, this means platform is not supported, and
    // we will need to provided error-free pass-trough in other methods
    if (auto settings_manager {make_settings_manager(persistence_filepath, video_config)}) {
      DD_DATA.sm_instance = std::make_unique<RetryScheduler<SettingsManagerInterface>>(std::move(settings_manager));

      const auto available_devices {DD_DATA.sm_instance->execute([](auto &settings_iface) {
        return settings_iface.enumAvailableDevices();
      })};
      BOOST_LOG(info) << "Currently available display devices:\n"
                      << toJson(available_devices);

      // In case we have failed to revert configuration before shutting down, we should
      // do it now.
      revert_configuration_unlocked(revert_option_e::try_indefinitely);
    }

    class deinit_t: public platf::deinit_t {
    public:
      ~deinit_t() override {
        std::lock_guard lock {DD_DATA.mutex};
        try {
          // This may throw if used incorrectly. At the moment this will not happen, however
          // in case some unforeseen changes are made that could raise an exception,
          // we definitely don't want this to happen in destructor. Especially in the
          // deinit_t where the outcome does not really matter.
          revert_configuration_unlocked(revert_option_e::try_once);
        } catch (std::exception &err) {
          BOOST_LOG(fatal) << err.what();
        }

        DD_DATA.sm_instance = nullptr;
      }
    };

    return std::make_unique<deinit_t>();
  }

  bool wake_display(const std::string &display_name, std::chrono::milliseconds timeout) {
    const auto display_power {make_display_power()};
    if (!display_power) {
      return false;
    }

    return display_power->wakeDisplay(display_name, timeout);
  }

  std::unique_ptr<DisplayPowerGuardInterface> keep_display_awake(const std::string &reason) {
    const auto display_power {make_display_power()};
    if (!display_power) {
      return nullptr;
    }

    return display_power->keepDisplayAwake(reason);
  }

  std::string map_output_name(const std::string &output_name) {
    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) {
      // Fallback to giving back the output name if the platform is not supported.
      return output_name;
    }

    const auto mapped_name {DD_DATA.sm_instance->execute([&output_name](auto &settings_iface) {
      return settings_iface.getDisplayName(output_name);
    })};

#ifdef __APPLE__
    if (mapped_name.empty() && is_unsigned_integer(output_name)) {
      return output_name;
    }
#endif

    return mapped_name;
  }

  void configure_display(const config::video_t &video_config, const rtsp_stream::launch_session_t &session) {
    const auto result {parse_configuration(video_config, session)};
    if (const auto *parsed_config {std::get_if<SingleDisplayConfiguration>(&result)}; parsed_config) {
      configure_display(*parsed_config);
      return;
    }

    if (const auto *disabled {std::get_if<configuration_disabled_tag_t>(&result)}; disabled) {
      BOOST_LOG(info) << "Display device configuration is disabled. Reverting any active display device configuration.";
      revert_configuration();
      return;
    }

    BOOST_LOG(error) << "Failed to parse display device configuration. Display settings will not be changed.";
    // Error details should already be logged for failed_to_parse_tag_t case, and we also don't
    // want to revert active configuration in case we have any
  }

  void configure_display(const SingleDisplayConfiguration &config) {
    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) {
      // Platform is not supported, nothing to do.
      return;
    }

    BOOST_LOG(info) << "Scheduling display device configuration:\n"
                    << toJson(config);

    DD_DATA.sm_instance->schedule([config](auto &settings_iface, auto &stop_token) {
      using enum SettingsManagerInterface::ApplyResult;

      // We only want to keep retrying in case of a transient errors.
      // In other cases, when we either fail or succeed we just want to stop...
      const auto result {settings_iface.applySettings(config)};
      if (result == Ok) {
        BOOST_LOG(info) << "Display device configuration applied successfully.";
      } else if (result == ApiTemporarilyUnavailable) {
        BOOST_LOG(warning) << "Display device configuration API is temporarily unavailable. Will retry.";
      } else {
        BOOST_LOG(error) << "Display device configuration failed with result: " << apply_result_name(result);
      }

      if (result != ApiTemporarilyUnavailable) {
        stop_token.requestStop();
      }
    },
                                  {.m_sleep_durations = {DEFAULT_RETRY_INTERVAL}});
  }

  void revert_configuration() {
    std::lock_guard lock {DD_DATA.mutex};
    revert_configuration_unlocked(revert_option_e::try_indefinitely_with_delay);
  }

  bool reset_persistence() {
    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) {
      // Platform is not supported, assume success.
      return true;
    }

    return DD_DATA.sm_instance->execute([](auto &settings_iface, auto &stop_token) {
      // Whatever the outcome is we want to stop interfering with the user,
      // so any schedulers need to be stopped.
      stop_token.requestStop();
      return settings_iface.resetPersistence();
    });
  }

  EnumeratedDeviceList enumerate_devices() {
    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) {
      // Platform is not supported.
      return {};
    }

    return DD_DATA.sm_instance->execute([](auto &settings_iface) {
      return settings_iface.enumAvailableDevices();
    });
  }

#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
  namespace {
    bool aurora_is_virtual(const DISPLAYCONFIG_PATH_INFO &path) {
      if (path.targetInfo.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_VIRTUAL) {
        return true;
      }

      // An indirect driver may advertise HDMI, so check the adapter, not the monitor's name or EDID.
      DISPLAYCONFIG_ADAPTER_NAME adapter {};
      adapter.header = {DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME, sizeof(adapter), path.targetInfo.adapterId, 0};
      if (DisplayConfigGetDeviceInfo(&adapter.header) != ERROR_SUCCESS) return false;

      auto list = SetupDiCreateDeviceInfoList(nullptr, nullptr);
      if (list == INVALID_HANDLE_VALUE) return false;
      auto close = util::fail_guard([&]() { SetupDiDestroyDeviceInfoList(list); });
      SP_DEVICE_INTERFACE_DATA interface_data {sizeof(SP_DEVICE_INTERFACE_DATA)};
      if (!SetupDiOpenDeviceInterfaceW(list, adapter.adapterDevicePath, 0, &interface_data)) return false;

      DWORD required = 0;
      SetupDiGetDeviceInterfaceDetailW(list, &interface_data, nullptr, 0, &required, nullptr);
      if (required < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) return false;
      auto storage = std::make_unique<std::byte[]>(required);
      auto *detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W *>(storage.get());
      detail->cbSize = sizeof(*detail);
      SP_DEVINFO_DATA device {sizeof(SP_DEVINFO_DATA)};
      if (!SetupDiGetDeviceInterfaceDetailW(list, &interface_data, detail, required, nullptr, &device)) return false;

      wchar_t hardware_ids[512] {};
      DWORD kind {};
      if (!SetupDiGetDeviceRegistryPropertyW(list, &device, SPDRP_HARDWAREID, &kind,
          reinterpret_cast<BYTE *>(hardware_ids), sizeof(hardware_ids) - sizeof(wchar_t), nullptr) ||
          kind != REG_MULTI_SZ) return false;
      for (const auto *id = hardware_ids; *id; id += std::wcslen(id) + 1) {
        if (_wcsicmp(id, L"Root\\MttVDD") == 0 || _wcsicmp(id, L"Root\\SudoMaker\\SudoVDA") == 0) return true;
      }
      return false;
    }
  }

  EnumeratedDeviceList aurora_virtual_displays() {
    const WinApiLayer win;
    const auto paths = win.queryDisplayConfig(QueryType::All);
    if (!paths) return {};
    std::unordered_set<std::string> ids;
    for (const auto &path : paths->m_paths) {
      if (path.targetInfo.targetAvailable && aurora_is_virtual(path)) ids.insert(win.getDeviceId(path));
    }
    auto devices = enumerate_devices();
    std::erase_if(devices, [&](const auto &device) { return !ids.contains(device.m_device_id); });
    return devices;
  }

  bool aurora_only_display_active(const std::string &device_id, std::optional<Resolution> resolution) {
    if (device_id.empty()) return false;
    const WinApiLayer win;
    const auto paths = win.queryDisplayConfig(QueryType::Active);
    if (!paths || paths->m_paths.size() != 1) return false;
    const auto &path = paths->m_paths.front();
    if (win.getDeviceId(path) != device_id) return false;
    if (!resolution) return true;
    const auto *mode = win_utils::getSourceMode(win_utils::getSourceIndex(path, paths->m_modes), paths->m_modes);
    return mode && mode->width == resolution->m_width && mode->height == resolution->m_height;
  }

  bool aurora_restore_local_displays() {
    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) return false;
    const auto result = DD_DATA.sm_instance->execute([](auto &settings) { return settings.revertSettings(); });
    if (result == SettingsManagerInterface::RevertResult::Ok) {
      aurora_display_off_active = false;
      return true;
    }
    revert_configuration_unlocked(revert_option_e::try_indefinitely);
    return false;
  }

  std::optional<SingleDisplayConfiguration> aurora_virtual_display_configuration(const std::string &device_id, int width, int height) {
    if (device_id.empty() || width <= 0 || height <= 0) return {};
    return SingleDisplayConfiguration {
      .m_device_id = device_id,
      .m_device_prep = SingleDisplayConfiguration::DevicePreparation::EnsureOnlyDisplay,
      .m_resolution = Resolution {static_cast<unsigned int>(width), static_cast<unsigned int>(height)},
    };
  }

  std::string aurora_close_local_displays(int width, int height) {
    const auto virtual_displays = aurora_virtual_displays();
    if (virtual_displays.empty()) return {};

    // Prefer an inactive virtual display so restoring the layout also returns capture to a physical output.
    const auto selected = std::ranges::min_element(virtual_displays, [](const auto &left, const auto &right) {
      if (left.m_info.has_value() != right.m_info.has_value()) return !left.m_info.has_value();
      return left.m_device_id < right.m_device_id;
    });
    const auto config = aurora_virtual_display_configuration(selected->m_device_id, width, height);
    if (!config) return {};
    bool applied = false;
    {
      std::lock_guard lock {DD_DATA.mutex};
      if (!DD_DATA.sm_instance) return {};
      const auto result = DD_DATA.sm_instance->execute([&config](auto &settings) {
        aurora_display_off_active = true;
        return settings.applySettings(*config);
      });
      applied = result == SettingsManagerInterface::ApplyResult::Ok;
    }
    if (applied && aurora_only_display_active(config->m_device_id, config->m_resolution)) return config->m_device_id;

    BOOST_LOG(warning) << "Virtual output could not match the current video size " << width << 'x' << height << "; restoring the display layout.";
    std::ignore = aurora_restore_local_displays();
    return {};
  }

  namespace {
    constexpr auto curtain_class = L"AuroraPrivacyCurtain";
    constexpr auto reference_class = L"AuroraPrivacyCaptureReference";

    /** @brief Paint a short-lived, generated pattern below the excluded service curtain. */
    LRESULT CALLBACK curtain_reference_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
      if (message != WM_PAINT) return DefWindowProcW(window, message, wparam, lparam);
      PAINTSTRUCT paint {};
      const auto dc = BeginPaint(window, &paint);
      if (!GetWindowLongPtrW(window, GWLP_USERDATA)) {
        FillRect(dc, &paint.rcPaint, reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        EndPaint(window, &paint);
        return 0;
      }
      using probe_t = platf::dxgi::wgc_privacy_probe;
      constexpr int half = probe_t::side / 2;
      for (int i = 0; i < 4; ++i) {
        const int x = i % 2 * half;
        const int y = i / 2 * half;
        const RECT square {x, y, x + half, y + half};
        const auto brush = CreateSolidBrush(probe_t::colors[i]);
        if (brush) {
          FillRect(dc, &square, brush);
          DeleteObject(brush);
        }
      }
      EndPaint(window, &paint);
      return 0;
    }

    bool curtain_dwm_ready() {
      BOOL active = FALSE;
      return SUCCEEDED(DwmIsCompositionEnabled(&active)) && active;
    }

    bool curtain_os_supported() {
      // Windows versions before 2004 can silently treat EXCLUDEFROMCAPTURE as MONITOR.
      using get_version_t = LONG(WINAPI *)(OSVERSIONINFOW *);
      const auto get_version = reinterpret_cast<get_version_t>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
      OSVERSIONINFOW version {};
      version.dwOSVersionInfoSize = sizeof(version);
      return get_version && get_version(&version) == 0 && version.dwBuildNumber >= 19041;
    }

    bool curtain_on_input_desktop() {
      const auto input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
      if (!input) return false;
      const auto close = util::fail_guard([&] { CloseDesktop(input); });
      // Only the interactive Default desktop. Leave secure and lock desktops alone.
      wchar_t input_name[64] {};
      wchar_t thread_name[64] {};
      return GetUserObjectInformationW(input, UOI_NAME, input_name, sizeof(input_name), nullptr) &&
             GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, thread_name, sizeof(thread_name), nullptr) &&
             _wcsicmp(input_name, L"Default") == 0 && _wcsicmp(thread_name, input_name) == 0;
    }

    struct curtain_monitor {
      std::wstring source;
      RECT rectangle;
    };

    std::optional<std::vector<curtain_monitor>> curtain_monitors() {
      const WinApiLayer win;
      const auto paths = win.queryDisplayConfig(QueryType::Active);
      if (!paths) return std::nullopt;

      // Match EnumDisplayMonitors to the active desktop sources. This filters
      // pseudo-monitors and works for USB, direct, and virtual display adapters.
      std::set<std::wstring> active_sources;
      for (const auto &path : paths->m_paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source {};
        source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source), path.sourceInfo.adapterId, path.sourceInfo.id};
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || source.viewGdiDeviceName[0] == L'\0') return std::nullopt;
        active_sources.emplace(source.viewGdiDeviceName);
      }

      if (active_sources.empty()) return std::nullopt;

      std::vector<curtain_monitor> monitors;
      const auto enumerate = [](HMONITOR monitor, HDC, LPRECT, LPARAM context) -> BOOL {
        MONITORINFOEXW info {};
        info.cbSize = sizeof(info);
        if (!GetMonitorInfoW(monitor, &info)) return FALSE;
        reinterpret_cast<std::vector<curtain_monitor> *>(context)->push_back({info.szDevice, info.rcMonitor});
        return TRUE;
      };
      if (!EnumDisplayMonitors(nullptr, nullptr, enumerate, reinterpret_cast<LPARAM>(&monitors))) return std::nullopt;
      std::erase_if(monitors, [&](const auto &monitor) { return !active_sources.contains(monitor.source); });
      if (monitors.size() != active_sources.size()) return std::nullopt;
      std::ranges::sort(monitors, {}, &curtain_monitor::source);
      if (!std::ranges::equal(monitors, active_sources, {}, &curtain_monitor::source, std::identity {})) return std::nullopt;
      return monitors;
    }

    /** @brief Paint one native curtain using the artwork owned by its UI worker. */
    LRESULT CALLBACK curtain_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
      if (message == WM_NCCREATE) {
        const auto create = reinterpret_cast<const CREATESTRUCTW *>(lparam);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
      }
      if (message == WM_PAINT) {
        PAINTSTRUCT paint {};
        const auto dc = BeginPaint(window, &paint);
        RECT bounds {};
        GetClientRect(window, &bounds);
        const auto image = reinterpret_cast<const std::optional<aurora::host::PrivacyScreensaverImage> *>(
          GetWindowLongPtrW(window, GWLP_USERDATA));
        if (!image || !*image || !(*image)->paint(dc, bounds)) {
          const int width = bounds.right - bounds.left;
          const int height = bounds.bottom - bounds.top;
          bool painted_gradient = false;
          if (width > 0 && height > 0) {
            std::vector<std::uint32_t> row(static_cast<std::size_t>(width));
            const int span = width > 1 ? width - 1 : 1;
            for (int x = 0; x < width; ++x) {
              const std::uint32_t r = 9u + static_cast<std::uint32_t>((23 * x + span / 2) / span);
              const std::uint32_t g = 23u + static_cast<std::uint32_t>((71 * x + span / 2) / span);
              const std::uint32_t b = 46u + static_cast<std::uint32_t>((71 * x + span / 2) / span);
              row[static_cast<std::size_t>(x)] = (r << 16) | (g << 8) | b;
            }
            BITMAPINFO dib {};
            dib.bmiHeader.biSize = sizeof(dib.bmiHeader);
            dib.bmiHeader.biWidth = width;
            dib.bmiHeader.biHeight = -1;
            dib.bmiHeader.biPlanes = 1;
            dib.bmiHeader.biBitCount = 32;
            dib.bmiHeader.biCompression = BI_RGB;
            const int lines = StretchDIBits(dc, bounds.left, bounds.top, width, height,
              0, 0, width, 1, row.data(), &dib, DIB_RGB_COLORS, SRCCOPY);
            painted_gradient = lines != 0 && lines != static_cast<int>(GDI_ERROR);
          }
          if (!painted_gradient) {
            SetDCBrushColor(dc, RGB(9, 23, 46));
            FillRect(dc, &bounds, reinterpret_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
          }
          const int dpi = static_cast<int>(GetDpiForWindow(window));
          const int font_size = MulDiv(54, dpi > 0 ? dpi : 96, 96);
          const HFONT font = CreateFontW(-font_size, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
          const HGDIOBJ previous = font ? SelectObject(dc, font) : nullptr;
          SetBkMode(dc, TRANSPARENT);
          SetTextColor(dc, RGB(255, 255, 255));
          DrawTextW(dc, L"Aurora", -1, &bounds, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
          if (previous) SelectObject(dc, previous);
          if (font) DeleteObject(font);
        }
        EndPaint(window, &paint);
        return 0;
      }
      return DefWindowProcW(window, message, wparam, lparam);
    }

    bool curtain_window_valid(HWND window, const RECT &expected) {
      DWORD affinity = WDA_NONE;
      RECT actual {};
      return IsWindowVisible(window) &&
             (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOPMOST) &&
             GetWindowDisplayAffinity(window, &affinity) && affinity == WDA_EXCLUDEFROMCAPTURE &&
             GetWindowRect(window, &actual) && EqualRect(&expected, &actual);
    }

    struct curtain_state {
      std::mutex mutex;
      unsigned sessions = 0;
      std::atomic<bool> visible = false;
      std::atomic<unsigned> artwork_revision = 0;  ///< Redraw requests for the native curtain windows.
      std::jthread worker;
      std::unique_ptr<aurora::host::PrivacyTestOverlay> test_overlay;

      bool covered() const {
        return test_overlay ? test_overlay->active() : visible.load();
      }
    } curtain;

    void curtain_ui(std::stop_token stop, std::promise<bool> started) {
      bool signaled = false;
      const auto finish = util::fail_guard([&] {
        curtain.visible = false;
        if (!signaled) started.set_value(false);
      });
      const bool service = aurora::host_service::active();
      platf::dxgi::physical_cursor_hider cursor;
      const auto restore_cursor = util::fail_guard([&] {
        if (service) {
          platf::dxgi::set_service_wgc_hide_physical_cursor(false);
        }
      });
      std::optional<platf::dxgi::wgc_privacy_probe> probe;
      bool proof_completed = false;
      const auto release_proof = util::fail_guard([&] {
        if (!probe) return;
        if (proof_completed) {
          platf::dxgi::release_wgc_privacy_probe(*probe);
        } else {
          platf::dxgi::finish_wgc_privacy_probe(*probe, false);
        }
      });
      try {
        if (!SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) || !curtain_on_input_desktop()) {
          BOOST_LOG(warning) << "Aurora privacy screen requires the interactive desktop and per-monitor DPI support";
          return;
        }
        const auto monitors = curtain_monitors();
        if (!monitors) {
          BOOST_LOG(warning) << "Aurora could not match the active desktop monitors for the privacy screen";
          return;
        }
        const auto instance = GetModuleHandleW(nullptr);
        WNDCLASSW window_class {};
        window_class.lpfnWndProc = curtain_window_proc;
        window_class.hInstance = instance;
        window_class.lpszClassName = curtain_class;
        if (!RegisterClassW(&window_class)) {
          BOOST_LOG(warning) << "Aurora could not register the privacy screen window: " << GetLastError();
          return;
        }
        const auto unregister = util::fail_guard([&] { UnregisterClassW(curtain_class, instance); });
        const auto &profile = platf::aurora_profile();
        auto artwork_revision = curtain.artwork_revision.load();
        std::optional<aurora::host::PrivacyScreensaverImage> image;
        aurora::privacy_appearance::load_curtain_image(profile, image);
        std::vector<HWND> windows;
        windows.reserve(monitors->size());
        const auto close_windows = util::fail_guard([&] {
          for (const auto window : windows) DestroyWindow(window);
        });

        // Prepare capture exclusion on every window before showing any window.
        for (const auto &monitor : *monitors) {
          const auto &rect = monitor.rectangle;
          const auto window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, curtain_class,
            L"Aurora Privacy Screen", WS_POPUP | WS_DISABLED, rect.left, rect.top, rect.right - rect.left,
            rect.bottom - rect.top, nullptr, nullptr, instance, service ? nullptr : &image);
          if (!window) {
            BOOST_LOG(warning) << "Aurora could not create a privacy screen window: " << GetLastError();
            return;
          }
          windows.push_back(window);
          DWORD affinity = WDA_NONE;
          if (!SetWindowDisplayAffinity(window, WDA_EXCLUDEFROMCAPTURE) ||
              !GetWindowDisplayAffinity(window, &affinity) || affinity != WDA_EXCLUDEFROMCAPTURE) {
            BOOST_LOG(warning) << "Aurora could not exclude a privacy screen window from capture";
            return;
          }
        }

        const auto windows_valid = [&] {
          for (std::size_t i = 0; i < windows.size(); ++i) {
            if (!curtain_window_valid(windows[i], (*monitors)[i].rectangle)) return false;
          }
          return true;
        };
        HWND reference = nullptr;
        bool registered_reference = false;
        const auto close_reference = util::fail_guard([&] {
          if (reference) DestroyWindow(reference);
          if (registered_reference) UnregisterClassW(reference_class, instance);
        });
        if (service) {
          probe = platf::dxgi::begin_wgc_privacy_probe();
          if (!probe) {
            BOOST_LOG(warning) << "Aurora service curtain requires an active WGC reader with a current frame";
            return;
          }
          window_class.lpfnWndProc = curtain_reference_proc;
          window_class.lpszClassName = reference_class;
          registered_reference = RegisterClassW(&window_class) != 0;
          if (!registered_reference) return;
          const auto &rect = probe->screen;
          reference = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, reference_class,
            L"", WS_POPUP | WS_DISABLED, rect.left, rect.top, rect.right - rect.left,
            rect.bottom - rect.top, nullptr, nullptr, instance, nullptr);
          if (!reference ||
              !SetWindowPos(reference, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW)) return;
          UpdateWindow(reference);
        }

        for (const auto window : windows) {
          if (stop.stop_requested() ||
              !SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW)) {
            BOOST_LOG(warning) << "Aurora could not show every privacy screen window";
            return;
          }
          UpdateWindow(window);
        }
        if (FAILED(DwmFlush()) || !windows_valid() || !curtain_on_input_desktop()) {
          BOOST_LOG(warning) << "Aurora could not verify privacy screen coverage";
          return;
        }

        if (probe) {
          const auto reference_covered = [&] {
            for (auto above = GetWindow(reference, GW_HWNDPREV); above; above = GetWindow(above, GW_HWNDPREV)) {
              const auto found = std::ranges::find(windows, above);
              if (found == windows.end()) continue;
              const auto &bounds = (*monitors)[found - windows.begin()].rectangle;
              RECT intersection {};
              if (IntersectRect(&intersection, &bounds, &probe->screen) && EqualRect(&intersection, &probe->screen)) return true;
            }
            return false;
          };
          const auto paint_reference = [&] {
            if (!reference_covered() || !curtain_on_input_desktop()) return false;
            SetWindowLongPtrW(reference, GWLP_USERDATA, 1);
            return RedrawWindow(reference, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW) && SUCCEEDED(DwmFlush());
          };
          const bool captured = platf::dxgi::verify_wgc_privacy_probe(*probe, std::chrono::milliseconds(900), paint_reference) &&
                                reference_covered() && windows_valid() && curtain_on_input_desktop();
          if (DestroyWindow(reference)) reference = nullptr;
          if (!captured || reference || FAILED(DwmFlush())) return;
          proof_completed = platf::dxgi::finish_wgc_privacy_probe(*probe, true);
          if (!proof_completed) return;
          // Keep all user pixels out of the reference check. Repaint the same excluded HWNDs after proof.
          for (const auto window : windows) {
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&image));
            InvalidateRect(window, nullptr, FALSE);
          }
        }

        curtain.visible = true;
        if (service) {
          platf::dxgi::set_service_wgc_hide_physical_cursor(true);
        } else {
          cursor.set_hidden(platf::dxgi::wgc_excludes_cursor());
        }
        started.set_value(true);
        signaled = true;
        while (!stop.stop_requested()) {
          MSG message;
          while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) return;
            DispatchMessageW(&message);
          }
          if (service && (!platf::dxgi::service_wgc_privacy_verified() || !curtain_on_input_desktop() || !windows_valid())) {
            BOOST_LOG(info) << "Aurora service privacy curtain lost its ordinary capture; releasing it";
            return;
          }
          if (!service) {
            cursor.set_hidden(platf::dxgi::wgc_excludes_cursor());
          }
          const auto requested_revision = curtain.artwork_revision.load();
          if (requested_revision != artwork_revision) {
            artwork_revision = requested_revision;
            if (aurora::privacy_appearance::load_curtain_image(profile, image)) {
              for (const auto window : windows) InvalidateRect(window, nullptr, FALSE);
            }
          }
          MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
        }
      } catch (const std::exception &error) {
        BOOST_LOG(warning) << "Aurora privacy screen worker failed: " << error.what();
      }
    }
  }  // namespace

  static std::atomic<bool> aurora_auto_wgc = false;

  void aurora_try_wgc_for_auto_capture(bool enabled) {
    aurora_auto_wgc.store(enabled);
  }

  bool aurora_wgc_capture_selected() {
    if (aurora::host_service::active()) return platf::dxgi::service_wgc_ready();
    return config::video.capture == "wgc" || (config::video.capture.empty() && aurora_auto_wgc.load());
  }

  bool aurora_service_wgc_available() {
    static const bool supported_os = curtain_os_supported();
    return supported_os && platf::dxgi::service_wgc_enabled() && curtain_dwm_ready();
  }

  bool aurora_screensaver_supported() {
    if (aurora::host_service::active()) return aurora_service_wgc_available() && platf::dxgi::service_wgc_ready();
    static const bool supported_os = curtain_os_supported();
    return supported_os && curtain_dwm_ready() && (config::video.capture.empty() || config::video.capture == "wgc");
  }

  void aurora_release_service_curtain() {
    const std::lock_guard lock {curtain.mutex};
    curtain.worker = {};
  }

  /** @brief Apply a Windows capture power request only outside privacy modes. */
  static bool request_capture_display_power(EXECUTION_STATE flags) {
    std::unique_lock settings_lock {DD_DATA.mutex, std::defer_lock};
    std::unique_lock curtain_lock {curtain.mutex, std::defer_lock};
    // Privacy activation waits for this capture thread to check a frame.
    if (flags & ES_CONTINUOUS) {
      if (std::try_lock(settings_lock, curtain_lock) != -1) return false;
    } else {
      std::lock(settings_lock, curtain_lock);
    }
    if (config::aurora_display_exclusive || config::aurora_privacy_screensaver ||
        aurora_display_off_active || curtain.sessions) {
      return false;
    }

    if (SetThreadExecutionState(flags)) {
      if (!(flags & ES_CONTINUOUS)) {
        BOOST_LOG(info) << "Aurora requested display wake before opening Windows capture";
      }
      return true;
    }
    BOOST_LOG(warning) << "Aurora could not request display power for Windows capture";
    return false;
  }

  bool aurora_request_capture_display_wake() {
    return request_capture_display_power(ES_DISPLAY_REQUIRED);
  }

  bool aurora_hold_capture_display_awake() {
    return request_capture_display_power(ES_CONTINUOUS | ES_DISPLAY_REQUIRED);
  }

  bool aurora_screensaver_active() {
    std::lock_guard lock {curtain.mutex};
    return curtain.covered() && (!aurora::host_service::active() || platf::dxgi::service_wgc_privacy_verified());
  }

  bool aurora_screensaver_refresh_artwork() {
    std::lock_guard lock {curtain.mutex};
    if (!curtain.sessions || curtain.test_overlay || !curtain.visible.load()) return false;
    if (aurora::host_service::active() && !platf::dxgi::service_wgc_privacy_verified()) return false;
    ++curtain.artwork_revision;
    return true;
  }

  bool aurora_screensaver_acquire() {
    std::lock_guard lock {curtain.mutex};
    if (curtain.sessions == 0) {
      if (!aurora_screensaver_supported() || !aurora_wgc_capture_selected()) return false;
      try {
        const bool service = aurora::host_service::active();
        if (!service && aurora::host::privacy_uiaccess_requested(platf::aurora_profile())) {
          curtain.test_overlay = aurora::host::PrivacyTestOverlay::start(platf::aurora_profile());
          if (!curtain.test_overlay) {
            BOOST_LOG(warning) << "Aurora could not start the installed UIAccess privacy test overlay";
            return false;
          }
        } else {
          std::promise<bool> ready;
          auto startup = ready.get_future();
          curtain.worker = std::jthread(curtain_ui, std::move(ready));
          if (startup.wait_for(std::chrono::seconds(3)) != std::future_status::ready || !startup.get()) {
            curtain.worker = {};
            return false;
          }
        }
      } catch (const std::exception &error) {
        BOOST_LOG(warning) << "Aurora could not start the privacy screen worker: " << error.what();
        curtain.worker = {};
        return false;
      }
    }
    if (!curtain.covered() || (aurora::host_service::active() && !platf::dxgi::service_wgc_privacy_verified())) {
      if (curtain.sessions == 0) {
        curtain.worker = {};
        curtain.test_overlay.reset();
      }
      return false;
    }
    ++curtain.sessions;
    return true;
  }

  void aurora_screensaver_release() {
    std::lock_guard lock {curtain.mutex};
    if (curtain.sessions && --curtain.sessions == 0) {
      curtain.worker = {};
      curtain.test_overlay.reset();
    }
  }

  bool aurora_display_ready() {
    const auto &expected = config::aurora_display_id;
    if (expected.empty()) return false;
    const WinApiLayer win;
    const auto paths = win.queryDisplayConfig(QueryType::Active);
    if (!paths || (config::aurora_display_exclusive && paths->m_paths.size() != 1)) return false;
    return std::any_of(paths->m_paths.begin(), paths->m_paths.end(),
      [&](const auto &path) { return win.getDeviceId(path) == expected; });
  }
#endif

  std::variant<failed_to_parse_tag_t, configuration_disabled_tag_t, SingleDisplayConfiguration> parse_configuration(const config::video_t &video_config, const rtsp_stream::launch_session_t &session) {
    const auto device_prep {parse_device_prep_option(video_config)};
    if (!device_prep) {
      return configuration_disabled_tag_t {};
    }

    SingleDisplayConfiguration config;
    config.m_device_id = video_config.output_name;
    config.m_device_prep = *device_prep;

    const auto hdr_state {parse_hdr_option(video_config, session)};
#ifdef __APPLE__
    if (hdr_state) {
      BOOST_LOG(info) << "Ignoring HDR display device request on macOS because macOS HDR changes are not supported by libdisplaydevice.";
    }
#else
    config.m_hdr_state = hdr_state;
#endif

#ifdef __APPLE__
    if (config.m_device_prep != SingleDisplayConfiguration::DevicePreparation::VerifyOnly) {
      BOOST_LOG(warning) << "macOS libdisplaydevice currently supports only VerifyOnly display preparation. The requested preparation mode will fail.";
    }
#endif

    if (!parse_resolution_option(video_config, session, config)) {
      // Error already logged
      return failed_to_parse_tag_t {};
    }

    if (!parse_refresh_rate_option(video_config, session, config)) {
      // Error already logged
      return failed_to_parse_tag_t {};
    }

    if (!remap_display_mode_if_needed(video_config, session, config)) {
      // Error already logged
      return failed_to_parse_tag_t {};
    }

    return config;
  }
}  // namespace display_device
