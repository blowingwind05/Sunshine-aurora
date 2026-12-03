/**
 * @file tests/scripts/aurora_windows_audio_mute_test.cpp
 * @brief Verify endpoint mute ownership and restore without opening Windows audio devices.
 */
#include <cstdlib>
#include <iostream>
#include <optional>

#include "src/platform/windows/aurora_output_mute.h"

int main() {
  std::map<std::wstring, bool> hardware {{L"speakers", false}, {L"headphones", true}};
  const auto read = [&](const auto &id) -> std::optional<bool> { return hardware.at(id); };
  auto rejected = false;
  const auto write = [&](const auto &id, bool value) {
    if (rejected && id == L"headphones" && value) return false;
    hardware.at(id) = value;
    return true;
  };
  const auto require = [](bool success, const char *test) {
    if (success) return;
    std::cerr << test << '\n';
    std::exit(EXIT_FAILURE);
  };
  audio::detail::windows_mute_lease lease;
  const audio::detail::windows_mute_lease::output_ids both {L"speakers", L"headphones"};
  require(lease.apply(both, true, read, write) && hardware[L"speakers"], "Mute current endpoints");
  require(lease.release_except({}, read, write) && !hardware[L"speakers"] && hardware[L"headphones"],
    "Restore owned mute while preserving an existing mute");

  require(lease.apply(both, false, read, write) && !hardware[L"headphones"], "Explicit unmute");
  require(lease.release_except({}, read, write) && hardware[L"headphones"], "Restore the originally muted endpoint");

  hardware[L"headphones"] = false;
  rejected = true;
  require(!lease.apply(both, true, read, write) && !hardware[L"speakers"] && !hardware[L"headphones"],
    "Roll back if one output rejects the mute");

  rejected = false;
  require(lease.apply(both, true, read, write), "Apply mute after a transient failure");
  require(lease.release_except({L"headphones"}, read, write) && !hardware[L"speakers"] && hardware[L"headphones"],
    "Restore the old output after Windows changes its default");
  hardware[L"headphones"] = false;
  require(lease.release_except({}, read, write) && !hardware[L"headphones"], "Preserve a local change to the mute state");

  require(lease.apply({L"speakers"}, true, read, write), "Mute the active output");
  require(lease.release_except({L"speakers"}, read, write) && hardware[L"speakers"], "Keep mute when requested");
  std::cout << "Windows output mute tests passed\n";
}
