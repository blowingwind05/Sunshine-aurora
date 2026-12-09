/**
 * @file tests/unit/test_aurora_service_wgc_ipc.cpp
 * @brief Tests for the Aurora service WGC channel, access rules, and shared state.
 */

#include <iterator>

#include <gtest/gtest.h>

#include "src/platform/windows/aurora_service_wgc_ipc.h"

namespace {
  namespace ipc = aurora::service_wgc_ipc;
  using ipc::host_object;

  constexpr std::string_view channel = "0123456789abcdef0123456789abcdef";  ///< Valid channel with every hexadecimal digit.
  constexpr std::wstring_view owner_sid = L"S-1-5-21-123-456-789-1001";  ///< Example console user's account SID.

  /** @brief Reject inputs that could alter a kernel object name or the worker command line. */
  TEST(AuroraServiceWgcIpc, ValidatesExactLowercaseChannelId) {
    EXPECT_TRUE(ipc::is_valid_channel_id(channel));
    EXPECT_FALSE(ipc::is_valid_channel_id({}));
    EXPECT_FALSE(ipc::is_valid_channel_id(channel.substr(1)));
    EXPECT_FALSE(ipc::is_valid_channel_id(std::string(channel) + "0"));
    for (const char invalid : {'A', 'g', '/', '\\', '.', ' ', '\0'}) {
      auto candidate = std::string(channel);
      candidate[15] = invalid;
      EXPECT_FALSE(ipc::is_valid_channel_id(candidate));
    }
  }

  /** @brief Verify the exact session-local names and reject invalid channels and slot indexes. */
  TEST(AuroraServiceWgcIpc, BuildsSessionLocalObjectNames) {
    const std::wstring prefix = L"Local\\Aurora.ServiceWgc.0123456789abcdef0123456789abcdef.";
    EXPECT_EQ(ipc::object_name(channel, host_object::shared_memory), prefix + L"shm");
    EXPECT_EQ(ipc::object_name(channel, host_object::ready), prefix + L"ready");
    EXPECT_EQ(ipc::object_name(channel, host_object::frame), prefix + L"frame");
    EXPECT_EQ(ipc::object_name(channel, host_object::stop), prefix + L"stop");
    EXPECT_EQ(ipc::slot_name(channel, 0), prefix + L"slot0");
    EXPECT_EQ(ipc::slot_name(channel, 1), prefix + L"slot1");
    EXPECT_TRUE(ipc::object_name("bad", host_object::shared_memory).empty());
    EXPECT_TRUE(ipc::object_name(channel, static_cast<host_object>(-1)).empty());
    EXPECT_TRUE(ipc::slot_name("bad", 0).empty());
    EXPECT_TRUE(ipc::slot_name(channel, ipc::kSlotCount).empty());
    EXPECT_LT(ipc::slot_name(channel, 1).size(), std::extent_v<decltype(ipc::SharedSlot::texture_name)>);
  }

  /** @brief Check the least required worker permissions for every host-owned object. */
  TEST(AuroraServiceWgcIpc, BuildsHostSecurityDescriptors) {
    const std::wstring prefix = L"O:SYD:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;";
    const auto suffix = L";;;" + std::wstring(owner_sid) + L")";
    EXPECT_EQ(ipc::host_sddl(host_object::shared_memory, owner_sid), prefix + L"0x00000006" + suffix);
    EXPECT_EQ(ipc::host_sddl(host_object::ready, owner_sid), prefix + L"0x00100002" + suffix);
    EXPECT_EQ(ipc::host_sddl(host_object::frame, owner_sid), prefix + L"0x00100002" + suffix);
    EXPECT_EQ(ipc::host_sddl(host_object::stop, owner_sid), prefix + L"0x00100000" + suffix);
    EXPECT_TRUE(ipc::host_sddl(static_cast<host_object>(-1), owner_sid).empty());
  }

  /** @brief Verify both peers can open a texture created under the worker's ownership. */
  TEST(AuroraServiceWgcIpc, BuildsWorkerTextureSecurityDescriptor) {
    const auto sddl = ipc::worker_texture_sddl(owner_sid);
    EXPECT_EQ(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;S-1-5-21-123-456-789-1001)");
    EXPECT_EQ(sddl.find(L"O:SY"), std::wstring::npos);
  }

  /** @brief Reject invalid or injectable SID text before interpolating it into a DACL. */
  TEST(AuroraServiceWgcIpc, RejectsInvalidAccountSids) {
    EXPECT_TRUE(ipc::is_valid_account_sid(owner_sid));
    EXPECT_TRUE(ipc::is_valid_account_sid(L"s-1-281474976710655-4294967295"));
    EXPECT_TRUE(ipc::is_valid_account_sid(L"S-1-5-1-2-3-4-5-6-7-8-9-10-11-12-13-14-15"));
    for (const auto invalid : {
           L"",
           L"BA",
           L"S-2-5-21",
           L"S-1-5",
           L"S-1--21",
           L"S-1-5-",
           L"S-1-5--21",
           L"S-1-5-4294967296",
           L"S-1-281474976710656-0",
           L"S-1-5-1-2-3-4-5-6-7-8-9-10-11-12-13-14-15-16",
           L"S-1-5-21)(A;;GA;;;WD"
         }) {
      SCOPED_TRACE(testing::PrintToString(std::wstring_view {invalid}));
      EXPECT_FALSE(ipc::is_valid_account_sid(invalid));
      EXPECT_TRUE(ipc::host_sddl(host_object::shared_memory, invalid).empty());
      EXPECT_TRUE(ipc::worker_texture_sddl(invalid).empty());
    }
  }

  /** @brief Verify the zero-initialized ABI and that publication can wrap through both ring slots. */
  TEST(AuroraServiceWgcIpc, SharesLockFreeDoubleBufferedFrameState) {
    ipc::SharedState state {};
    EXPECT_LE(sizeof(state), 4096u);
    EXPECT_EQ(ipc::kProtocolVersion, 2u);
    ASSERT_EQ(std::size(state.slots), 2u);
    EXPECT_TRUE(state.latest_slot.is_lock_free());
    EXPECT_TRUE(state.latest_seq.is_lock_free());
    EXPECT_TRUE(state.slots[0].qpc_timestamp.is_lock_free());
    EXPECT_EQ(state.worker_failed.load(), 0u);
    EXPECT_EQ(state.latest_seq.load(), 0u);
    EXPECT_EQ(state.slots[0].seq.load(), 0u);
    EXPECT_EQ(state.slots[1].seq.load(), 0u);

    auto slot = ipc::kSlotCount - 1;
    for (std::uint64_t seq = 1; seq <= 3; ++seq) {
      slot = ipc::next_slot(slot);
      EXPECT_EQ(slot, (seq - 1) % 2);
      const auto timestamp = static_cast<std::int64_t>(10000 * seq);
      auto &published = state.slots[slot];
      published.qpc_timestamp.store(timestamp, std::memory_order_relaxed);
      published.seq.store(seq, std::memory_order_release);
      state.latest_slot.store(static_cast<std::uint32_t>(slot), std::memory_order_release);
      state.latest_seq.store(seq, std::memory_order_release);

      EXPECT_EQ(state.latest_seq.load(std::memory_order_acquire), seq);
      const auto &latest = state.slots[state.latest_slot.load(std::memory_order_acquire)];
      EXPECT_EQ(latest.seq.load(std::memory_order_acquire), seq);
      EXPECT_EQ(latest.qpc_timestamp.load(std::memory_order_relaxed), timestamp);
    }
    EXPECT_EQ(state.slots[0].seq.load(), 3u);
    EXPECT_EQ(state.slots[1].seq.load(), 2u);
  }

  /** @brief Keep curtain visibility independent of WGC composition and gate it on cursor exclusion. */
  TEST(AuroraServiceWgcIpc, HidesPhysicalCursorOnlyForCursorlessCapture) {
    ipc::SharedState state {};
    EXPECT_TRUE(state.hide_physical_cursor.is_lock_free());
    EXPECT_EQ(state.hide_physical_cursor.load(), 0u);
    EXPECT_FALSE(ipc::physical_cursor_hide_requested(state));
    state.hide_physical_cursor.store(1);
    EXPECT_FALSE(ipc::physical_cursor_hide_requested(state));
    state.exclude_cursor = 1;
    EXPECT_TRUE(ipc::physical_cursor_hide_requested(state));
    state.cursor_visible.store(1);
    EXPECT_TRUE(ipc::physical_cursor_hide_requested(state));
    state.hide_physical_cursor.store(0);
    EXPECT_FALSE(ipc::physical_cursor_hide_requested(state));
  }
}  // namespace
