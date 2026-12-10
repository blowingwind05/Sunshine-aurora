/**
 * @file tests/unit/test_input.cpp
 * @brief Tests for retained stream input and virtual gamepad lifecycle behavior.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

// moonlight-common-c includes
extern "C" {
#include <moonlight-common-c/src/Input.h>
}

// local includes
#include "src/config.h"
#include "src/input.h"
#include "src/platform/virtualhid_input.h"
#include "src/utility.h"

namespace {
  /**
   * @brief Protocol metadata for a fixed-size input packet.
   */
  struct input_packet_spec_t {
    std::uint32_t magic;  ///< Packet type identifier.
    std::size_t size;  ///< Complete fixed packet size.
  };

  /**
   * @brief Create raw input bytes with a caller-selected header and buffer size.
   *
   * @param magic Packet type identifier.
   * @param declared_size Packet size declared after the size field.
   * @param actual_size Number of bytes available in the packet buffer.
   * @return Raw packet bytes.
   */
  std::vector<std::uint8_t> make_input_packet(std::uint32_t magic, std::uint32_t declared_size, std::size_t actual_size) {
    std::vector<std::uint8_t> packet(actual_size);
    const NV_INPUT_HEADER header {
      util::endian::big(declared_size),
      util::endian::little(magic),
    };
    if (!packet.empty()) {
      std::memcpy(packet.data(), &header, std::min(packet.size(), sizeof(header)));
    }
    return packet;
  }

  /** @brief Encode the Aurora barrier using the NV header and two exact big-endian words. */
  std::vector<std::uint8_t> display_barrier(std::uint32_t generation, std::uint32_t frame) {
    const std::array payload {util::endian::big(generation), util::endian::big(frame)};
    auto packet = make_input_packet(input::AURORA_DISPLAY_BARRIER, 12, sizeof(NV_INPUT_HEADER) + sizeof(payload));
    std::memcpy(packet.data() + sizeof(NV_INPUT_HEADER), payload.data(), sizeof(payload));
    return packet;
  }

  /**
   * @brief Fixture that installs a fake global virtual input backend.
   */
  class InputGamepadSessionTest: public ::testing::Test {
  protected:
    /**
     * @brief Preserve configuration and install observable fake devices.
     */
    void SetUp() override {
      original_input_ = config::input;
      config::input.controller = true;
      config::input.gamepad = "xseries";

      auto platform_input = platf::input();
      ASSERT_TRUE(platform_input);
      auto &context = platf::virtualhid::get_input_context(platform_input);
      context = platf::virtualhid::input_context_t {lvh::BackendKind::fake};
      context_ = &context;
      runtime_ = context.runtime.get();
      ASSERT_NE(runtime_, nullptr);
      input::testing::set_platform_input(std::move(platform_input));
    }

    /**
     * @brief Destroy retained test sessions and restore configuration.
     */
    void TearDown() override {
      input::terminate_gamepads();
      input::testing::set_platform_input({});
      context_ = nullptr;
      runtime_ = nullptr;
      config::input = std::move(original_input_);
    }

    /**
     * @brief Access the fake runtime installed for the current test.
     *
     * @return Fake libvirtualhid runtime.
     */
    lvh::Runtime &runtime() const {
      return *runtime_;
    }

    /**
     * @brief Access the shared libvirtualhid input context installed for the test.
     *
     * @return Fake input context.
     */
    platf::virtualhid::input_context_t &context() const {
      return *context_;
    }

  private:
    platf::virtualhid::input_context_t *context_ = nullptr;  ///< Fake input context installed in the global backend.
    lvh::Runtime *runtime_ = nullptr;  ///< Fake runtime installed in the global input backend.
    config::input_t original_input_;  ///< Input configuration restored after each test.
  };
}  // namespace

TEST(InputDisplayBarrierTest, ConsumesOnlyExactPacketLength) {
  auto packet = display_barrier(0x01020304, 0xF0E0D0C0);
  EXPECT_TRUE(input::testing::is_valid_input_packet(packet));
  packet.push_back(0);
  EXPECT_FALSE(input::testing::is_valid_input_packet(packet));
  packet.resize(sizeof(NV_INPUT_HEADER) + 7);
  EXPECT_FALSE(input::testing::is_valid_input_packet(packet));
}

TEST_F(InputGamepadSessionTest, DisplayBarrierSerializesPauseValidationAndResume) {
  auto session = input::alloc(std::make_shared<safe::mail_raw_t>(), "display-barrier-fixture");
  std::vector<std::pair<std::uint32_t, std::uint32_t>> calls;
  const auto before = [&] { calls.emplace_back(0, 0); return true; };
  const auto validator = [&](std::uint32_t generation, std::uint32_t presented) {
    calls.emplace_back(generation, presented);
    return presented == 0xF0E0D0C0;
  };
  constexpr auto generation = 0x01020304;
  const auto allowed = [&](std::uint32_t magic, bool reliable = true) {
    return input::testing::allows_pointer_packet(session, magic, reliable);
  };
  const auto next = [&] { input::testing::process_next_input(session); };
  EXPECT_FALSE(input::enqueue_display_switch(session, 0, before, validator));
  input::passthrough(session, display_barrier(generation, 0xF0E0D0C0), true);
  ASSERT_TRUE(input::enqueue_display_switch(session, generation, before, validator));
  input::passthrough(session, display_barrier(generation, 0xF0E0D0C0), false);
  input::passthrough(session, display_barrier(generation - 1, 0xF0E0D0C0), true);
  input::passthrough(session, display_barrier(generation, 1), true);
  input::passthrough(session, display_barrier(generation, 0xF0E0D0C0), true);

  next();  // An early reliable barrier has no pending transition.
  EXPECT_TRUE(calls.empty());
  next();  // Old target would be released before this callback.
  ASSERT_EQ(calls.size(), 1);
  EXPECT_FALSE(allowed(MOUSE_MOVE_ABS_MAGIC));
  EXPECT_FALSE(allowed(MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5));
  EXPECT_TRUE(allowed(KEY_DOWN_EVENT_MAGIC, false));
  next();  // Wrong generation has no effect. The unreliable marker was not enqueued.
  EXPECT_EQ(calls.size(), 1);
  next();  // Valid generation with unproven frame remains paused.
  ASSERT_EQ(calls.size(), 2);
  EXPECT_EQ(calls.back(), std::make_pair(static_cast<std::uint32_t>(generation), 1u));
  EXPECT_FALSE(allowed(SCROLL_MAGIC_GEN5));
  next();  // The specified frame is the only acknowledgement that opens the route.
  ASSERT_EQ(calls.size(), 3);
  EXPECT_EQ(calls.back(), std::make_pair(static_cast<std::uint32_t>(generation), 0xF0E0D0C0u));
  EXPECT_TRUE(allowed(MOUSE_MOVE_ABS_MAGIC));
  EXPECT_FALSE(allowed(MOUSE_MOVE_ABS_MAGIC, false));
  EXPECT_FALSE(allowed(MOUSE_MOVE_REL_MAGIC_GEN5));
  EXPECT_FALSE(allowed(MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5));
  EXPECT_FALSE(allowed(SS_HSCROLL_MAGIC));
  input::testing::set_pointer_positioned(session, true);
#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
  // The fixture confirms presentation without publishing a matching Windows viewport.
  EXPECT_FALSE(allowed(MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5));
  EXPECT_FALSE(allowed(SCROLL_MAGIC_GEN5));
  EXPECT_FALSE(allowed(SS_HSCROLL_MAGIC));
#else
  EXPECT_TRUE(allowed(MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5));
  EXPECT_TRUE(allowed(SCROLL_MAGIC_GEN5));
  EXPECT_TRUE(allowed(SS_HSCROLL_MAGIC));
#endif
  EXPECT_FALSE(allowed(SS_TOUCH_MAGIC));
  input::testing::set_pointer_positioned(session, false);
  EXPECT_TRUE(allowed(MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5));

  ASSERT_TRUE(input::enqueue_display_switch(session, generation, before, validator));
  input::passthrough(session, display_barrier(generation, 0xF0E0D0C0), true);
  next();
  next();
  EXPECT_EQ(calls.size(), 3);  // Duplicate begin and replay are harmless.
  ASSERT_TRUE(input::enqueue_display_switch(session, generation + 1, [] { return false; }, validator, false));
  input::passthrough(session, display_barrier(generation + 1, 0xF0E0D0C0), true);
  next();
  next();
  EXPECT_TRUE(allowed(MOUSE_MOVE_ABS_MAGIC));
  EXPECT_FALSE(allowed(MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5));
  EXPECT_EQ(calls.size(), 3);  // A failed media start restores the old route and disregards its new barrier.
  ASSERT_TRUE(input::enqueue_display_switch(session, generation + 1, before, validator));
  next();
  EXPECT_FALSE(allowed(MOUSE_MOVE_ABS_MAGIC));
  input::enqueue_display_stop(session, before);
  input::passthrough(session, display_barrier(generation + 1, 0xF0E0D0C0), true);
  next();
  next();
  EXPECT_EQ(calls.size(), 5);
  EXPECT_FALSE(allowed(MOUSE_MOVE_ABS_MAGIC));
}

#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
/** @brief Retire the old pointer route and barrier before the next display transition. */
TEST_F(InputGamepadSessionTest, DisplayResetRestoresOrdinaryPointerInput) {
  auto session = input::alloc(std::make_shared<safe::mail_raw_t>(), "display-reset-fixture");
  const auto next = [&] {
    input::testing::process_next_input(session);
  };
  const auto allowed = [&] {
    return input::testing::allows_pointer_packet(session, MOUSE_MOVE_ABS_MAGIC, false);
  };
  unsigned starts = 0;
  unsigned acknowledgements = 0;
  const auto start = [&] {
    ++starts;
    return true;
  };
  const auto acknowledge = [&](std::uint32_t, std::uint32_t) {
    ++acknowledgements;
    return true;
  };
  constexpr std::uint32_t generation = 3;
  ASSERT_TRUE(input::enqueue_display_switch(session, generation, start, acknowledge));
  next();
  EXPECT_FALSE(allowed());
  EXPECT_EQ(starts, 1);

  input::enqueue_display_reset(session);
  input::passthrough(session, display_barrier(generation, 1), true);
  ASSERT_TRUE(input::enqueue_display_switch(session, generation, start, acknowledge));
  next();
  next();
  next();
  EXPECT_TRUE(allowed());
  EXPECT_EQ(starts, 1);
  EXPECT_EQ(acknowledgements, 0);

  ASSERT_TRUE(input::enqueue_display_switch(session, generation + 1, start, acknowledge));
  next();
  EXPECT_FALSE(allowed());
  EXPECT_EQ(starts, 2);

  input::enqueue_display_stop(session);
  input::enqueue_display_reset(session);
  next();
  next();
  EXPECT_FALSE(allowed());
}
#endif

TEST(InputPacketValidationTest, RejectsEveryBufferShorterThanTheHeader) {
  for (std::size_t actual_size = 0; actual_size < sizeof(NV_INPUT_HEADER); ++actual_size) {
    const auto packet = make_input_packet(UTF8_TEXT_EVENT_MAGIC, sizeof(std::uint32_t), actual_size);
    EXPECT_FALSE(input::testing::is_valid_input_packet(packet)) << "actual_size=" << actual_size;
  }
}

TEST(InputPacketValidationTest, RejectsDeclaredSizesOutsideTheAvailableBuffer) {
  constexpr std::uint32_t unknown_magic = 0x12345678;
  for (std::uint32_t declared_size = 0; declared_size < sizeof(std::uint32_t); ++declared_size) {
    const auto packet = make_input_packet(unknown_magic, declared_size, sizeof(NV_INPUT_HEADER));
    EXPECT_FALSE(input::testing::is_valid_input_packet(packet)) << "declared_size=" << declared_size;
  }

  const auto truncated_packet = make_input_packet(unknown_magic, sizeof(std::uint32_t) + 1, sizeof(NV_INPUT_HEADER));
  EXPECT_FALSE(input::testing::is_valid_input_packet(truncated_packet));

  const auto overflowing_size = make_input_packet(
    unknown_magic,
    std::numeric_limits<std::uint32_t>::max(),
    sizeof(NV_INPUT_HEADER)
  );
  EXPECT_FALSE(input::testing::is_valid_input_packet(overflowing_size));
}

TEST(InputPacketValidationTest, ValidatesUnicodePacketBoundsWithoutOverflow) {
  const auto empty_packet = make_input_packet(UTF8_TEXT_EVENT_MAGIC, sizeof(std::uint32_t), sizeof(NV_INPUT_HEADER));
  EXPECT_TRUE(input::testing::is_valid_input_packet(empty_packet));

  constexpr std::uint32_t maximum_declared_size = sizeof(std::uint32_t) + UTF8_TEXT_EVENT_MAX_COUNT;
  const auto maximum_packet = make_input_packet(
    UTF8_TEXT_EVENT_MAGIC,
    maximum_declared_size,
    sizeof(std::uint32_t) + maximum_declared_size
  );
  EXPECT_TRUE(input::testing::is_valid_input_packet(maximum_packet));

  const auto oversized_text = make_input_packet(
    UTF8_TEXT_EVENT_MAGIC,
    maximum_declared_size + 1,
    sizeof(std::uint32_t) + maximum_declared_size + 1
  );
  EXPECT_FALSE(input::testing::is_valid_input_packet(oversized_text));

  const auto truncated_text = make_input_packet(UTF8_TEXT_EVENT_MAGIC, maximum_declared_size, sizeof(NV_INPUT_HEADER));
  EXPECT_FALSE(input::testing::is_valid_input_packet(truncated_text));
}

TEST(InputPacketValidationTest, EnforcesEveryFixedPacketSize) {
  constexpr std::array packet_specs {
    input_packet_spec_t {MOUSE_MOVE_REL_MAGIC_GEN5, sizeof(NV_REL_MOUSE_MOVE_PACKET)},
    input_packet_spec_t {MOUSE_MOVE_ABS_MAGIC, sizeof(NV_ABS_MOUSE_MOVE_PACKET)},
    input_packet_spec_t {MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5, sizeof(NV_MOUSE_BUTTON_PACKET)},
    input_packet_spec_t {MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5, sizeof(NV_MOUSE_BUTTON_PACKET)},
    input_packet_spec_t {SCROLL_MAGIC_GEN5, sizeof(NV_SCROLL_PACKET)},
    input_packet_spec_t {SS_HSCROLL_MAGIC, sizeof(SS_HSCROLL_PACKET)},
    input_packet_spec_t {KEY_DOWN_EVENT_MAGIC, sizeof(NV_KEYBOARD_PACKET)},
    input_packet_spec_t {KEY_UP_EVENT_MAGIC, sizeof(NV_KEYBOARD_PACKET)},
    input_packet_spec_t {MULTI_CONTROLLER_MAGIC_GEN5, sizeof(NV_MULTI_CONTROLLER_PACKET)},
    input_packet_spec_t {SS_TOUCH_MAGIC, sizeof(SS_TOUCH_PACKET)},
    input_packet_spec_t {SS_PEN_MAGIC, sizeof(SS_PEN_PACKET)},
    input_packet_spec_t {SS_CONTROLLER_ARRIVAL_MAGIC, sizeof(SS_CONTROLLER_ARRIVAL_PACKET)},
    input_packet_spec_t {SS_CONTROLLER_TOUCH_MAGIC, sizeof(SS_CONTROLLER_TOUCH_PACKET)},
    input_packet_spec_t {SS_CONTROLLER_MOTION_MAGIC, sizeof(SS_CONTROLLER_MOTION_PACKET)},
    input_packet_spec_t {SS_CONTROLLER_BATTERY_MAGIC, sizeof(SS_CONTROLLER_BATTERY_PACKET)},
  };

  for (const auto &[magic, size] : packet_specs) {
    const auto declared_size = static_cast<std::uint32_t>(size - sizeof(std::uint32_t));
    const auto valid_packet = make_input_packet(magic, declared_size, size);
    EXPECT_TRUE(input::testing::is_valid_input_packet(valid_packet)) << "magic=" << magic;

    const auto trailing_bytes = make_input_packet(magic, declared_size, size + 8);
    EXPECT_TRUE(input::testing::is_valid_input_packet(trailing_bytes)) << "magic=" << magic;

    const auto wrong_declared_size = make_input_packet(magic, declared_size - 1, size);
    EXPECT_FALSE(input::testing::is_valid_input_packet(wrong_declared_size)) << "magic=" << magic;

    const auto oversized_declared_size = make_input_packet(magic, declared_size + 1, size + 1);
    EXPECT_FALSE(input::testing::is_valid_input_packet(oversized_declared_size)) << "magic=" << magic;

    const auto truncated_packet = make_input_packet(magic, declared_size, size - 1);
    EXPECT_FALSE(input::testing::is_valid_input_packet(truncated_packet)) << "magic=" << magic;
  }
}

TEST(InputPacketValidationTest, PreservesUnknownPacketHandlingWithinDeclaredBounds) {
  constexpr std::uint32_t unknown_magic = 0x12345678;
  const auto packet = make_input_packet(unknown_magic, sizeof(std::uint32_t), sizeof(NV_INPUT_HEADER));
  EXPECT_TRUE(input::testing::is_valid_input_packet(packet));
}

TEST_F(InputGamepadSessionTest, RejectsMalformedBatchablePacketsAtQueueIngress) {
  ASSERT_FALSE(task_pool.running());
  const std::shared_ptr<input::input_t> empty_input;
  EXPECT_EQ(input::testing::queued_input_packet_count(empty_input), 0);

  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "packet-validation-client");
  ASSERT_NE(stream_input, nullptr);

  auto short_header = make_input_packet(SS_PEN_MAGIC, sizeof(std::uint32_t), sizeof(NV_INPUT_HEADER) - 1);
  input::passthrough(stream_input, std::move(short_header));
  EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), 0);

  constexpr std::array batchable_packet_specs {
    input_packet_spec_t {MOUSE_MOVE_REL_MAGIC_GEN5, sizeof(NV_REL_MOUSE_MOVE_PACKET)},
    input_packet_spec_t {MOUSE_MOVE_ABS_MAGIC, sizeof(NV_ABS_MOUSE_MOVE_PACKET)},
    input_packet_spec_t {SCROLL_MAGIC_GEN5, sizeof(NV_SCROLL_PACKET)},
    input_packet_spec_t {SS_HSCROLL_MAGIC, sizeof(SS_HSCROLL_PACKET)},
    input_packet_spec_t {MULTI_CONTROLLER_MAGIC_GEN5, sizeof(NV_MULTI_CONTROLLER_PACKET)},
    input_packet_spec_t {SS_TOUCH_MAGIC, sizeof(SS_TOUCH_PACKET)},
    input_packet_spec_t {SS_PEN_MAGIC, sizeof(SS_PEN_PACKET)},
    input_packet_spec_t {SS_CONTROLLER_TOUCH_MAGIC, sizeof(SS_CONTROLLER_TOUCH_PACKET)},
    input_packet_spec_t {SS_CONTROLLER_MOTION_MAGIC, sizeof(SS_CONTROLLER_MOTION_PACKET)},
  };

  std::size_t valid_packet_count = 0;
  for (const auto &[magic, size] : batchable_packet_specs) {
    const auto declared_size = static_cast<std::uint32_t>(size - sizeof(std::uint32_t));

    auto truncated_packet = make_input_packet(magic, declared_size, size - 1);
    input::passthrough(stream_input, std::move(truncated_packet));
    EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), valid_packet_count) << "magic=" << magic;

    auto valid_packet = make_input_packet(magic, declared_size, size);
    input::passthrough(stream_input, std::move(valid_packet));
    ++valid_packet_count;
    EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), valid_packet_count) << "magic=" << magic;

    auto oversized_declared_size = make_input_packet(magic, declared_size + 1, size + 1);
    input::passthrough(stream_input, std::move(oversized_declared_size));
    EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), valid_packet_count) << "magic=" << magic;
  }
}

TEST_F(InputGamepadSessionTest, ReusesGamepadsAcrossPauseAndDestroysThemOnTermination) {
  const std::string session_id = "paired-client-certificate";
  auto first_mail = std::make_shared<safe::mail_raw_t>();
  auto first = input::alloc(first_mail, session_id);
  ASSERT_NE(first, nullptr);
  const auto active_devices_before_gamepad = runtime().active_device_count();

  const platf::gamepad_arrival_t metadata {LI_CTYPE_XBOX, 0, 0};
  const auto original_id = input::testing::alloc_gamepad(first, 0, metadata);
  ASSERT_GE(original_id, 0);
  EXPECT_EQ(runtime().active_device_count(), active_devices_before_gamepad + 1);

  const std::weak_ptr<input::input_t> paused = first;
  first.reset();
  EXPECT_FALSE(paused.expired());
  EXPECT_EQ(runtime().active_device_count(), active_devices_before_gamepad + 1);

  auto resumed_mail = std::make_shared<safe::mail_raw_t>();
  auto resumed = input::alloc(resumed_mail, session_id);
  ASSERT_NE(resumed, nullptr);
  EXPECT_EQ(paused.lock(), resumed);
  EXPECT_EQ(input::testing::gamepad_id(resumed, 0), original_id);
  EXPECT_EQ(runtime().active_device_count(), active_devices_before_gamepad + 1);

  input::terminate_gamepads(session_id);
  EXPECT_EQ(input::testing::gamepad_id(resumed, 0), -1);
  EXPECT_EQ(runtime().active_device_count(), active_devices_before_gamepad);

  auto replacement = input::alloc(std::make_shared<safe::mail_raw_t>(), session_id);
  EXPECT_NE(replacement, resumed);
}

TEST_F(InputGamepadSessionTest, RefreshesSharedVirtualInputAfterLicenseStateChanges) {
  ASSERT_NE(context().keyboard, nullptr);
  ASSERT_NE(context().mouse, nullptr);
  const auto original_keyboard_id = context().keyboard->device_id();
  const auto original_mouse_id = context().mouse->device_id();
  const auto active_devices = runtime().active_device_count();

  input::refresh_virtual_input();

  ASSERT_NE(context().keyboard, nullptr);
  ASSERT_NE(context().mouse, nullptr);
  EXPECT_NE(context().keyboard->device_id(), original_keyboard_id);
  EXPECT_NE(context().mouse->device_id(), original_mouse_id);
  EXPECT_EQ(runtime().active_device_count(), active_devices);
}
