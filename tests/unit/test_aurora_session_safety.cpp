/**
 * @file tests/unit/test_aurora_session_safety.cpp
 * @brief Verify Aurora's authenticated session settings and transport handoff.
 */
#if defined(AURORA_SUNSHINE_HOST) && (defined(_WIN32) || defined(__APPLE__))

  #include <gtest/gtest.h>

  #include "src/aurora_session_safety.h"

namespace {
  namespace safety = aurora::session_safety;
  constexpr std::string_view owner = "fixture-client-certificate";
  constexpr std::string_view id = "ab000000000000000000000000000000";

  TEST(AuroraSessionSafety, RejectsMalformedRequests) {
    EXPECT_FALSE(safety::parse("session=bad&action=status", true));
    EXPECT_FALSE(safety::parse("session=AB000000000000000000000000000000&action=status", true));
    EXPECT_FALSE(safety::parse("session=ab000000000000000000000000000000&action=status", false));
    EXPECT_FALSE(safety::parse("session=ab000000000000000000000000000000&action=finish&extra=1", true));
    auto request = safety::parse("session=ab000000000000000000000000000000&action=mute-off", true);
    ASSERT_TRUE(request);
    EXPECT_EQ(request->id, id);
    EXPECT_EQ(request->action, safety::action_t::mute_off);
    EXPECT_FALSE(safety::parse("session=ab000000000000000000000000000000&action=gain-00", true));
    EXPECT_FALSE(safety::parse("session=ab000000000000000000000000000000&action=gain-101", true));
    EXPECT_FALSE(safety::parse("session=ab000000000000000000000000000000&action=gain-32&extra=1", true));
    auto gain = safety::parse("session=ab000000000000000000000000000000&action=gain-32", true);
    ASSERT_TRUE(gain);
    EXPECT_EQ(gain->action, safety::action_t::gain_set);
    EXPECT_EQ(gain->gain, 32u);
  }

  TEST(AuroraSessionSafety, KeepsConfirmedPolicyThroughSameClientResume) {
    safety::sessions_t registry;
    const auto state = registry.attach(owner, id, false);
    ASSERT_TRUE(state);
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::status}).substr(0, 9), "starting ");
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::gain_status}), "gain 100");
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::gain_set, 10}), "unavailable");
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::lock_on}), "unavailable");
    EXPECT_EQ(registry.command("other-client", {id, safety::action_t::status}), "unavailable");
    EXPECT_EQ(registry.command(owner, {"cd000000000000000000000000000000", safety::action_t::gain_status}), "unavailable");
    state->streaming.store(true);
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::status}).substr(0, 9), "starting ");
    state->audio->initialized.store(true);
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::status}).substr(0, 3), "ok ");
    EXPECT_EQ(registry.command("other-client", {id, safety::action_t::finish}), "unavailable");
    EXPECT_EQ(registry.command(owner, {"cd000000000000000000000000000000", safety::action_t::finish}), "unavailable");
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::gain_status}), "gain 100");
    EXPECT_EQ(registry.command("other-client", {id, safety::action_t::gain_set, 5}), "unavailable");
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::gain_set, 32}), "gain 32");

    // Record test policy without changing the machine's actual outputs.
    state->restore_audio = false;
    const auto abandoned = registry.detach(state);
    ASSERT_TRUE(abandoned);
    auto resumed = registry.attach(owner, id, true);
    ASSERT_EQ(resumed, state);
    EXPECT_FALSE(resumed->restore_audio);
    EXPECT_FALSE(resumed->audio->requested_muted.load());

    registry.expire(*abandoned);
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::gain_status}), "gain 32");
    state->streaming.store(true);
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::status}).substr(0, 9), "starting ");
    state->audio->initialized.store(true);
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::lock_off}).substr(0, 3), "ok ");
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::restore_on}).substr(0, 3), "ok ");
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::finish}).substr(0, 3), "ok ");
    EXPECT_FALSE(registry.detach(resumed));
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::status}), "unavailable");
  }

  TEST(AuroraSessionSafety, ProtectedStreamSharesGainButCannotChangeDesktopOrOutputs) {
    safety::sessions_t registry;
    auto session = registry.attach(owner, id, true, false);
    ASSERT_TRUE(session);
    EXPECT_FALSE(session->audio->requested_muted.load());
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::gain_set, 40}), "unavailable");
    session->streaming.store(true);
    session->audio->initialized.store(true);
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::status}), "ok 0 1 0 0 0 0");
    EXPECT_EQ(registry.command("other-client", {id, safety::action_t::gain_set, 40}), "unavailable");
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::gain_set, 40}), "gain 40");
    EXPECT_EQ(session->audio->capture_gain.load(), 40u);
    for (const auto action : {safety::action_t::mute_on, safety::action_t::mute_off,
                              safety::action_t::restore_on, safety::action_t::restore_off,
                              safety::action_t::lock_on, safety::action_t::lock_off}) {
      EXPECT_EQ(registry.command(owner, {id, action}), "unsupported");
    }
    ASSERT_TRUE(registry.detach(session));
    ASSERT_EQ(registry.attach(owner, id, false, false), session);
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::gain_status}), "gain 40");
  }

  TEST(AuroraSessionSafety, LiveAndLegacyStreamsCannotShareHostControls) {
    safety::sessions_t registry;
    auto active = registry.attach(owner, id, false);
    ASSERT_TRUE(active);
    active->streaming.store(true);
    EXPECT_FALSE(registry.attach({}, {}, false));
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::finish}), "unavailable");
    EXPECT_FALSE(registry.detach({}));

    EXPECT_TRUE(registry.detach(active));
    EXPECT_FALSE(registry.attach({}, {}, false));
    EXPECT_EQ(registry.command(owner, {id, safety::action_t::status}), "unavailable");
    EXPECT_FALSE(registry.detach({}));
  }
}  // namespace
#endif
