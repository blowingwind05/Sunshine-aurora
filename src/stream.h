/**
 * @file src/stream.h
 * @brief Declarations for the streaming protocols.
 */
#pragma once

// standard includes
#include <utility>

// lib includes
#include <boost/asio.hpp>

// local includes
#include "audio.h"
#include "crypto.h"
#include "video.h"
#if defined(AURORA_SUNSHINE_HOST) && (defined(_WIN32) || defined(__APPLE__))
  #include "aurora_session_displays.h"
#endif
#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
  #include "aurora_video_bitrate.h"
#endif

#ifdef AURORA_MACOS_PRIVACY_PREVIEW
namespace rtsp_stream {
  enum class aurora_privacy_action;
}
#endif

namespace stream {
  constexpr auto VIDEO_STREAM_PORT = 9;  ///< GameStream base-port offset used for the video UDP stream.
  constexpr auto CONTROL_PORT = 10;  ///< GameStream base-port offset used for the control channel.
  constexpr auto AUDIO_STREAM_PORT = 11;  ///< GameStream base-port offset used for the audio UDP stream.

  struct session_t;

  /**
   * @brief Stream configuration shared by capture and network senders.
   */
  struct config_t {
    audio::config_t audio;  ///< Audio capture configuration for the stream.
    video::config_t monitor;  ///< Video capture and encoder configuration for the selected monitor.
#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
    std::optional<aurora::video_bitrate::budget_t> live_bitrate;  ///< Negotiated client and encoder budget.
#endif

    int packetsize;  ///< Maximum payload size for network packets.
    int minRequiredFecPackets;  ///< Minimum recovery packets required before FEC is emitted.
    int mlFeatureFlags;  ///< Moonlight feature flags negotiated for this session.
    int controlProtocolType;  ///< GameStream control protocol variant selected by the client.
    int audioQosType;  ///< Audio QoS type.
    int videoQosType;  ///< Video QoS type.

    uint32_t encryptionFlagsEnabled;  ///< Bitmask of GameStream encryption features enabled for the session.

    std::optional<int> gcmap;  ///< Optional game-controller mapping override from the launch request.
  };

  namespace session {
    /**
     * @brief Enumerates supported state options.
     */
    enum class state_e : int {
      STOPPED,  ///< The session is stopped
      STOPPING,  ///< The session is stopping
      STARTING,  ///< The session is starting
      RUNNING,  ///< The session is running
    };

    /**
     * @brief Allocate and initialize platform input state for a stream.
     *
     * @param config Configuration values to apply.
     * @param launch_session Launch session.
     * @return Allocated object or identifier, or an error value on failure.
     */
    std::shared_ptr<session_t> alloc(config_t &config, rtsp_stream::launch_session_t &launch_session);
    /**
     * @brief Start a streaming session for the supplied peer address.
     *
     * @param session Active streaming or pairing session for the request.
     * @param addr_string Addr string.
     * @return Start status.
     */
    int start(session_t &session, const std::string &addr_string);
    /**
     * @brief Stop a streaming session and prevent more packets from being queued.
     *
     * @param session Active streaming or pairing session for the request.
     */
    void stop(session_t &session);
    /**
     * @brief Wait for worker threads owned by the session to exit.
     *
     * @param session Active streaming or pairing session for the request.
     */
    void join(session_t &session);
    /**
     * @brief Platform handle returned from stream setup.
     *
     * @param session Active streaming or pairing session for the request.
     * @return Current lifecycle state for the stream session.
     */
    state_e state(session_t &session);
    /**
     * @brief Return the paired client certificate for a stream session.
     *
     * @param session Active streaming or pairing session for the request.
     * @return PEM certificate associated with the session's client.
     */
    const std::string &client_cert(session_t &session);
#if defined(AURORA_SUNSHINE_HOST) && (defined(_WIN32) || defined(__APPLE__))
    /** @brief Capture/input handle valid for the lifetime of this exact stream. */
    aurora::session_display::capture_target &aurora_display_capture(session_t &session);

    /** @brief Retain capture configuration until the shared video producer drains. */
    std::shared_ptr<aurora::session_display::capture_target> aurora_display_capture_handle(session_t &session);
#endif

#if defined(AURORA_SUNSHINE_HOST) && (defined(_WIN32) || defined(__APPLE__))
    /** @brief Apply an authorized display command under the RTSP registry lock. */
    aurora::session_display::result aurora_display_command(session_t &session,
      const aurora::session_display::command &request, const std::function<bool()> &authorized);

    /** @brief Whether the stream's display leases or capture override require exclusive admission. */
    bool aurora_display_exclusive(const session_t &session);

    /** @brief Whether the active Aurora display disappeared or a capture switch timed out. */
    bool aurora_display_failed(const session_t &session);
#endif
#if defined(AURORA_MACOS_PRIVACY_PREVIEW)
    /** @brief Whether the stream owns a curtain, including while starting or stopping capture. */
    bool aurora_mac_privacy_owned(const session_t &session);
    /** @brief Whether the stream owns a curtain and the protected capture can continue. */
    bool aurora_mac_privacy_healthy(const session_t &session);
    /** @brief Begin removing the macOS curtain and release the stream's privacy ownership. */
    void aurora_mac_privacy_release(session_t &session);
    /** @brief Apply an authenticated command under the RTSP registry lock. */
    std::string_view aurora_mac_session_privacy(session_t &session, rtsp_stream::aurora_privacy_action action);
#endif
#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
    /** @brief Return the bitrate controller for a live, encrypted, video-producing session. */
    aurora::video_bitrate::control_t *live_bitrate(session_t &session, bool requires_video);

    bool aurora_privacy_can_control(const session_t &session);
    bool aurora_privacy_owned(const session_t &session);
    bool aurora_privacy_acquire(session_t &session);
    void aurora_privacy_release(session_t &session);
    bool aurora_displays_owned(const session_t &session);
    bool aurora_displays_closed(const session_t &session);
    /** @brief Release a physical capture override and move capture to the display-off virtual output. */
    bool aurora_displays_close(session_t &session);
    /**
     * @brief Restore the local display layout and re-enumerate capture.
     * @param session The stream that owns the display-off layout.
     * @param coverage_lost Whether to clear privacy ownership while Windows retries a failed restoration.
     * @return Whether the layout was restored immediately or there was no layout to restore.
     */
    bool aurora_displays_restore(session_t &session, bool coverage_lost = false);
#endif
  }  // namespace session
}  // namespace stream
