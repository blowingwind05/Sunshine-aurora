/**
 * @file tests/scripts/aurora_windows_host_service_test.cpp
 * @brief Offline regression for the service runtime boundary and capture refusal.
 *
 * Compile on Windows with AURORA_SUNSHINE_HOST, the first-party header on the
 * include path, and User32. The stubs exercise policy without opening a desktop.
 */
#include "src/platform/windows/aurora_capture_desktop.h"

#include <cstdlib>

namespace {
  bool managed = false;  ///< Service mode requested by the runtime fixture.
  bool allowed = false;  ///< Current desktop allowed by the runtime fixture.
  int desktop_queries = 0;  ///< Number of policy requests forwarded to the runtime.
}

/** @brief Stub the runtime's worker mode. */
bool auroraHostServiceMode() {
  return managed;
}

/** @brief Stub the runtime's dynamic desktop decision. */
bool auroraHostServiceDesktopAllowed() {
  ++desktop_queries;
  return allowed;
}

/** @brief Verify user-mode bypass, allowed service desktop, and fail-closed capture. */
int main() {
  using aurora::host_service::desktop_allowed;
  if (!desktop_allowed() || desktop_queries != 0) return EXIT_FAILURE;

  managed = true;
  allowed = true;
  if (!desktop_allowed() || desktop_queries != 1) return EXIT_FAILURE;

  allowed = false;
  bool capture_attempted = false;
  const auto result = platf::capture_desktop::on_input_desktop([&] {
    capture_attempted = true;
    return S_OK;
  });
  if (result != E_ACCESSDENIED || capture_attempted || desktop_queries != 2) return EXIT_FAILURE;

  using namespace aurora::host_service;
  using namespace std::chrono_literals;
  desktop_access_t access;
  allowed = true;
  const auto initial = access.observe(desktop_allowed);
  if (!same_desktop(initial, access.observe(desktop_allowed))) return EXIT_FAILURE;
  allowed = false;
  if (access.observe(desktop_allowed) || access.observe(desktop_allowed)) return EXIT_FAILURE;
  allowed = true;
  const auto locked = access.observe(desktop_allowed);
  if (!locked || same_desktop(initial, locked)) return EXIT_FAILURE;
  access.invalidate_capture();
  const auto unlocked = access.observe(desktop_allowed);
  if (!unlocked || same_desktop(locked, unlocked)) return EXIT_FAILURE;

  std::optional<std::chrono::steady_clock::time_point> since;
  const auto now = std::chrono::steady_clock::now();
  if (recovery_expired(since, false, now) || recovery_expired(since, false, now + 29s)) return EXIT_FAILURE;
  if (!recovery_expired(since, false, now + 30s)) return EXIT_FAILURE;
  if (recovery_expired(since, true, now + 30s) || since) return EXIT_FAILURE;
  if (recovery_expired(since, false, now + 31s) || since != now + 31s) return EXIT_FAILURE;
  return EXIT_SUCCESS;
}
