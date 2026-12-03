/**
 * @file tests/scripts/aurora_windows_capture_desktop_test.cpp
 * @brief Regression for running capture initialization during a desktop transition.
 */
#include "src/platform/windows/aurora_capture_desktop.h"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace {
  /** @brief Fail on a missing Win32 fixture or a desktop binding regression. */
  void require(bool condition, const char *message) {
    if (!condition) {
      std::fprintf(stderr, "%s (Win32 %lu)\n", message, GetLastError());
      std::exit(1);
    }
  }

  /** @brief Read the desktop currently associated with the executing thread. */
  std::wstring thread_desktop_name() {
    wchar_t name[256] {};
    require(GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME,
      name, sizeof(name), nullptr), "read current desktop");
    return name;
  }
}

int main() {
  using namespace platf::capture_desktop;
  const auto original = thread_desktop_name();
  const auto caller = GetCurrentThreadId();
  const auto fixture_name = L"AuroraCaptureBinding-" + std::to_wstring(GetCurrentProcessId());
  const auto other = CreateDesktopW(fixture_name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
  require(other, "create private desktop");

  const auto message_window = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0,
    HWND_MESSAGE, nullptr, nullptr, nullptr);
  require(message_window, "create a message-only window on the original desktop");
  require(!SetThreadDesktop(other) && GetLastError() == ERROR_BUSY, "reproduce the original failure");

  bool used_caller = false;
  const HRESULT current_status = on_desktop(GetThreadDesktop(caller), [&] {
    used_caller = GetCurrentThreadId() == caller;
    return S_OK;
  });
  require(current_status == S_OK && used_caller, "same-desktop initialization should use the caller");

  bool used_fresh_thread = false;
  const HRESULT alternate_status = on_desktop(other, [&] {
    used_fresh_thread = GetCurrentThreadId() != caller && thread_desktop_name() == fixture_name;
    return DXGI_ERROR_UNSUPPORTED;
  });
  require(alternate_status == DXGI_ERROR_UNSUPPORTED && used_fresh_thread,
    "initialize on a fresh thread and propagate the DXGI HRESULT");
  require(thread_desktop_name() == original, "leave the calling thread on its original desktop");

  bool ran = false;
  const HRESULT rejected = on_desktop(nullptr, [&] {
    ran = true;
    return S_OK;
  });
  require(rejected == E_INVALIDARG && !ran, "reject a missing desktop before capture");
  require(DestroyWindow(message_window), "destroy the isolated message window");
  require(CloseDesktop(other), "release private desktop after worker completion");
  std::puts("Windows capture desktop binding checks passed.");
}
