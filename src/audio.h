/**
 * @file src/audio.h
 * @brief Declarations for audio capture and encoding.
 */
#pragma once

// local includes
#include "platform/common.h"
#include "thread_safe.h"
#include "utility.h"

#include <atomic>
#include <bitset>
#include <memory>
#include <mutex>

namespace audio {
  /**
   * @brief Supported Opus channel layouts advertised to Moonlight clients.
   */
  enum stream_config_e : int {
    STEREO,  ///< Stereo
    HIGH_STEREO,  ///< High stereo
    SURROUND51,  ///< Surround 5.1
    HIGH_SURROUND51,  ///< High surround 5.1
    SURROUND71,  ///< Surround 7.1
    HIGH_SURROUND71,  ///< High surround 7.1
    MAX_STREAM_CONFIG  ///< Maximum audio stream configuration
  };

  /**
   * @brief Static Opus encoder layout for one advertised audio mode.
   */
  struct opus_stream_config_t {
    std::int32_t sampleRate;  ///< Opus sample rate in hertz.
    int channelCount;  ///< Number of audio channels in the Opus layout.
    int streams;  ///< Number of Opus streams in the layout.
    int coupledStreams;  ///< Number of stereo-coupled Opus streams.
    const std::uint8_t *mapping;  ///< Channel mapping table passed to the Opus encoder.
    int bitrate;  ///< Target bitrate in bits per second.
  };

  /**
   * @brief Custom Opus channel layout supplied by configuration.
   */
  struct stream_params_t {
    int channelCount;  ///< Number of audio channels in the Opus layout.
    int streams;  ///< Number of Opus streams in the custom layout.
    int coupledStreams;  ///< Number of stereo-coupled Opus streams.
    std::uint8_t mapping[8];  ///< Channel mapping table for up to eight speakers.
  };

  class aurora_live_audio_t;

  extern opus_stream_config_t stream_configs[MAX_STREAM_CONFIG];

  /**
   * @brief Audio capture and encoder settings for a stream.
   */
  struct config_t {
    /**
     * @brief Boolean audio feature flags.
     */
    enum flags_e : int {
      HIGH_QUALITY,  ///< High quality audio
      HOST_AUDIO,  ///< Host audio
      CUSTOM_SURROUND_PARAMS,  ///< Custom surround parameters
      CONTINUOUS_AUDIO,  ///< Continuous audio
      MAX_FLAGS  ///< Maximum number of flags
    };

    int packetDuration;  ///< Packet duration in milliseconds requested by the client.
    int channels;  ///< Number of audio channels requested by the client.
    int mask;  ///< Speaker mask describing the requested channel layout.

    stream_params_t customStreamParams;  ///< Custom Opus layout used when CUSTOM_SURROUND_PARAMS is enabled.

    std::bitset<MAX_FLAGS> flags;  ///< Enabled audio feature flags.
  };

  /**
   * @brief Shared audio device state used while streams are active.
   */
  struct audio_ctx_t {
    // We want to change the sink for the first stream only
    std::unique_ptr<std::atomic_bool> sink_flag;  ///< Tracks whether the capture sink was already switched.

    std::unique_ptr<platf::audio_control_t> control;  ///< Platform audio-control implementation.

    bool restore_sink;  ///< Whether Sunshine should restore the original sink when capture ends.
    platf::sink_t sink;  ///< Original sink captured before Sunshine switched devices.
    std::mutex capture_mutex;  ///< Serializes capture attachment and changes to the shared output route.
    unsigned captures = 0;  ///< Number of attached audio workers.
    aurora_live_audio_t *live_owner = nullptr;  ///< Logical stream holding a live output route.
    bool legacy_muted = false;  ///< Whether legacy capture successfully selected the virtual output.
  };

  /**
   * @brief Byte buffer used for encoded audio packet payloads.
   */
  using buffer_t = util::buffer_t<std::uint8_t>;
  /**
   * @brief Encoded audio packet paired with platform channel metadata.
   */
  /** @brief Encoded audio and the desktop admission under which its PCM was sampled. */
  struct packet_t {
    void *channel_data;  ///< Owning stream.
    buffer_t data;  ///< Encoded Opus packet.
    std::uint64_t service_generation;  ///< Service desktop generation, or zero outside service mode.
  };
  /**
   * @brief Shared mailbox reference to the global audio context.
   */
  using audio_ctx_ref_t = safe::shared_t<audio_ctx_t>::ptr_t;

  namespace detail {
#ifdef _WIN32
    /**
     * @brief Format needed to open WASAPI loopback on either live output.
     */
    struct live_capture_format_t {
      int channels;  ///< Number of negotiated channels.
      std::uint32_t rate;  ///< Samples per second.
      std::uint32_t frames;  ///< Samples per Opus packet, per channel.
      bool continuous;  ///< Whether to send silence while idle.
    };

    /**
     * @brief Native loopback and mute ownership for the active Windows render outputs.
     */
    class windows_live_route_t {
    public:
      virtual ~windows_live_route_t() = default;

      /**
       * @brief Open loopback on the current or explicitly configured endpoint.
       * @param format Capture format for the new loopback worker.
       * @return Open microphone, or empty on failure.
       */
      virtual std::unique_ptr<platf::mic_t> open(const live_capture_format_t &format) = 0;

      /**
       * @brief Apply mute on the current output devices.
       * @param mute Desired endpoint mute.
       * @return Whether Windows confirmed the state for all outputs.
       */
      virtual bool set_muted(bool mute) = 0;

      /**
       * @brief Check whether all current render outputs are muted.
       * @return True when all outputs report endpoint mute.
       */
      virtual bool muted() const = 0;

      /**
       * @brief Check whether the original outputs support persistent endpoint mute.
       * @return True when all saved physical output endpoints support it.
       */
      virtual bool can_keep_muted() const = 0;

      /**
       * @brief Restore endpoint mute bits changed by this session.
       * @param keep_muted Retain the mute of outputs still in use when ending the session.
       * @return True if endpoint mute was successfully kept on release.
       */
      virtual bool finish(bool keep_muted) = 0;
    };

    /**
     * @brief Initialize COM for a live WASAPI worker or finalizer.
     * @param capture_priority Register the current worker for multimedia scheduling.
     * @return RAII token balancing COM initialization.
     */
    std::unique_ptr<platf::deinit_t> init_live_windows_worker(bool capture_priority);

    /**
     * @brief Create a live Windows output-mute and loopback controller.
     * @param control Shared Windows audio controller.
     * @param configured_sink Optional explicit capture endpoint.
     * @return Controller for the Windows audio worker.
     */
    std::unique_ptr<windows_live_route_t> make_live_windows_route(platf::audio_control_t &control, const std::string &configured_sink);

    /**
     * @brief Open loopback on the active default output while another stream owns routing.
     * @param format Legacy stream capture format.
     * @return Microphone that follows default endpoint changes, or empty on failure.
     */
    std::unique_ptr<platf::mic_t> open_windows_default_mic(const live_capture_format_t &format);
#elif defined(__APPLE__)
    /**
     * @brief Set a short control polling interval and discard samples retained between workers.
     * @param mic Existing system audio tap microphone.
     */
    void prepare_live_mac_tap(platf::mic_t &mic);
#endif
  }  // namespace detail

  /**
   * @brief Host playback state shared by all physical workers of one logical Aurora stream.
   *
   * Seed requested_muted from the launch preference before the first capture. Keep the
   * same object through route replacement. Call finish after the last worker has exited.
   */
  class aurora_live_audio_t {
  public:
    /** @brief Start with no active host playback override. */
    explicit aurora_live_audio_t(bool allow_host_controls = true):
        host_controls {allow_host_controls} {}

    /** @brief Restore host playback if the owner dropped the state without finalizing it. */
    ~aurora_live_audio_t();

    const bool host_controls;  ///< Whether session controls can change local playback and desktop state.
    std::atomic_bool available {false};  ///< An attached worker can currently change local playback.
    std::atomic_bool initialized {false};  ///< Audio setup has confirmed the initial playback state and capabilities.
    std::atomic_bool muted {false};  ///< Last applied local playback state, including across a detach.
    std::atomic_bool requested_muted {false};  ///< Desired state written by the session controller.
    std::atomic_uint capture_gain {100};  ///< Capture level as a percentage of the source samples.

    /**
     * @brief Check whether a muted session can leave its saved host output muted when it ends.
     * @return True when the physical host output supports endpoint mute.
     */
    bool keep_muted_available() const;

    /**
     * @brief Finalize host audio after the physical audio worker has joined.
     * @param restore Restore ordinary local playback routing. If false and the host is
     *                muted, preserve mute on supported saved endpoints before restoring routing.
     * @note Idempotent. A retained macOS tap is destroyed here. When keep-muted is
     *       unsupported or fails, release the route normally and clear muted.
     */
    void finish(bool restore = true);

  private:
    friend void capture(safe::mail_t, config_t, void *, std::shared_ptr<aurora_live_audio_t>);

    /**
     * @brief Reject an observed request without overwriting a newer, different request.
     * @param request Desired state observed before the failed operation.
     */
    void reject(bool request);

    std::mutex _mutex;  ///< Serializes attachment bookkeeping and finalization.
    audio_ctx_ref_t _context;  ///< Keeps the original routing context alive through a worker gap.
    std::atomic_bool _can_keep_muted {false};  ///< Capability of the saved physical outputs.
    bool _attached = false;  ///< Whether this logical stream has a physical worker.
    bool _finished = false;  ///< Whether final teardown has already run.
#ifdef _WIN32
    std::unique_ptr<detail::windows_live_route_t> _windows_route;  ///< Native route lease.
    bool _windows_mute_intent = false;  ///< Session-applied mute, independent of an already-muted device.
#elif defined(__APPLE__)
    std::shared_ptr<platf::mic_t> _tap;  ///< Running Core Audio tap retained through a worker gap.
    int _tap_channels = 0;  ///< Channel count of the retained tap.
    int _tap_frames = 0;  ///< Frame size of the retained tap.
#endif
  };

  /**
   * @brief Capture, encode, and publish audio packets for a stream.
   *
   * @param mail Mailbox used to publish encoded audio packets.
   * @param config Audio capture and encoder settings.
   * @param channel_data Platform-specific capture channel pointer.
   * @param live_audio Optional logical-session state for live host playback control.
   */
  void capture(safe::mail_t mail, config_t config, void *channel_data, std::shared_ptr<aurora_live_audio_t> live_audio = {});

  /**
   * @brief Get the reference to the audio context.
   * @returns A shared pointer reference to audio context.
   * @note Aside from the configuration purposes, it can be used to extend the
   *       audio sink lifetime to capture sink earlier and restore it later.
   *
   * @examples
   * audio_ctx_ref_t audio = get_audio_ctx_ref()
   * @examples_end
   */
  audio_ctx_ref_t get_audio_ctx_ref();

  /**
   * @brief Check if the audio sink held by audio context is available.
   * @returns True if available (and can probably be restored), false otherwise.
   * @note Useful for delaying the release of audio context shared pointer (which
   *       tries to restore original sink).
   *
   * @examples
   * audio_ctx_ref_t audio = get_audio_ctx_ref()
   * if (audio.get()) {
   *     return is_audio_ctx_sink_available(*audio.get());
   * }
   * return false;
   * @examples_end
   * @param ctx Native context object used by the operation or callback.
   */
  bool is_audio_ctx_sink_available(const audio_ctx_t &ctx);
}  // namespace audio
