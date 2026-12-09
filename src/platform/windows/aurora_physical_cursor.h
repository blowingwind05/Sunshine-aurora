/**
 * @file src/platform/windows/aurora_physical_cursor.h
 * @brief Scope Windows Magnification cursor visibility to the lifetime of a privacy curtain.
 */
#pragma once

#include <bit>

#include <Windows.h>

namespace platf::dxgi {
  /** @brief Hide the system cursor without changing its capture or input state. */
  class physical_cursor_hider {
  public:
    /** @brief Defer loading Magnification until the first request to hide the cursor. */
    physical_cursor_hider() = default;
    physical_cursor_hider(const physical_cursor_hider &) = delete;
    physical_cursor_hider &operator=(const physical_cursor_hider &) = delete;

    /** @brief Restore cursor visibility and release Magnification on every initialized exit. */
    ~physical_cursor_hider() {
      if (initialized) {
        show(TRUE);
        uninitialize();
      }
      if (module) {
        FreeLibrary(module);
      }
    }

    /**
     * @brief Apply the requested physical cursor visibility on the owning desktop thread.
     * @param hide Whether the privacy curtain should hide the cursor.
     */
    void set_hidden(bool hide) {
      if (hide == hidden) {
        return;
      }
      if (!attempted) {
        attempted = true;
        module = LoadLibraryExW(L"magnification.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (module) {
          const auto initialize = std::bit_cast<lifecycle_fn>(GetProcAddress(module, "MagInitialize"));
          uninitialize = std::bit_cast<lifecycle_fn>(GetProcAddress(module, "MagUninitialize"));
          show = std::bit_cast<show_fn>(GetProcAddress(module, "MagShowSystemCursor"));
          initialized = initialize && uninitialize && show && initialize();
        }
      }
      if (initialized && show(hide ? FALSE : TRUE)) {
        hidden = hide;
      }
    }

  private:
    using lifecycle_fn = BOOL(WINAPI *)();
    using show_fn = BOOL(WINAPI *)(BOOL);

    HMODULE module = nullptr;  ///< Optional system Magnification library.
    lifecycle_fn uninitialize = nullptr;  ///< Magnification cleanup function.
    show_fn show = nullptr;  ///< System cursor visibility function.
    bool attempted = false;  ///< Whether dynamic initialization has been attempted.
    bool initialized = false;  ///< Whether cleanup must restore the cursor and uninitialize Magnification.
    bool hidden = false;  ///< Last successfully applied cursor state.
  };
}  // namespace platf::dxgi
