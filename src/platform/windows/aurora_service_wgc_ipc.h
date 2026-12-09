/**
 * @file src/platform/windows/aurora_service_wgc_ipc.h
 * @brief Shared-memory and object naming contract for the Aurora service WGC worker.
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>

namespace aurora::service_wgc_ipc {
  constexpr std::uint32_t kProtocolVersion = 2;  ///< Version of the mapped state layout.
  constexpr std::size_t kSlotCount = 2;  ///< Number of shared textures in the ring.
  constexpr std::size_t kChannelHexLen = 32;  ///< Length of the randomly generated channel ID.

  /** @brief Named kernel objects created by the host. */
  enum class host_object {
    shared_memory,  ///< State mapping opened read/write by the worker.
    ready,  ///< Signals completion of worker initialization.
    frame,  ///< Signals frame publication or a capture failure.
    stop,  ///< Requests orderly worker shutdown.
  };

  /**
   * @brief Validate a channel ID before using it in an object name or command line.
   * @param channel Candidate channel ID.
   * @return Whether it consists of exactly 32 lowercase hexadecimal characters.
   */
  inline bool is_valid_channel_id(std::string_view channel) {
    return channel.size() == kChannelHexLen &&
           channel.find_first_not_of("0123456789abcdef") == std::string_view::npos;
  }

  /**
   * @brief Build a name in the session-local WGC namespace.
   * @param channel Validated channel ID.
   * @param suffix Object name component.
   * @return Full object name, or an empty string for an invalid channel.
   */
  inline std::wstring object_name(std::string_view channel, std::wstring_view suffix) {
    if (!is_valid_channel_id(channel)) {
      return {};
    }
    std::wstring name = L"Local\\Aurora.ServiceWgc.";
    name.append(channel.begin(), channel.end());
    name += L'.';
    name += suffix;
    return name;
  }

  /**
   * @brief Name one of the host-created objects.
   * @param channel Channel ID.
   * @param object Object to name.
   * @return Full object name, or an empty string on invalid input.
   */
  inline std::wstring object_name(std::string_view channel, host_object object) {
    switch (object) {
      case host_object::shared_memory:
        return object_name(channel, L"shm");
      case host_object::ready:
        return object_name(channel, L"ready");
      case host_object::frame:
        return object_name(channel, L"frame");
      case host_object::stop:
        return object_name(channel, L"stop");
    }
    return {};
  }

  /**
   * @brief Name one of the shared textures.
   * @param channel Channel ID.
   * @param slot Texture index in the ring.
   * @return Full texture name, or an empty string on invalid input.
   */
  inline std::wstring slot_name(std::string_view channel, std::size_t slot) {
    constexpr std::wstring_view suffixes[kSlotCount] {L"slot0", L"slot1"};
    return slot < kSlotCount ? object_name(channel, suffixes[slot]) : std::wstring {};
  }

  /**
   * @brief Advance to the next texture in the ring.
   * @param slot Current texture index.
   * @return Next texture index, wrapping back to zero after the last slot.
   */
  constexpr std::size_t next_slot(std::size_t slot) {
    return (slot + 1) % kSlotCount;
  }

  /**
   * @brief Validate a numeric account SID before interpolating it into SDDL.
   * @param sid SID string in decimal S-1-authority-subauthority form.
   * @return Whether the SID has a valid authority and one to fifteen valid subauthorities.
   */
  inline bool is_valid_account_sid(std::wstring_view sid) {
    if (!sid.starts_with(L"S-1-") && !sid.starts_with(L"s-1-")) {
      return false;
    }
    sid.remove_prefix(4);
    for (std::size_t component = 0; component <= 15; ++component) {
      const auto separator = sid.find(L'-');
      const auto part = sid.substr(0, separator);
      if (part.empty()) {
        return false;
      }
      const auto limit = component == 0 ? (std::uint64_t {1} << 48) - 1 : (std::numeric_limits<std::uint32_t>::max)();
      std::uint64_t value = 0;
      for (const auto ch : part) {
        if (ch < L'0' || ch > L'9') {
          return false;
        }
        const auto digit = static_cast<std::uint64_t>(ch - L'0');
        if (value > (limit - digit) / 10) {
          return false;
        }
        value = value * 10 + digit;
      }
      if (separator == std::wstring_view::npos) {
        return component != 0;
      }
      sid.remove_prefix(separator + 1);
    }
    return false;
  }

  /**
   * @brief Build the protected SYSTEM-owned DACL for one host-created object.
   * @param object Type of object to create.
   * @param owner_sid SID of the authenticated console user.
   * @return SDDL giving the user only the required access, or an empty string on invalid input.
   */
  inline std::wstring host_sddl(host_object object, std::wstring_view owner_sid) {
    if (!is_valid_account_sid(owner_sid)) {
      return {};
    }
    std::wstring_view rights;
    switch (object) {
      case host_object::shared_memory:
        rights = L"0x00000006";  // FILE_MAP_READ | FILE_MAP_WRITE
        break;
      case host_object::ready:
      case host_object::frame:
        rights = L"0x00100002";  // SYNCHRONIZE | EVENT_MODIFY_STATE
        break;
      case host_object::stop:
        rights = L"0x00100000";  // SYNCHRONIZE
        break;
    }
    if (rights.empty()) {
      return {};
    }
    std::wstring sddl = L"O:SYD:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;";
    sddl += rights;
    sddl += L";;;";
    sddl += owner_sid;
    sddl += L')';
    return sddl;
  }

  /**
   * @brief Build the protected DACL for a user-created DXGI shared handle.
   * @param user_sid SID of the worker's user.
   * @return SDDL allowing both peers to open the texture, or an empty string for an invalid SID.
   */
  inline std::wstring worker_texture_sddl(std::wstring_view user_sid) {
    if (!is_valid_account_sid(user_sid)) {
      return {};
    }
    std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;";
    sddl += user_sid;
    sddl += L')';
    return sddl;
  }

  /** @brief Texture identity and metadata for a single ring slot. */
  struct SharedSlot {
    std::atomic<std::uint64_t> seq;  ///< Last frame sequence written to this slot, or zero before its first frame.
    std::atomic<std::int64_t> qpc_timestamp;  ///< WGC SystemRelativeTime in 100 ns ticks.
    std::uint32_t width;  ///< Shared texture width in pixels.
    std::uint32_t height;  ///< Shared texture height in pixels.
    std::uint32_t format;  ///< Shared texture DXGI_FORMAT.
    wchar_t texture_name[96];  ///< NUL-terminated name of the NT shared texture.
  };

  /** @brief State mapped by the host and the console-user worker. */
  struct SharedState {
    std::uint32_t version;  ///< Protocol version set by the host.
    std::uint32_t host_pid;  ///< Process ID of the host whose lifetime bounds capture.
    std::uint32_t adapter_luid_low;  ///< Low half of the host adapter LUID.
    std::int32_t adapter_luid_high;  ///< High half of the host adapter LUID.
    std::int32_t monitor_left;  ///< Left edge of the monitor in physical screen coordinates.
    std::int32_t monitor_top;  ///< Top edge of the monitor in physical screen coordinates.
    std::int32_t monitor_right;  ///< Right edge of the monitor in physical screen coordinates.
    std::int32_t monitor_bottom;  ///< Bottom edge of the monitor in physical screen coordinates.
    wchar_t device_name[32];  ///< DXGI output name used to disambiguate matching monitor bounds.
    std::uint32_t requested_format;  ///< Desired DXGI_FORMAT set by the host.
    std::uint32_t exclude_cursor;  ///< Permanently exclude the cursor when set to one.
    std::atomic<std::uint32_t> cursor_visible;  ///< Host cursor preference when exclusion is disabled.
    std::atomic<std::uint32_t> hide_physical_cursor;  ///< Privacy curtain preference when exclusion is enabled.
    std::atomic<std::int32_t> init_hresult;  ///< Worker startup result, written before signaling ready.
    std::atomic<std::uint32_t> active_width;  ///< Width of initialized shared textures.
    std::atomic<std::uint32_t> active_height;  ///< Height of initialized shared textures.
    std::atomic<std::uint32_t> active_format;  ///< DXGI_FORMAT of initialized shared textures.
    std::atomic<std::uint32_t> latest_slot;  ///< Index of the most recently published slot.
    std::atomic<std::uint64_t> latest_seq;  ///< Most recently published sequence, or zero before publication.
    std::atomic<std::uint32_t> worker_failed;  ///< Zero on success, one to reinitialize, two for a fatal error.
    SharedSlot slots[kSlotCount];  ///< Shared textures and their sample metadata.
  };

  static_assert(std::is_standard_layout_v<SharedSlot> && std::is_trivially_copyable_v<SharedSlot>);
  static_assert(std::is_standard_layout_v<SharedState> && std::is_trivially_copyable_v<SharedState>);
  static_assert(std::atomic<std::uint64_t>::is_always_lock_free && std::atomic<std::int64_t>::is_always_lock_free);
  static_assert(std::atomic<std::uint32_t>::is_always_lock_free && std::atomic<std::int32_t>::is_always_lock_free);
  static_assert(sizeof(SharedState) <= 4096);

  /**
   * @brief Read the physical cursor request only for capture that permanently excludes the cursor.
   * @param state Shared state initialized by the host.
   * @return Whether the user-session worker should hide the physical cursor.
   */
  inline bool physical_cursor_hide_requested(const SharedState &state) {
    return state.exclude_cursor != 0 && state.hide_physical_cursor.load(std::memory_order_relaxed) != 0;
  }
}  // namespace aurora::service_wgc_ipc
