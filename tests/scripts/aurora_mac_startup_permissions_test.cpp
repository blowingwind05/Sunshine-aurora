/**
 * @file tests/scripts/aurora_mac_startup_permissions_test.cpp
 * @brief Verify startup permission requests with stand-ins for the macOS permission APIs.
 */

#include <ApplicationServices/ApplicationServices.h>

#include <iostream>
#include <string>

#include "src/platform/common.h"
#include "src/platform/macos/misc.h"

namespace {
  bool accessibility_granted {};
  bool screen_capture_granted {};
  std::string requests;
}  // namespace

/// @brief Report the accessibility status for the current test case.
Boolean AXIsProcessTrusted() {
  return accessibility_granted;
}

/// @brief Record whether startup requested the accessibility prompt.
Boolean AXIsProcessTrustedWithOptions(CFDictionaryRef options) {
  requests += CFDictionaryGetValue(options, kAXTrustedCheckOptionPrompt) == kCFBooleanTrue ? 'A' : '?';
  return accessibility_granted;
}

/// @brief Report the screen capture status for the current test case.
bool CGPreflightScreenCaptureAccess() {
  return screen_capture_granted;
}

/// @brief Record the screen capture request.
bool CGRequestScreenCaptureAccess() {
  requests += 'S';
  return screen_capture_granted;
}

/// @brief Exercise every combination of grants without triggering system dialogs.
int main() {
  for (const bool screen : {false, true}) {
    for (const bool accessibility : {false, true}) {
      screen_capture_granted = screen;
      accessibility_granted = accessibility;
      requests.clear();

      const auto platform = platf::init();
      const std::string expected = std::string(accessibility ? "" : "A") + (screen ? "" : "S");
      if (requests != expected || static_cast<bool>(platform) != screen) {
        std::cerr << "Expected permission requests '" << expected << "', got '" << requests << "'\n";
        return 1;
      }
      const bool awaiting_accessibility = !screen && !accessibility;
      if (platf::poll_startup_screen_capture_permission() != awaiting_accessibility || requests != expected) {
        std::cerr << "Retried screen capture before the accessibility grant\n";
        return 1;
      }
      accessibility_granted = true;
      const auto after_grant = awaiting_accessibility ? expected + "S" : expected;
      if (platf::poll_startup_screen_capture_permission() || requests != after_grant ||
          platf::poll_startup_screen_capture_permission() || requests != after_grant) {
        std::cerr << "Expected exactly one follow-up request after the accessibility grant\n";
        return 1;
      }
    }
  }

  accessibility_granted = false;
  screen_capture_granted = false;
  requests.clear();
  const auto platform = platf::init();
  accessibility_granted = true;
  screen_capture_granted = true;
  if (platform || platf::poll_startup_screen_capture_permission() || requests != "AS") {
    std::cerr << "Retried screen capture even though both permissions had been granted\n";
    return 1;
  }
}
