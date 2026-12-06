/**
 * @file tests/scripts/aurora_mac_startup_permissions_test.cpp
 * @brief Verify that Aurora Host checks access without requesting permissions at startup.
 */

#include <ApplicationServices/ApplicationServices.h>

#include <cstdint>
#include <iostream>
#include <string>
#include <unistd.h>

#include "src/platform/aurora_session_safety.h"
#include "src/platform/common.h"

namespace {
  bool accessibility_granted {};
  bool screen_capture_granted {};
  bool post_event_granted {};
  bool on_console {true};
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

/// @brief Stub the permission for posting a shortcut without sending any events.
bool CGPreflightPostEventAccess() {
  return post_event_granted;
}

/// @brief Supply console-session state without reading or altering the real session.
CFDictionaryRef CGSessionCopyCurrentDictionary() {
  const auto uid = static_cast<std::int64_t>(geteuid());
  const auto number = CFNumberCreate(nullptr, kCFNumberSInt64Type, &uid);
  const void *keys[] = {kCGSessionOnConsoleKey, kCGSessionLoginDoneKey, kCGSessionUserIDKey};
  const void *values[] = {on_console ? kCFBooleanTrue : kCFBooleanFalse, kCFBooleanTrue, number};
  const auto session = CFDictionaryCreate(nullptr, keys, values, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFRelease(number);
  return session;
}

/// @brief Exercise every combination of grants without triggering system dialogs.
int main() {
  for (const bool screen : {false, true}) {
    for (const bool accessibility : {false, true}) {
      screen_capture_granted = screen;
      accessibility_granted = accessibility;
      requests.clear();

      const auto platform = platf::init();
      if (!requests.empty()) {
        std::cerr << "Aurora Host requested permissions during startup: " << requests << '\n';
        return 1;
      }
      if (static_cast<bool>(platform) != screen) {
        std::cerr << "Platform initialization must reflect screen capture access\n";
        return 1;
      }
    }
  }

  accessibility_granted = false;
  post_event_granted = true;
  if (!platf::aurora_safety::lock_available()) {
    std::cerr << "PostEvent is sufficient to lock the current user's console\n";
    return 1;
  }
  post_event_granted = false;
  if (platf::aurora_safety::lock_available()) {
    std::cerr << "Lock Screen requires PostEvent permission\n";
    return 1;
  }
  post_event_granted = true;
  on_console = false;
  if (platf::aurora_safety::lock_available()) {
    std::cerr << "Lock Screen requires the current user's active console\n";
    return 1;
  }
}
