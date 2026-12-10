/**
 * @file tests/unit/test_aurora_session_display_capture.cpp
 * @brief Regression tests for releasing a physical capture route before a display-off transition.
 */
#include "src/aurora_session_display_capture.h"

#include <gtest/gtest.h>

namespace {
  using namespace aurora::session_display;

  /** @brief Clear a confirmed physical selection while keeping its negotiated video mode. */
  TEST(AuroraSessionDisplayCapture, ClearsExactRouteAndKeepsConfirmedMode) {
    capture_target capture;
    capture.enable();
    capture.set_inventory_source(1);
    const display_mode mode {1920, 1080, 120};
    ASSERT_EQ(capture.submit(1, mode), submit_result::pending);
    const auto configured = capture.take_pending();
    ASSERT_TRUE(configured);
    ASSERT_TRUE(capture.begin(*configured));
    ASSERT_TRUE(capture.observe_source(1, false, nullptr, configured->generation));
    capture.video_sent(1, configured->generation, 10, true);
    ASSERT_TRUE(capture.presented(configured->generation, 10, [](display_id) {
      return true;
    }));

    ASSERT_EQ(capture.submit(2), submit_result::pending);
    const auto selected = capture.take_pending();
    ASSERT_TRUE(selected);
    ASSERT_TRUE(capture.begin(*selected));
    ASSERT_TRUE(capture.observe_source(2, false));
    capture.video_sent(2, selected->generation, 11, true);

    capture.clear_capture_override();

    const auto state = capture.snapshot();
    EXPECT_TRUE(state.enabled);
    EXPECT_EQ(state.active, 0);
    EXPECT_FALSE(state.pending);
    EXPECT_FALSE(state.first_frame);
    EXPECT_FALSE(capture.owns_override());
    EXPECT_EQ(capture.media_settings(), (std::pair {mode, configured->generation}));
    EXPECT_EQ(capture.viewport_generation(1), 0);
    EXPECT_FALSE(capture.video_allowed(1, configured->generation, true));
    EXPECT_FALSE(capture.video_allowed(2, selected->generation, true));
    EXPECT_FALSE(capture.presented(selected->generation, 11, [](display_id) {
      return true;
    }));

    capture.set_inventory_source(3);
    EXPECT_EQ(capture.snapshot().active, 3);
    EXPECT_TRUE(capture.video_allowed(3, 0, true));
    ASSERT_EQ(capture.submit(1), submit_result::pending);
    const auto next = capture.take_pending();
    ASSERT_TRUE(next);
    EXPECT_GT(next->generation, selected->generation);
  }

  /** @brief A pending encoder setup cannot overwrite the last confirmed mode after clearing its route. */
  TEST(AuroraSessionDisplayCapture, DiscardsUnconfirmedModeAndDeadline) {
    capture_target capture;
    capture.enable();
    capture.set_inventory_source(1);
    const display_mode pending_mode {1280, 720, 60};
    ASSERT_EQ(capture.submit(1, pending_mode), submit_result::pending);
    const auto pending = capture.take_pending();
    ASSERT_TRUE(pending);
    ASSERT_TRUE(capture.begin(*pending));
    EXPECT_EQ(capture.media_settings().first, pending_mode);

    capture.clear_capture_override();

    EXPECT_EQ(capture.media_settings().first, display_mode {});
    EXPECT_FALSE(capture.begin(*pending));
    EXPECT_FALSE(capture.expired(std::chrono::steady_clock::time_point::max()));
    EXPECT_FALSE(capture.snapshot().source_lost);
  }
}  // namespace
