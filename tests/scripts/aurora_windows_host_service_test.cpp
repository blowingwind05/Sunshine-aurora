/**
 * @file tests/scripts/aurora_windows_host_service_test.cpp
 * @brief Offline regression for the service runtime boundary and capture refusal.
 *
 * Compile on Windows with AURORA_SUNSHINE_HOST, the first-party header on the
 * include path, and User32. The stubs exercise policy without opening a desktop.
 */
#include "src/platform/windows/aurora_capture_desktop.h"

#include <cstdio>
#include <cstdlib>

namespace {
  bool managed = false;  ///< Service mode requested by the runtime fixture.
  auto desktop = AuroraHostServiceDesktop::Denied;  ///< Current desktop observed by the runtime fixture.
  int desktop_queries = 0;  ///< Number of policy requests forwarded to the runtime.
}

/** @brief Stub the runtime's worker mode. */
bool auroraHostServiceMode() {
  return managed;
}

/** @brief Stub the runtime's dynamic desktop decision. */
AuroraHostServiceDesktop auroraHostServiceDesktop() {
  ++desktop_queries;
  return desktop;
}

/** @brief Verify service admission, desktop generation changes and fail-closed capture. */
int main() {
  using namespace aurora::host_service;
  using namespace std::chrono_literals;
  using Desktop = AuroraHostServiceDesktop;

  if (!desktop_allowed() || desktop_generation() || desktop_queries != 0) return EXIT_FAILURE;

  managed = true;
  desktop = Desktop::Ordinary;
  const auto ordinary = desktop_generation();
  if (!ordinary || !desktop_allowed() || !ordinary_desktop_allowed() || !same_desktop(ordinary, desktop_generation()))
    return EXIT_FAILURE;

  desktop = Desktop::Locked;
  const auto locked = desktop_generation();
  if (!locked || ordinary_desktop_allowed() || same_desktop(ordinary, locked) ||
      !same_desktop(locked, desktop_generation())) {
    std::fputs("The first locked observation must retire the ordinary desktop generation.\n", stderr);
    return EXIT_FAILURE;
  }

  desktop = Desktop::Ordinary;
  const auto unlocked = desktop_generation();
  if (!unlocked || !ordinary_desktop_allowed() || same_desktop(locked, unlocked) ||
      same_desktop(ordinary, unlocked)) {
    std::fputs("Unlock must retire the locked desktop generation without reviving the original one.\n", stderr);
    return EXIT_FAILURE;
  }

  desktop = Desktop::Denied;
  const auto previous_queries = desktop_queries;
  bool capture_attempted = false;
  const auto result = platf::capture_desktop::on_input_desktop([&] {
    capture_attempted = true;
    return S_OK;
  });
  if (result != E_ACCESSDENIED || capture_attempted || desktop_queries != previous_queries + 1) return EXIT_FAILURE;

  desktop = Desktop::Ordinary;
  const auto after_guard_denial = desktop_generation();
  if (!after_guard_denial || same_desktop(unlocked, after_guard_denial)) return EXIT_FAILURE;

  desktop = Desktop::Denied;
  const auto denied = desktop_generation();
  if (denied || same_desktop(after_guard_denial, denied) || same_desktop(denied, denied) || desktop_generation()) {
    return EXIT_FAILURE;
  }

  desktop = Desktop::Ordinary;
  const auto recovered = desktop_generation();
  if (!recovered || same_desktop(after_guard_denial, recovered)) return EXIT_FAILURE;
  desktop_access.invalidate_capture();
  const auto after_capture_loss = desktop_generation();
  if (!after_capture_loss || same_desktop(recovered, after_capture_loss)) return EXIT_FAILURE;

  std::optional<std::chrono::steady_clock::time_point> since;
  const auto now = std::chrono::steady_clock::now();
  if (first_frame_expired(since, false, now) || first_frame_expired(since, false, now + 29s)) return EXIT_FAILURE;
  if (!first_frame_expired(since, false, now + 30s)) return EXIT_FAILURE;
  if (first_frame_expired(since, true, now + 30s) || since) return EXIT_FAILURE;
  desktop = Desktop::Denied;
  if (desktop_generation() || first_frame_expired(since, true, now + 90s) || since) return EXIT_FAILURE;
  return EXIT_SUCCESS;
}
