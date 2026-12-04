/**
 * @file src/platform/windows/aurora_capture_desktop.h
 * @brief Run DXGI initialization on the desktop selected for input.
 */
#pragma once

#include <future>
#include <memory>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>

#include <Windows.h>

#include "src/aurora_host_service.h"

namespace platf::capture_desktop {
  /** @brief Preserve a Win32 failure as an HRESULT. */
  inline HRESULT last_desktop_error() {
    const auto error = GetLastError();
    return error ? HRESULT_FROM_WIN32(error) : E_FAIL;
  }

  /**
   * @brief Run a synchronous capture operation while the requested desktop is bound.
   * @param desktop Desktop in the caller's window station. The caller owns the handle.
   * @param operation Initialization or enumeration operation, returning an HRESULT.
   * @return The operation status, or the status of a failed desktop query or bind.
   *
   * The normal desktop uses the caller. A different desktop requires a clean
   * thread because Windows refuses to rebind a thread with windows or hooks.
   * Join before releasing the desktop or resuming work with the DXGI objects.
   */
  template<class Operation>
  HRESULT on_desktop(HDESK desktop, Operation operation) {
    if (!desktop) return E_INVALIDARG;
    const auto current = GetThreadDesktop(GetCurrentThreadId());
    if (!current) return last_desktop_error();

    wchar_t current_name[256] {};
    wchar_t target_name[256] {};
    if (!GetUserObjectInformationW(current, UOI_NAME, current_name, sizeof(current_name), nullptr) ||
        !GetUserObjectInformationW(desktop, UOI_NAME, target_name, sizeof(target_name), nullptr)) {
      return last_desktop_error();
    }

    // Desktop names are unique within this window station.
    if (CompareStringOrdinal(current_name, -1, target_name, -1, TRUE) == CSTR_EQUAL) {
      return operation();
    }

    std::packaged_task<HRESULT()> task {[desktop, &operation] {
      if (!SetThreadDesktop(desktop)) return last_desktop_error();
      return operation();
    }};
    auto result = task.get_future();
    std::jthread worker {std::move(task)};
    return result.get();
  }

  /**
   * @brief Open the input desktop using the host's existing credentials.
   * @param operation Operation to run on that desktop once it is accessible.
   * @return The operation result, or an error if the input desktop is unavailable or denied.
   * Service mode checks the bound desktop and the runtime policy before and after the operation.
   */
  template<class Operation>
  HRESULT on_input_desktop(Operation operation) {
    if (!aurora::host_service::desktop_allowed()) return E_ACCESSDENIED;
    const auto input = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!input) return last_desktop_error();
    const auto close = [](HDESK desktop) { CloseDesktop(desktop); };
    auto desktop = std::unique_ptr<std::remove_pointer_t<HDESK>, decltype(close)> {input, close};
    if (!aurora::host_service::active()) return on_desktop(desktop.get(), std::move(operation));

    return on_desktop(desktop.get(), [&] {
      BOOL receives_input = FALSE;
      if (!GetUserObjectInformationW(desktop.get(), UOI_IO, &receives_input, sizeof(receives_input), nullptr) ||
          !receives_input || !aurora::host_service::desktop_allowed()) {
        return E_ACCESSDENIED;
      }
      const auto status = operation();
      return GetUserObjectInformationW(desktop.get(), UOI_IO, &receives_input, sizeof(receives_input), nullptr) &&
             receives_input && aurora::host_service::desktop_allowed() ? status : E_ACCESSDENIED;
    });
  }
}  // namespace platf::capture_desktop
