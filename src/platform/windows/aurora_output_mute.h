/**
 * @file src/platform/windows/aurora_output_mute.h
 * @brief Track and restore mute changes owned by a remote control session.
 */
#pragma once

#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace audio::detail {
  /** @brief A session's changes to individually identified Windows output devices. */
  class windows_mute_lease {
  public:
    using output_ids = std::vector<std::wstring>;  ///< Unique render endpoint identifiers.

    /**
     * @brief Apply one mute state to the requested output devices.
     * @param outputs Render endpoint identifiers.
     * @param muted Desired endpoint mute.
     * @param read Read the current mute bit, or return no value on failure.
     * @param write Write and verify one endpoint mute bit.
     * @return Whether every output reached the requested mute state.
     */
    template<class Read, class Write>
    bool apply(const output_ids &outputs, bool muted, Read read, Write write) {
      if (outputs.empty()) return false;
      std::vector<change> changes;
      for (const auto &output : outputs) {
        const auto before = read(output);
        if (!before) return false;
        if (*before != muted) changes.push_back({output, *before});
      }

      for (std::size_t i = 0; i < changes.size(); ++i) {
        if (write(changes[i].output, muted)) continue;
        // A driver can change the bit and still fail read-back. Roll back this
        // endpoint too, and keep ownership when rollback cannot be confirmed.
        for (auto rollback = i + 1; rollback > 0; --rollback) {
          const auto &entry = changes[rollback - 1];
          if (!write(entry.output, entry.before)) remember(entry, muted);
        }
        return false;
      }
      for (const auto &entry : changes) remember(entry, muted);
      return true;
    }

    /**
     * @brief Release changes outside the specified outputs.
     * @param keep Outputs whose mute state should remain under the session's control.
     * @param read Read the current mute bit, or return no value on failure.
     * @param write Write and verify one endpoint mute bit.
     * @return Whether every released output was restored or already changed externally.
     */
    template<class Read, class Write>
    bool release_except(const output_ids &keep, Read read, Write write) {
      bool restored = true;
      for (auto it = owned.begin(); it != owned.end();) {
        if (std::ranges::find(keep, it->first) != keep.end()) {
          ++it;
          continue;
        }
        const auto current = read(it->first);
        if (current && (*current != it->second.applied || write(it->first, it->second.original))) {
          it = owned.erase(it);
        } else {
          restored = false;
          ++it;
        }
      }
      return restored;
    }

  private:
    struct change {
      std::wstring output;
      bool before;
    };
    struct ownership {
      bool original;
      bool applied;
    };

    /** @brief Remember the value before the session took ownership. */
    void remember(const change &entry, bool muted) {
      auto it = owned.find(entry.output);
      if (it == owned.end() || it->second.applied != entry.before) {
        it = owned.insert_or_assign(entry.output, ownership {entry.before, muted}).first;
      } else {
        it->second.applied = muted;
      }
      if (it->second.original == muted) owned.erase(it);
    }

    std::map<std::wstring, ownership> owned;
  };
}
