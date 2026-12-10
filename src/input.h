/**
 * @file src/input.h
 * @brief Declarations for gamepad, keyboard, and mouse input handling.
 */
#pragma once

// standard includes
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

// local includes
#include "platform/common.h"
#include "thread_safe.h"

namespace input {
  struct input_t;

  inline constexpr std::uint32_t AURORA_DISPLAY_BARRIER = 0x41554453;  ///< NV input magic for the displayed-frame barrier.
  using display_barrier_validator_t = std::function<bool(std::uint32_t generation, std::uint32_t client_presented_frame)>;  ///< Control-layer proof, run on the ordered input worker.

  /**
   * @brief Queue an exclusive display transition on the same worker as pointer packets.
   * @param input Active stream input state.
   * @param generation Nonzero generation increasing within this stream.
   * @param on_paused Called after releasing the old buttons. False restores the previous route.
   * @param validate_barrier Validates the presented frame and arms the platform route before returning true.
   * @param pause_platform Whether to disarm the old platform input before the callback.
   * @return True when queued. No success callback is emitted for a stale or closed generation.
   */
  [[nodiscard]] bool enqueue_display_switch(const std::shared_ptr<input_t> &input, std::uint32_t generation,
                                            std::function<bool()> on_paused, display_barrier_validator_t validate_barrier,
                                            bool pause_platform = true);

  /**
   * @brief Close this input epoch and release held buttons before destroying the platform selection.
   * @param input Active stream input state.
   * @param on_stopped Optional completion callback on the input worker.
   */
  void enqueue_display_stop(const std::shared_ptr<input_t> &input, std::function<void()> on_stopped = {});

#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
  /** @brief Return to the ordinary pointer route after clearing an exact Windows capture target. */
  void enqueue_display_reset(const std::shared_ptr<input_t> &input);
#endif

#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
  /** @brief Accept a presentation barrier only when the ordered input worker has the new viewport. */
  bool windows_display_viewport_ready(const std::shared_ptr<input_t> &input, std::uint32_t id, std::uint32_t generation);
#endif

  /**
   * @brief Write a debug log representation of the input packet.
   *
   * @param input Raw input packet to format for logging.
   */
  void print(void *input);
  /**
   * @brief Reset stream input state after a client disconnect or shutdown.
   *
   * @param input Shared stream input state to reset.
   */
  void reset(std::shared_ptr<input_t> &input);

  /**
   * @brief Destroy every retained virtual gamepad session.
   *
   * Retained gamepads survive a paused transport connection so they can be reused on resume. Call this when the
   * streamed application or all streaming sessions are explicitly terminated.
   */
  void terminate_gamepads();

  /**
   * @brief Destroy virtual gamepads retained for one paired client.
   *
   * @param session_id Stable paired-client identity used by alloc().
   */
  void terminate_gamepads(std::string_view session_id);

  /**
   * @brief Queue an authenticated, decrypted input message for platform passthrough.
   * @param input Active stream input state.
   * @param input_data Raw NV input message.
   * @param reliable_mouse True only for authenticated reliable mouse-channel delivery.
   */
  void passthrough(
    std::shared_ptr<input_t> &input,
    std::vector<std::uint8_t> &&input_data,
    bool reliable_mouse = false,
    std::uint64_t service_generation = 0
  );

  /**
   * @brief Initialize global input resources and platform backends.
   *
   * @return Cleanup handle for initialized input resources, or null if none are required.
   */
  [[nodiscard]] std::unique_ptr<platf::deinit_t> init();

  /**
   * @brief Probe whether the platform can create virtual gamepads.
   *
   * @return True when at least one configured gamepad backend is available.
   */
  bool probe_gamepads();

  /**
   * @brief Recreate shared libvirtualhid keyboard and mouse devices after a license-state change.
   *
   * The work is serialized with streamed input so both backends can switch
   * safely between the Windows HID and SendInput paths.
   */
  void refresh_virtual_input();

  /**
   * @brief Allocate and initialize platform input state for a stream.
   *
   * @param mail Mailbox used to exchange messages with worker threads.
   * @param session_id Stable paired-client identity shared by launch and resume connections.
   * @return Shared input state bound to the stream mailbox.
   */
  std::shared_ptr<input_t> alloc(safe::mail_t mail, std::string session_id);

#ifdef SUNSHINE_TESTS
  namespace testing {
    /**
     * @brief Replace the global platform input backend for a unit test.
     *
     * @param input Test-owned platform input backend.
     */
    void set_platform_input(platf::input_t input);

    /**
     * @brief Allocate a gamepad directly in retained input state for a unit test.
     *
     * @param input Retained input state.
     * @param client_index Client-relative controller index.
     * @param metadata Client-reported controller metadata.
     * @return Assigned global gamepad slot, or -1 on failure.
     */
    int alloc_gamepad(std::shared_ptr<input_t> &input, std::uint8_t client_index, const platf::gamepad_arrival_t &metadata);

    /**
     * @brief Return the global gamepad slot stored for a test controller.
     *
     * @param input Retained input state.
     * @param client_index Client-relative controller index.
     * @return Assigned global gamepad slot, or -1 when unallocated.
     */
    int gamepad_id(const std::shared_ptr<input_t> &input, std::uint8_t client_index);

    /**
     * @brief Keyboard event Sunshine emitted toward the platform backend.
     */
    struct keyboard_event_t {
      std::uint16_t key_code;  ///< Platform keycode after the configured keybinding remap.
      bool release;  ///< Whether the event releases the key.
      std::uint8_t flags;  ///< Bit flags carried by the client keyboard packet.
    };

    /**
     * @brief Redirect keyboard output away from the host operating system.
     *
     * Tests must install a sink before emitting keys, otherwise the events are typed into the
     * machine running the test suite.
     *
     * @param sink Recorder invoked in place of platf::keyboard_update, or empty to restore
     *             delivery to the platform backend.
     */
    void set_keyboard_sink(std::function<void(const keyboard_event_t &)> sink);

    /**
     * @brief Process one client keyboard packet on the calling thread.
     *
     * @param input Retained input state.
     * @param key_code Windows virtual-key code sent by the client.
     * @param modifiers Client modifier bitmask carried by the packet.
     * @param flags Bit flags carried by the client keyboard packet.
     * @param release Whether the packet releases the key.
     */
    void send_keyboard_packet(std::shared_ptr<input_t> &input, std::uint16_t key_code, std::uint8_t modifiers, std::uint8_t flags, bool release);

    /**
     * @brief Forget every key Sunshine tracks as pressed and cancel any pending key repeat.
     */
    void reset_keyboard_state();

    /**
     * @brief Release every key Sunshine tracks as pressed, as a disconnect does.
     */
    void release_held_keys();

    /**
     * @brief Validate raw protocol input bytes for a unit test.
     *
     * @param packet Raw packet bytes.
     * @return True when the packet is safe for typed processing.
     */
    bool is_valid_input_packet(std::span<const std::uint8_t> packet);

    /**
     * @brief Return the number of validated packets waiting in a test input queue.
     *
     * @param input Shared stream input state.
     * @return Number of queued packets, or zero for an empty input pointer.
     */
    std::size_t queued_input_packet_count(const std::shared_ptr<input_t> &input);

    /** @brief Process one FIFO item in a fixture with the task pool stopped. */
    void process_next_input(const std::shared_ptr<input_t> &input);

    /** @brief Inspect the current pointer gate in a fixture without posting an OS event. */
    bool allows_pointer_packet(const std::shared_ptr<input_t> &input, std::uint32_t magic, bool reliable_mouse);

    /** @brief Simulate the result of delivering an absolute pointer position. */
    void set_pointer_positioned(const std::shared_ptr<input_t> &input, bool delivered);
  }  // namespace testing
#endif

  /**
   * @brief Touchscreen coordinate bounds used to scale absolute input.
   */
  struct touch_port_t: public platf::touch_port_t {
    int env_width;  ///< Width of the full capture environment in physical pixels.
    int env_height;  ///< Height of the full capture environment in physical pixels.

    // Offset x and y coordinates of the client
    float client_offsetX;  ///< Horizontal client viewport offset used when scaling touch input.
    float client_offsetY;  ///< Vertical client viewport offset used when scaling touch input.

    float scalar_inv;  ///< Inverse scale factor from client coordinates to display coordinates.
    float scalar_tpcoords;  ///< Scale factor from client coordinates to touch-port coordinates.

    int env_logical_width;  ///< Width of the full capture environment after display scaling.
    int env_logical_height;  ///< Height of the full capture environment after display scaling.

#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
    std::uint32_t aurora_display_id = 0;  ///< Exact capture ID used to create these bounds.
    std::uint32_t aurora_display_generation = 0;  ///< Presentation generation that owns these bounds.
    std::uintptr_t aurora_monitor = 0;  ///< GDI monitor handle used for per-event bounds checks.
    int aurora_monitor_width = 0;  ///< Physical image width.
    int aurora_monitor_height = 0;  ///< Physical image height.
#endif

    /**
     * @brief Check whether the touch-port bounds are initialized.
     */
    explicit operator bool() const {
      return width != 0 && height != 0 && env_width != 0 && env_height != 0;
    }
  };

  /**
   * @brief Scale the ellipse axes according to the provided size.
   * @param val The major and minor axis pair.
   * @param rotation The rotation value from the touch/pen event.
   * @param scalar The scalar cartesian coordinate pair.
   * @return The major and minor axis pair.
   */
  std::pair<float, float> scale_client_contact_area(const std::pair<float, float> &val, uint16_t rotation, const std::pair<float, float> &scalar);
}  // namespace input
