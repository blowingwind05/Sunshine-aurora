/**
 * @file src/audio.cpp
 * @brief Definitions for audio capture and encoding.
 */
// standard includes
#include <thread>

// lib includes
#include <opus/opus_multistream.h>

// local includes
#include "audio.h"
#include "config.h"
#include "aurora_host_service.h"
#include "globals.h"
#include "logging.h"
#include "platform/common.h"
#if defined(__APPLE__) && defined(AURORA_SUNSHINE_HOST)
  #include "platform/aurora_session_safety.h"
#endif
#include "thread_safe.h"
#include "utility.h"

namespace audio {
  using namespace std::literals;
  /**
   * @brief Owning pointer for an Opus multistream encoder.
   */
  using opus_t = util::safe_ptr<OpusMSEncoder, opus_multistream_encoder_destroy>;
  /**
   * @brief Shared queue carrying captured PCM sample buffers to the encoder thread.
   */
  /** @brief One captured PCM block and its service desktop generation. */
  struct audio_sample_t {
    std::vector<float> samples;  ///< Interleaved PCM.
    std::uint64_t service_generation;  ///< Desktop admission when the block was sampled.
  };
  using sample_queue_t = std::shared_ptr<safe::queue_t<audio_sample_t>>;

  static int start_audio_control(audio_ctx_t &ctx);
  static void stop_audio_control(audio_ctx_t &);
  static void apply_surround_params(opus_stream_config_t &stream, const stream_params_t &params);

  /**
   * @brief Select the Opus stream configuration for a channel count and quality tier.
   *
   * @param channels Number of audio channels in the stream.
   * @param quality Whether the high-quality Opus layout should be selected.
   * @return Index into `stream_configs` for the requested layout.
   */
  int map_stream(int channels, bool quality);

  constexpr auto SAMPLE_RATE = 48000;  ///< Audio sample rate in hertz required by Opus.

  // NOTE: If you adjust the bitrates listed here, make sure to update the
  // corresponding bitrate adjustment logic in rtsp_stream::cmd_announce()
  /**
   * @brief Opus stream layouts and bitrates advertised to clients.
   */
  opus_stream_config_t stream_configs[MAX_STREAM_CONFIG] {
    {
      SAMPLE_RATE,
      2,
      1,
      1,
      platf::speaker::map_stereo.data(),
      96000,
    },
    {
      SAMPLE_RATE,
      2,
      1,
      1,
      platf::speaker::map_stereo.data(),
      512000,
    },
    {
      SAMPLE_RATE,
      6,
      4,
      2,
      platf::speaker::map_surround51.data(),
      256000,
    },
    {
      SAMPLE_RATE,
      6,
      6,
      0,
      platf::speaker::map_surround51.data(),
      1536000,
    },
    {
      SAMPLE_RATE,
      8,
      5,
      3,
      platf::speaker::map_surround71.data(),
      450000,
    },
    {
      SAMPLE_RATE,
      8,
      8,
      0,
      platf::speaker::map_surround71.data(),
      2048000,
    },
  };

  /**
   * @brief Encode captured PCM samples into Opus packets on the audio worker thread.
   *
   * @param samples Queue of captured PCM sample buffers to encode.
   * @param config Audio stream settings negotiated with the client.
   * @param channel_data Platform-specific audio capture context passed to packet metadata.
   */
  void encodeThread(sample_queue_t samples, config_t config, void *channel_data) {
    auto packets = mail::man->queue<packet_t>(mail::audio_packets);
    auto stream = stream_configs[map_stream(config.channels, config.flags[config_t::HIGH_QUALITY])];
    if (config.flags[config_t::CUSTOM_SURROUND_PARAMS]) {
      apply_surround_params(stream, config.customStreamParams);
    }

    // Encoding takes place on this thread
    platf::set_thread_name("audio::encode");
    platf::adjust_thread_priority(platf::thread_priority_e::high);

    opus_t opus {opus_multistream_encoder_create(
      stream.sampleRate,
      stream.channelCount,
      stream.streams,
      stream.coupledStreams,
      stream.mapping,
      OPUS_APPLICATION_RESTRICTED_LOWDELAY,
      nullptr
    )};

    opus_multistream_encoder_ctl(opus.get(), OPUS_SET_BITRATE(stream.bitrate));
    opus_multistream_encoder_ctl(opus.get(), OPUS_SET_VBR(0));

    BOOST_LOG(info) << "Opus initialized: "sv << stream.sampleRate / 1000 << " kHz, "sv
                    << stream.channelCount << " channels, "sv
                    << stream.bitrate / 1000 << " kbps (total), LOWDELAY"sv;

    auto frame_size = config.packetDuration * stream.sampleRate / 1000;
    const bool service = aurora::host_service::active();
    std::uint64_t last_generation = 0;
    while (auto sample = samples->pop()) {
      const auto generation = sample->service_generation;
      if (service) {
        if (!aurora::host_service::same_desktop(generation, aurora::host_service::desktop_generation())) continue;
        if (last_generation != generation) {
          opus_multistream_encoder_ctl(opus.get(), OPUS_RESET_STATE);
          last_generation = generation;
        }
      }
      buffer_t packet {1400};

      int bytes = opus_multistream_encode_float(opus.get(), sample->samples.data(), frame_size, std::begin(packet), (opus_int32) packet.size());
      if (bytes < 0) {
        BOOST_LOG(error) << "Couldn't encode audio: "sv << opus_strerror(bytes);
        packets->stop();

        return;
      }

      packet.fake_resize(bytes);
      packets->raise(packet_t {channel_data, std::move(packet), generation});
    }
  }

  aurora_live_audio_t::~aurora_live_audio_t() {
    finish();
  }

  bool aurora_live_audio_t::keep_muted_available() const {
    return _can_keep_muted.load();
  }

  void aurora_live_audio_t::reject(bool request) {
    requested_muted.compare_exchange_strong(request, muted.load());
  }

  void aurora_live_audio_t::finish([[maybe_unused]] bool restore) {
    std::lock_guard lock {_mutex};
    if (_finished) {
      return;
    }

    _finished = true;
    available.store(false);
    _can_keep_muted.store(false);
    bool kept_muted = false;
    if (_context) {
#ifdef _WIN32
      auto com = detail::init_live_windows_worker(false);
#endif
      {
        std::lock_guard capture_lock {_context->capture_mutex};
#ifdef _WIN32
        if (_windows_route) {
          kept_muted = _windows_route->finish(!restore && muted.load());
          _windows_route.reset();
        }
#elif defined(__APPLE__)
  #ifdef AURORA_SUNSHINE_HOST
        if (!restore && muted.load()) {
          // The system tap leaves the normal render endpoint in place. Mute
          // that endpoint before releasing the tap to avoid audible bleed.
          kept_muted = platf::aurora_safety::set_output_muted(true);
          if (!kept_muted) {
            BOOST_LOG(warning) << "Couldn't keep the host output muted"sv;
          }
        }
  #endif
        _tap.reset();
#endif
        _context->live_owner = nullptr;
      }
      _context.release();
    }

    muted.store(kept_muted);
    requested_muted.store(kept_muted);
  }

  /**
   * @brief Return the virtual sink descriptor for the negotiated channel count.
   * @param sink The available render endpoints reported by the platform.
   * @param channels Number of channels captured by the audio worker.
   * @return Matching virtual sink, or an empty string when unavailable.
   */
  static std::string virtual_sink_for(const platf::sink_t &sink, int channels) {
    if (sink.null) {
      switch (channels) {
        case 2:
          return sink.null->stereo;
        case 6:
          return sink.null->surround51;
        case 8:
          return sink.null->surround71;
      }
    }
    return {};
  }

  void capture(safe::mail_t mail, config_t config, void *channel_data, std::shared_ptr<aurora_live_audio_t> live_audio) {
    const auto publish_audio_state = [&] {
      if (live_audio) live_audio->initialized.store(true, std::memory_order_release);
    };
    auto publish_on_early_return = util::fail_guard(publish_audio_state);
    auto shutdown_event = mail->event<bool>(mail::shutdown);
    if (shutdown_event->peek()) {
      return;
    }
    if (!config::audio.stream) {
      if (live_audio) {
        live_audio->reject(live_audio->requested_muted.load());
      }
      publish_audio_state();
      shutdown_event->view();
      return;
    }

#ifdef _WIN32
    auto com = detail::init_live_windows_worker(false);
#endif
    auto ref = get_audio_ctx_ref();
    if (!ref) {
      return;
    }

    auto init_failure_fg = util::fail_guard([&]() {
      BOOST_LOG(error) << "Unable to initialize audio capture. The stream will not have audio."sv;

      // Wait for shutdown to be signalled if we fail init.
      // This allows streaming to continue without audio.
      publish_audio_state();
      shutdown_event->view();
    });

    auto &control = ref->control;
    if (!control) {
      if (live_audio) {
        live_audio->reject(live_audio->requested_muted.load());
      }
      return;
    }

    auto stream = stream_configs[map_stream(config.channels, config.flags[config_t::HIGH_QUALITY])];
    if (config.flags[config_t::CUSTOM_SURROUND_PARAMS]) {
      apply_surround_params(stream, config.customStreamParams);
    }

    const auto frame_size = config.packetDuration * stream.sampleRate / 1000;
    const bool host_audio = config.flags[config_t::HOST_AUDIO];
    const bool continuous_audio = config.flags[config_t::CONTINUOUS_AUDIO];
    const auto &physical = config::audio.sink.empty() ? ref->sink.host : config::audio.sink;
    const auto virtual_sink = virtual_sink_for(ref->sink, stream.channelCount);
    auto open_microphone = [&](bool host_enabled) {
      return control->microphone(stream.mapping, stream.channelCount, stream.sampleRate, frame_size, continuous_audio, host_enabled);
    };
#ifdef _WIN32
    const detail::live_capture_format_t live_format {
      stream.channelCount,
      static_cast<std::uint32_t>(stream.sampleRate),
      static_cast<std::uint32_t>(frame_size),
      continuous_audio,
    };
#endif
    auto open_legacy_microphone = [&]() {
#ifdef _WIN32
      if (ref->live_owner) {
        // A legacy client follows the actual route while Aurora owns it. It
        // must also follow the default when the Aurora lease is released.
        return detail::open_windows_default_mic(live_format);
      }
#endif
      return open_microphone(host_audio);
    };

    {
      std::lock_guard lock {ref->capture_mutex};
      ++ref->captures;
    }

    bool attached = false;
    auto detach = util::fail_guard([&]() {
      if (attached) {
        std::lock_guard live_lock {live_audio->_mutex};
        live_audio->available.store(false);
        live_audio->_attached = false;
      }

      std::lock_guard lock {ref->capture_mutex};
      --ref->captures;
    });

    bool managed = false;
    std::shared_ptr<platf::mic_t> mic;
    // Capture setup, live transitions and legacy sink selection all use the same
    // routing lock. Replacing a microphone leaves the old one running until the
    // alternative is ready. The encoder and its packet queue stay in place.
    auto open_live = [&](bool mute, [[maybe_unused]] bool starting) -> bool {
#ifdef _WIN32
      auto &route = live_audio->_windows_route;
      if (starting) {
        auto replacement = route->open(live_format);
        if (!replacement) return false;
        mic = std::move(replacement);
        live_audio->_can_keep_muted.store(route->can_keep_muted());
        // Opening an audible stream does not override the user's existing
        // endpoint mute. Only an explicit unmute command does that.
        if (!mute || !aurora::host_service::ordinary_desktop_allowed()) {
          live_audio->muted.store(route->muted());
          return true;
        }
      }
      if (!route->set_muted(mute)) {
        live_audio->muted.store(route->muted());
        return false;
      }
      live_audio->_windows_mute_intent = mute;
#elif defined(__APPLE__)
      if (starting && live_audio->_tap && mute == live_audio->muted.load() &&
          live_audio->_tap_channels == stream.channelCount && live_audio->_tap_frames == frame_size) {
        mic = live_audio->_tap;
      } else {
        auto replacement = open_microphone(!mute);
        if (!replacement) {
          return false;
        }
        mic = std::move(replacement);
        live_audio->_tap = mic;
        live_audio->_tap_channels = stream.channelCount;
        live_audio->_tap_frames = frame_size;
      }
      detail::prepare_live_mac_tap(*mic);
#else
      return false;
#endif
      live_audio->muted.store(mute);
      return true;
    };

    if (live_audio) {
      std::lock_guard live_lock {live_audio->_mutex};
      std::lock_guard lock {ref->capture_mutex};
      attached = !live_audio->_finished && !live_audio->_attached;
      if (attached) {
        live_audio->_attached = true;
        if (live_audio->host_controls &&
            (ref->live_owner == live_audio.get() || (ref->captures == 1 && !ref->live_owner && !ref->restore_sink))) {
#ifdef _WIN32
          if (!live_audio->_windows_route) {
            live_audio->_windows_route = detail::make_live_windows_route(*control, config::audio.sink);
          }
          managed = static_cast<bool>(live_audio->_windows_route);
#elif defined(__APPLE__)
          managed = config::audio.sink.empty();
#endif
          if (managed) {
            const bool reattaching = static_cast<bool>(live_audio->_context);
            if (!reattaching) {
              live_audio->_context = get_audio_ctx_ref();
            }
            ref->live_owner = live_audio.get();
#if defined(__APPLE__) && defined(AURORA_SUNSHINE_HOST)
            live_audio->_can_keep_muted.store(platf::aurora_safety::output_mute_available());
#endif
            const bool requested = live_audio->requested_muted.load();
            // While another capture is attached, keep the existing route pinned.
            const bool applied = live_audio->muted.load();
#ifdef _WIN32
            const bool target = reattaching ? live_audio->_windows_mute_intent : requested;
#else
            const bool target = ref->captures == 1 ? requested : applied;
#endif
            const bool opened = open_live(target, true);
            if (!opened) {
              const bool fallback = reattaching ? applied : !target;
              if (!mic && ref->captures == 1 && target != fallback) {
                open_live(fallback, true);
              }
              live_audio->reject(requested);
            }
#ifdef _WIN32
            if (opened && requested == applied) {
              // Publish a local mute change without replacing a queued command.
              live_audio->reject(requested);
            }
#endif
          }
        }
      }
    }

    if (!mic && !managed) {
      std::lock_guard lock {ref->capture_mutex};
      const bool use_virtual = !virtual_sink.empty() && (!host_audio || physical.empty());
      const auto &sink = use_virtual ? virtual_sink : physical;
#ifdef _WIN32
      const bool managed_connection = live_audio && live_audio->host_controls;
#else
      constexpr bool managed_connection = false;
#endif
      // Only the first legacy stream selects the shared default. An Aurora route
      // stays owned across a physical detach, including when a legacy client joins.
      if (!managed_connection && !ref->live_owner && !ref->sink_flag->exchange(true)) {
        ref->restore_sink = ref->sink.host != sink;
        if (ref->restore_sink && control->set_sink(sink)) {
          return;
        }
        ref->legacy_muted = use_virtual;
      }

      const bool request = attached && live_audio->requested_muted.load();
      mic = open_legacy_microphone();
      if (attached) {
#if defined(__APPLE__)
        live_audio->muted.store(mic && config::audio.sink.empty() && !host_audio);
#else
        live_audio->muted.store(ref->legacy_muted);
#endif
        live_audio->reject(request);
      }
    }

    if (!mic) {
      return;
    }

    init_failure_fg.disable();

    // Capture takes place on this thread. Live WASAPI clients share a single
    // MMCSS registration. Legacy microphones manage their own registration.
#ifdef _WIN32
    auto scheduling = managed ? detail::init_live_windows_worker(true) : nullptr;
#endif
    platf::adjust_thread_priority(platf::thread_priority_e::critical);

    auto samples = std::make_shared<sample_queue_t::element_type>(30);
    std::jthread thread {encodeThread, samples, config, channel_data};
    auto fg = util::fail_guard([&]() {
      if (attached) {
        live_audio->available.store(false);
      }
      samples->stop();
      thread.join();
      shutdown_event->view();
    });

    const bool service = aurora::host_service::active();
    const int samples_per_frame = frame_size * stream.channelCount;
    bool initial_audio_state_published = false;
    while (!shutdown_event->peek()) {
      if (managed) {
        std::lock_guard lock {ref->capture_mutex};
        const bool exclusive = ref->captures == 1;
        const bool requested = live_audio->requested_muted.load();
        live_audio->available.store(exclusive
#ifdef _WIN32
                                   && live_audio->_can_keep_muted.load()
#endif
        );
        if (requested != live_audio->muted.load() && aurora::host_service::ordinary_desktop_allowed() &&
            (!exclusive || !open_live(requested, false))) {
          live_audio->reject(requested);
        }
      }
      if (!initial_audio_state_published) {
        publish_audio_state();
        publish_on_early_return.disable();
        initial_audio_state_published = true;
      }

      const auto generation = aurora::host_service::desktop_generation();
      std::vector<float> sample_buffer(samples_per_frame);
      switch (mic->sample(sample_buffer)) {
        case platf::capture_e::ok:
          if (service && !aurora::host_service::same_desktop(generation, aurora::host_service::desktop_generation())) break;
          if (attached) {
            const auto gain = live_audio->capture_gain.load(std::memory_order_relaxed);
            if (gain != 100) {
              const float factor = gain / 100.0f;
              for (auto &sample : sample_buffer) sample *= factor;
            }
          }
          samples->raise(audio_sample_t {std::move(sample_buffer), generation});
          break;
        case platf::capture_e::timeout:
          break;
        case platf::capture_e::reinit:
          BOOST_LOG(info) << "Reinitializing audio capture"sv;
          if (attached) {
            live_audio->available.store(false);
          }
          mic.reset();
          do {
            std::lock_guard lock {ref->capture_mutex};
            if (managed) {
              const bool applied = live_audio->muted.load();
              const bool requested = live_audio->requested_muted.load();
#ifdef _WIN32
              const bool target = live_audio->_windows_mute_intent;
#else
              const bool target = applied;
#endif
              const bool opened = open_live(target, true);
              if (!opened && ref->captures == 1) {
                if (!mic) open_live(!target, true);
                live_audio->reject(requested);
              }
#ifdef _WIN32
              if (opened && requested == applied) {
                live_audio->reject(requested);
              }
#endif
            } else {
              mic = open_legacy_microphone();
            }
            if (!mic) {
              BOOST_LOG(warning) << "Couldn't re-initialize audio input"sv;
            }
          } while (!mic && !shutdown_event->view(5s));
          break;
        default:
          return;
      }
    }
  }

  audio_ctx_ref_t get_audio_ctx_ref() {
    static auto control_shared {safe::make_shared<audio_ctx_t>(start_audio_control, stop_audio_control)};
    return control_shared.ref();
  }

  bool is_audio_ctx_sink_available(const audio_ctx_t &ctx) {
    if (!ctx.control) {
      return false;
    }

    const std::string &sink = ctx.sink.host.empty() ? config::audio.sink : ctx.sink.host;
    if (sink.empty()) {
      return false;
    }

    return ctx.control->is_sink_available(sink);
  }

  /**
   * @brief Select the Opus stream configuration for a channel count and quality tier.
   */
  int map_stream(int channels, bool quality) {
    int shift = quality ? 1 : 0;
    switch (channels) {
      case 2:
        return STEREO + shift;
      case 6:
        return SURROUND51 + shift;
      case 8:
        return SURROUND71 + shift;
    }
    return STEREO;
  }

  int start_audio_control(audio_ctx_t &ctx) {
    auto fg = util::fail_guard([]() {
      BOOST_LOG(warning) << "There will be no audio"sv;
    });

    ctx.sink_flag = std::make_unique<std::atomic_bool>(false);

    // The default sink has not been replaced yet.
    ctx.restore_sink = false;

    if (!(ctx.control = platf::audio_control())) {
      return 0;
    }

    auto sink = ctx.control->sink_info();
    if (!sink) {
      // Let the calling code know it failed
      ctx.control.reset();
      return 0;
    }

    ctx.sink = std::move(*sink);

    fg.disable();
    return 0;
  }

  void stop_audio_control(audio_ctx_t &ctx) {
    // restore audio-sink if applicable
    if (!ctx.restore_sink) {
      return;
    }

    // Change back to the host sink, unless there was none
    const std::string &sink = ctx.sink.host.empty() ? config::audio.sink : ctx.sink.host;
    if (!sink.empty()) {
      // Best effort, it's allowed to fail
      ctx.control->set_sink(sink);
    }
  }

  void apply_surround_params(opus_stream_config_t &stream, const stream_params_t &params) {
    stream.channelCount = params.channelCount;
    stream.streams = params.streams;
    stream.coupledStreams = params.coupledStreams;
    stream.mapping = params.mapping;
  }
}  // namespace audio
