/**
 * @file tests/scripts/aurora_windows_service_privacy_test.cpp
 * @brief Exercise ordinary-desktop admission and capture fallback without opening a desktop.
 */
#include "src/platform/windows/display_wgc.h"

#include <cstdio>
#include <cstdlib>

namespace {
  using desktop_kind = aurora::host_service::desktop_kind;
  auto desktop = desktop_kind::Denied;  ///< Desktop currently admitted by the test runtime.
  bool service = true;  ///< Whether the test runtime is a service worker.

  /** @brief Fail with the scenario name. */
  void require(bool condition, const char *scenario) {
    if (!condition) {
      std::fprintf(stderr, "%s\n", scenario);
      std::exit(EXIT_FAILURE);
    }
  }

  /** @brief A lock, secure prompt, or capture loss must retire the previous WGC generation. */
  void check_admission() {
    using aurora::host_service::desktop_access;
    using aurora::host_service::desktop_generation;
    using aurora::host_service::same_desktop;
    using platf::dxgi::service_wgc_generation;

    service = false;
    desktop = desktop_kind::Ordinary;
    require(!service_wgc_generation(), "ordinary application uses its original WGC route");
    service = true;
    const auto unlocked = service_wgc_generation();
    require(same_desktop(unlocked, desktop_generation()), "ordinary WGC uses the common service generation");

    desktop = desktop_kind::Locked;
    require(!service_wgc_generation(), "lock screen cannot open or consume WGC");
    const auto locked = desktop_generation();
    require(locked && !same_desktop(unlocked, locked), "DDA retains independent admission for a real lock");
    desktop = desktop_kind::Ordinary;
    const auto restored = service_wgc_generation();
    require(restored && restored != unlocked && restored != locked, "unlock cannot reuse an earlier WGC generation");

    desktop_access.invalidate_capture();
    require(!same_desktop(restored, service_wgc_generation()), "failed capture cannot reuse its queued pixels");
    desktop = desktop_kind::Denied;
    require(!service_wgc_generation() && !desktop_generation(), "unapproved desktop cannot capture");
    desktop = desktop_kind::Ordinary;
    require(!same_desktop(restored, service_wgc_generation()), "return from a prompt cannot revive the old WGC generation");
  }

  /** @brief A backend failure belongs to a capture attempt, including its handoff to DDA. */
  void check_wgc_retry() {
    using aurora::host_service::desktop_access;
    using aurora::host_service::desktop_generation;
    using platf::dxgi::service_wgc_generation;

    const auto probe = service_wgc_generation();
    desktop_access.defer_wgc(probe, false);
    require(probe && !service_wgc_generation() && desktop_generation() == probe, "failed probe leaves DDA admitted");
    desktop_access.begin_capture_session();
    const auto stream = service_wgc_generation();
    require(stream && stream != probe, "first stream retries after a startup probe failure");
    desktop_access.defer_wgc(probe, true);
    require(service_wgc_generation() == stream, "late failure cannot retire a fresh stream");

    desktop_access.defer_wgc(stream, true);
    desktop_access.invalidate_capture();
    require(!service_wgc_generation() && desktop_generation(), "failed live WGC hands the next acquisition to DDA");
    desktop_access.invalidate_capture();
    require(service_wgc_generation(), "a subsequent capture reinitialization can try WGC again");

    desktop_access.defer_wgc(service_wgc_generation(), true);
    desktop = desktop_kind::Locked;
    require(desktop_generation() && !service_wgc_generation(), "lock allows DDA only");
    desktop = desktop_kind::Ordinary;
    require(service_wgc_generation(), "unlock immediately retries WGC after a live failure");
  }
}

/** @brief Stub the runtime mode without starting a host. */
bool auroraHostServiceMode() {
  return service;
}

/** @brief Stub desktop admission without inspecting the production session. */
AuroraHostServiceDesktop auroraHostServiceDesktop() {
  return desktop;
}

int main() {
  check_admission();
  check_wgc_retry();
  std::puts("Service WGC admission and failure recovery checks passed.");
}
