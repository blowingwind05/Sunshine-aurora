/**
 * @file src/platform/windows/aurora_service_wgc_worker.cpp
 * @brief User-session WGC acquisition and host-side D3D11 shared texture transport.
 */
// Match display_wgc.cpp's WinRT include order and MinGW interface workaround.
#include <dxgi1_2.h>

#include <aclapi.h>
#include <d3d11_1.h>
#include <sddl.h>
#include <userenv.h>
#include <wtsapi32.h>

#include <algorithm>
#include <array>
#include <bit>
#include <iomanip>
#include <iterator>
#include <mutex>
#include <new>
#include <utility>

#include <openssl/rand.h>

#include "aurora_physical_cursor.h"
#include "aurora_service_wgc_ipc.h"
#include "aurora_service_wgc_worker.h"
#include "display.h"
#include "src/AuroraHostEntry.h"
#include "src/logging.h"

// Work around MINGW-packages#22160.
#define ____FIReference_1_boolean_INTERFACE_DEFINED__

#include <Windows.Graphics.Capture.Interop.h>
#include <winrt/windows.foundation.h>
#include <winrt/windows.foundation.metadata.h>
#include <winrt/windows.graphics.directx.direct3d11.h>

namespace winrt {
  using namespace Windows::Foundation;
  using namespace Windows::Foundation::Metadata;
  using namespace Windows::Graphics::Capture;
  using namespace Windows::Graphics::DirectX::Direct3D11;

  extern "C" {
    /**
     * @brief Wrap a DXGI device for use by Windows Graphics Capture.
     * @param dxgiDevice Native DXGI device.
     * @param graphicsDevice Receives the inspectable WinRT device.
     * @return HRESULT from the device wrapper creation.
     */
    HRESULT __stdcall CreateDirect3D11DeviceFromDXGIDevice(::IDXGIDevice *dxgiDevice, ::IInspectable **graphicsDevice);
  }

  /** @brief Native DXGI interface access for WinRT Direct3D surfaces. */
  struct
#if WINRT_IMPL_HAS_DECLSPEC_UUID
    __declspec(uuid("A9B3D012-3DF2-4EE3-B8D1-8695F457D3C1"))
#endif
    IDirect3DDxgiInterfaceAccess: ::IUnknown {
    /**
     * @brief Retrieve a native interface from a WinRT Direct3D surface.
     * @param id Requested interface ID.
     * @param object Receives the requested interface.
     * @return HRESULT from the query.
     */
    virtual HRESULT __stdcall GetInterface(REFIID id, void **object) = 0;
  };
}  // namespace winrt

#if !WINRT_IMPL_HAS_DECLSPEC_UUID
static constexpr GUID GUID__IDirect3DDxgiInterfaceAccess = {
  0xA9B3D012,
  0x3DF2,
  0x4EE3,
  {0xB8, 0xD1, 0x86, 0x95, 0xF4, 0x57, 0xD3, 0xC1}
};

/** @brief Return the MinGW GUID for the WinRT DXGI interface-access helper. */
template<>
constexpr auto __mingw_uuidof<winrt::IDirect3DDxgiInterfaceAccess>() -> GUID const & {
  return GUID__IDirect3DDxgiInterfaceAccess;
}
#endif

namespace {
  using namespace std::chrono_literals;
  namespace ipc = aurora::service_wgc_ipc;
  using ipc::host_object;
  using ipc::SharedState;

  using unique_win32_handle = std::unique_ptr<void, decltype(&CloseHandle)>;  ///< Owned Win32 handle.
  using local_t = std::unique_ptr<void, decltype(&LocalFree)>;  ///< LocalAlloc-backed Win32 result.
  using mapping_t = std::unique_ptr<SharedState, decltype(&UnmapViewOfFile)>;  ///< Shared-memory view.

  constexpr DWORD mapping_access = FILE_MAP_READ | FILE_MAP_WRITE;  ///< Worker mapping access.
  constexpr DWORD signal_event_access = SYNCHRONIZE | EVENT_MODIFY_STATE;  ///< Worker access to ready and frame events.
  constexpr DWORD texture_access = DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE;  ///< Shared texture access.

  /** @brief Take ownership of a newly created or opened handle, throwing its Win32 error on failure. */
  unique_win32_handle checked_handle(HANDLE handle) {
    winrt::check_bool(handle != nullptr);
    return {handle, CloseHandle};
  }

  /** @brief Take ownership of a named object only if this call created it. */
  unique_win32_handle new_named_handle(HANDLE handle) {
    const auto error = GetLastError();
    auto result = checked_handle(handle);
    if (error == ERROR_ALREADY_EXISTS) {
      winrt::throw_hresult(HRESULT_FROM_WIN32(error));
    }
    return result;
  }

  /** @brief Map the complete versioned state as read/write. */
  mapping_t map_state(HANDLE mapping) {
    auto *view = static_cast<SharedState *>(MapViewOfFile(mapping, mapping_access, 0, 0, sizeof(SharedState)));
    winrt::check_bool(view != nullptr);
    return {view, UnmapViewOfFile};
  }

  /** @brief Convert an SDDL string into an owned security descriptor. */
  local_t security_descriptor(const std::wstring &sddl) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    winrt::check_bool(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr));
    return {descriptor, LocalFree};
  }

  /** @brief Give the IPC objects a medium integrity label so the console user can exercise the DACL rights. */
  local_t host_security_descriptor(host_object object, const std::wstring &owner_sid) {
    auto sddl = ipc::host_sddl(object, owner_sid);
    if (sddl.empty()) {
      winrt::throw_hresult(E_INVALIDARG);
    }
    return security_descriptor(sddl + L"S:(ML;;NW;;;ME)");
  }

  /** @brief Construct non-inheritable security attributes for a named object. */
  SECURITY_ATTRIBUTES security_attributes(const local_t &descriptor) {
    return {sizeof(SECURITY_ATTRIBUTES), descriptor.get(), FALSE};
  }

  /** @brief Convert a token's TokenUser SID into its canonical string form. */
  std::wstring token_user_sid(HANDLE token) {
    alignas(TOKEN_USER) std::byte buffer[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    DWORD bytes = 0;
    winrt::check_bool(GetTokenInformation(token, TokenUser, buffer, sizeof(buffer), &bytes));
    wchar_t *text = nullptr;
    const auto *user = reinterpret_cast<const TOKEN_USER *>(buffer);
    winrt::check_bool(ConvertSidToStringSidW(user->User.Sid, &text));
    const local_t sid {text, LocalFree};
    return text;
  }

  /** @brief Compare two SID strings ordinally and independently of case. */
  bool same_sid(const std::wstring &left, const std::wstring &right) {
    return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_EQUAL;
  }

  /** @brief Select and duplicate the admitted console user's least-elevated primary token. */
  unique_win32_handle console_user_token(const std::wstring &owner_sid) {
    DWORD session_id = 0;
    winrt::check_bool(ProcessIdToSessionId(GetCurrentProcessId(), &session_id));
    if (session_id == 0 || session_id == MAXDWORD || session_id != WTSGetActiveConsoleSessionId()) {
      winrt::throw_hresult(E_ACCESSDENIED);
    }

    HANDLE raw = nullptr;
    winrt::check_bool(WTSQueryUserToken(session_id, &raw));
    const unique_win32_handle console_token {raw, CloseHandle};
    if (!same_sid(token_user_sid(console_token.get()), owner_sid)) {
      winrt::throw_hresult(E_ACCESSDENIED);
    }

    HANDLE selected = console_token.get();
    unique_win32_handle linked {nullptr, CloseHandle};
    TOKEN_ELEVATION_TYPE elevation {};
    DWORD bytes = 0;
    if (GetTokenInformation(selected, TokenElevationType, &elevation, sizeof(elevation), &bytes) && elevation == TokenElevationTypeFull) {
      TOKEN_LINKED_TOKEN info {};
      if (GetTokenInformation(selected, TokenLinkedToken, &info, sizeof(info), &bytes)) {
        linked.reset(info.LinkedToken);
        try {
          TOKEN_ELEVATION linked_elevation {};
          if (linked && GetTokenInformation(linked.get(), TokenElevation, &linked_elevation, sizeof(linked_elevation), &bytes) &&
              !linked_elevation.TokenIsElevated && same_sid(token_user_sid(linked.get()), owner_sid)) {
            selected = linked.get();
          }
        } catch (const winrt::hresult_error &) {
          // The independently verified console token is still available.
        }
      }
    }

    HANDLE primary = nullptr;
    if (selected != console_token.get() &&
        DuplicateTokenEx(selected, TOKEN_ALL_ACCESS, nullptr, SecurityIdentification, TokenPrimary, &primary)) {
      return {primary, CloseHandle};
    }
    winrt::check_bool(DuplicateTokenEx(console_token.get(), TOKEN_ALL_ACCESS, nullptr, SecurityIdentification, TokenPrimary, &primary));
    return {primary, CloseHandle};
  }

  /** @brief Make the host process waitable by the console user without granting any process query rights. */
  class host_wait_access {
  public:
    /** @brief Add SYNCHRONIZE for the given SID and retain the original DACL for restoration. */
    explicit host_wait_access(const std::wstring &owner_sid) {
      PSID sid = nullptr;
      winrt::check_bool(ConvertStringSidToSidW(owner_sid.c_str(), &sid));
      const local_t sid_memory {sid, LocalFree};

      PSECURITY_DESCRIPTOR original = nullptr;
      winrt::check_win32(GetSecurityInfo(GetCurrentProcess(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &original_dacl, nullptr, &original));
      original_descriptor.reset(original);
      if (!original_dacl) {
        return;  // The current DACL already allows synchronization.
      }

      EXPLICIT_ACCESSW access {};
      access.grfAccessPermissions = SYNCHRONIZE;
      access.grfAccessMode = GRANT_ACCESS;
      access.grfInheritance = NO_INHERITANCE;
      BuildTrusteeWithSidW(&access.Trustee, sid);
      PACL updated = nullptr;
      winrt::check_win32(SetEntriesInAclW(1, &access, original_dacl, &updated));
      const local_t updated_dacl {updated, LocalFree};
      winrt::check_win32(SetSecurityInfo(GetCurrentProcess(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, updated, nullptr));
    }

    /** @brief Restore the original DACL after the child has opened its process handle. */
    ~host_wait_access() {
      if (original_dacl) {
        const auto status = SetSecurityInfo(GetCurrentProcess(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, original_dacl, nullptr);
        if (status != ERROR_SUCCESS) {
          BOOST_LOG(warning) << "Aurora service WGC could not restore the host process DACL, Win32 error " << status;
        }
      }
    }

  private:
    std::unique_lock<std::mutex> lock {launch_mutex};  ///< Serialize concurrent temporary grants.
    local_t original_descriptor {nullptr, LocalFree};  ///< Owns the saved DACL.
    PACL original_dacl = nullptr;  ///< Original DACL within the saved descriptor.
    static inline std::mutex launch_mutex;  ///< Protects the host process DACL across WGC launches.
  };

  /** @brief Generate the channel's 128-bit cryptographically random identifier. */
  std::string make_channel_id() {
    std::array<unsigned char, ipc::kChannelHexLen / 2> bytes {};
    if (RAND_priv_bytes(bytes.data(), bytes.size()) != 1) {
      winrt::throw_hresult(E_FAIL);
    }
    std::string channel;
    channel.reserve(ipc::kChannelHexLen);
    constexpr char hex[] = "0123456789abcdef";
    for (const auto byte : bytes) {
      channel += hex[byte >> 4];
      channel += hex[byte & 0xF];
    }
    return channel;
  }

  /** @brief Create a worker event with access specific to its role in the protocol. */
  unique_win32_handle create_channel_event(std::string_view channel, host_object object, const std::wstring &owner_sid) {
    const auto name = ipc::object_name(channel, object);
    const auto descriptor = host_security_descriptor(object, owner_sid);
    auto attributes = security_attributes(descriptor);
    return new_named_handle(CreateEventW(&attributes, object == host_object::stop, FALSE, name.c_str()));
  }

  /** @brief Resolve the executable whose code is also used for the worker entry point. */
  std::wstring executable_path() {
    std::wstring path(32768, L'\0');
    const auto size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    winrt::check_bool(size != 0 && size < path.size());
    path.resize(size);
    return path;
  }

  /** @brief Return a single-sample D3D11 texture description for a capture frame. */
  D3D11_TEXTURE2D_DESC capture_texture_desc(UINT width, UINT height, DXGI_FORMAT format, UINT misc_flags = 0) {
    return {width, height, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, misc_flags};
  }

  /** @brief Check that source and destination frame descriptions allow a full GPU copy. */
  bool matches_texture(ID3D11Texture2D *texture, const D3D11_TEXTURE2D_DESC &expected) {
    D3D11_TEXTURE2D_DESC actual {};
    texture->GetDesc(&actual);
    return actual.Width == expected.Width && actual.Height == expected.Height &&
           actual.Format == expected.Format && actual.MipLevels == expected.MipLevels &&
           actual.ArraySize == expected.ArraySize && actual.SampleDesc.Count == expected.SampleDesc.Count &&
           actual.SampleDesc.Quality == expected.SampleDesc.Quality;
  }

  /** @brief Release a held texture mutex on early return or exception. */
  class texture_lock {
  public:
    /** @brief Adopt a mutex for which AcquireSync returned S_OK. */
    explicit texture_lock(IDXGIKeyedMutex *mutex):
        mutex {mutex} {}

    /** @brief Release ownership if no explicit release has been performed. */
    ~texture_lock() {
      if (mutex) {
        mutex->ReleaseSync(0);
      }
    }

    /** @brief Release ownership and return the DXGI release status. */
    HRESULT release() {
      return std::exchange(mutex, nullptr)->ReleaseSync(0);
    }

  private:
    IDXGIKeyedMutex *mutex;  ///< Mutex held with key zero.
  };

  /** @brief Find the same physical GPU that owns the host's capture device. */
  winrt::com_ptr<IDXGIAdapter1> find_adapter(const SharedState &shared) {
    winrt::com_ptr<IDXGIFactory1> factory;
    winrt::check_hresult(CreateDXGIFactory1(__uuidof(IDXGIFactory1), factory.put_void()));
    for (UINT i = 0;; ++i) {
      winrt::com_ptr<IDXGIAdapter1> adapter;
      winrt::check_hresult(factory->EnumAdapters1(i, adapter.put()));
      DXGI_ADAPTER_DESC1 desc {};
      winrt::check_hresult(adapter->GetDesc1(&desc));
      if (desc.AdapterLuid.LowPart == shared.adapter_luid_low && desc.AdapterLuid.HighPart == shared.adapter_luid_high) {
        return adapter;
      }
    }
  }

  /** @brief Monitor enumeration state for a physical screen rectangle and preferred DXGI name. */
  struct monitor_search {
    RECT bounds;  ///< Output desktop bounds reported by the host.
    const wchar_t *device_name;  ///< Preferred device name within matching bounds.
    HMONITOR match = nullptr;  ///< First bounds match or a subsequent exact name match.
    bool exact = false;  ///< Whether the result also matches the device name.
  };

  /** @brief Match a monitor's rectangle, stopping at the preferred device if one is found. */
  BOOL CALLBACK match_monitor(HMONITOR monitor, HDC, LPRECT, LPARAM param) {
    auto &search = *reinterpret_cast<monitor_search *>(param);
    MONITORINFOEXW info {};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor, reinterpret_cast<MONITORINFO *>(&info)) && EqualRect(&info.rcMonitor, &search.bounds)) {
      if (CompareStringOrdinal(info.szDevice, -1, search.device_name, -1, TRUE) == CSTR_EQUAL) {
        search.match = monitor;
        search.exact = true;
        return FALSE;
      }
      if (!search.match) {
        search.match = monitor;
      }
    }
    return TRUE;
  }

  /** @brief Find the monitor by physical coordinates, preferring the requested DXGI device name. */
  HMONITOR find_monitor(const SharedState &shared) {
    const std::wstring name(shared.device_name, std::find(std::begin(shared.device_name), std::end(shared.device_name), L'\0'));
    monitor_search search {{shared.monitor_left, shared.monitor_top, shared.monitor_right, shared.monitor_bottom}, name.c_str()};
    if (!EnumDisplayMonitors(nullptr, nullptr, match_monitor, reinterpret_cast<LPARAM>(&search)) && !search.exact) {
      winrt::throw_last_error();
    }
    if (!search.match) {
      winrt::throw_hresult(HRESULT_FROM_WIN32(ERROR_NOT_FOUND));
    }
    return search.match;
  }

  /** @brief Close a WGC object during cleanup, including when Windows has already invalidated it. */
  void close_capture_object(const auto &object) noexcept {
    try {
      if (object) {
        object.Close();
      }
    } catch (const winrt::hresult_error &) {
    }
  }

  constexpr std::uint32_t reinit_requested = 1;  ///< Worker detected a capture size or format change.
  constexpr std::uint32_t fatal_error = 2;  ///< Worker lost access to capture or a shared texture.

  /** @brief One texture, its synchronization interface, and its persistent named handle. */
  struct published_texture {
    winrt::com_ptr<ID3D11Texture2D> texture;  ///< Worker-side texture receiving WGC pixels.
    winrt::com_ptr<IDXGIKeyedMutex> mutex;  ///< Protects GPU access and metadata for this texture.
    unique_win32_handle shared_handle {nullptr, CloseHandle};  ///< Keeps the texture name available to the host.
  };

  /** @brief Own the frame callback state and serialize its use of the D3D11 immediate context. */
  class frame_producer {
  public:
    /**
     * @brief Retain callback state for this session.
     * @param shared Mapped state, kept alive until callbacks have stopped.
     * @param frame_event Event to signal after frame publication or failure.
     * @param cursor_event Event to wake the desktop thread on visibility changes or capture failure.
     * @param session Session whose cursor setting reflects the host's preference.
     * @param context Worker device's immediate context.
     * @param desc Description of the shared capture textures.
     * @param cursor_visible Initial WGC cursor setting.
     */
    frame_producer(SharedState &shared, HANDLE frame_event, HANDLE cursor_event, winrt::GraphicsCaptureSession session, winrt::com_ptr<ID3D11DeviceContext> context, const D3D11_TEXTURE2D_DESC &desc, bool cursor_visible):
        shared {shared},
        frame_event {frame_event},
        cursor_event {cursor_event},
        session {std::move(session)},
        context {std::move(context)},
        desc {desc},
        excludes_cursor {shared.exclude_cursor != 0},
        cursor_visible {cursor_visible} {}

    /** @brief Allocate both slots on the worker device and publish their names before readiness. */
    void create_textures(ID3D11Device *device, std::string_view channel, SECURITY_ATTRIBUTES &attributes) {
      for (std::size_t i = 0; i < slots.size(); ++i) {
        auto &slot = slots[i];
        winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, slot.texture.put()));
        const auto resource = slot.texture.as<IDXGIResource1>();
        const auto name = ipc::slot_name(channel, i);
        HANDLE handle = nullptr;
        winrt::check_hresult(resource->CreateSharedHandle(&attributes, texture_access, name.c_str(), &handle));
        slot.shared_handle = checked_handle(handle);
        slot.mutex = slot.texture.as<IDXGIKeyedMutex>();

        auto &metadata = shared.slots[i];
        metadata.width = desc.Width;
        metadata.height = desc.Height;
        metadata.format = desc.Format;
        std::copy(name.c_str(), name.c_str() + name.size() + 1, metadata.texture_name);
      }
      shared.active_width.store(desc.Width, std::memory_order_relaxed);
      shared.active_height.store(desc.Height, std::memory_order_relaxed);
      shared.active_format.store(desc.Format, std::memory_order_relaxed);
    }

    /** @brief Disable callbacks and wait out any copy that still uses the mapping or event. */
    void stop() {
      const std::lock_guard lock {mutex};
      stopping = true;
    }

    /** @brief Copy the next WGC frame into an available slot and signal the host. */
    void publish(const winrt::Direct3D11CaptureFramePool &sender) {
      const std::lock_guard lock {mutex};
      if (stopping) {
        return;
      }
      const bool hide = ipc::physical_cursor_hide_requested(shared);
      if (std::exchange(hide_physical_cursor, hide) != hide) {
        SetEvent(cursor_event);
      }
      try {
        const auto frame = sender.TryGetNextFrame();
        if (!frame) {
          return;
        }
        const auto close_frame = util::fail_guard([&] {
          close_capture_object(frame);
        });
        const auto size = frame.ContentSize();
        if (size.Width != static_cast<int>(desc.Width) || size.Height != static_cast<int>(desc.Height)) {
          fail(reinit_requested);
          return;
        }

        const bool desired_cursor = shared.cursor_visible.load(std::memory_order_relaxed) != 0;
        if (!excludes_cursor && desired_cursor != cursor_visible) {
          session.IsCursorCaptureEnabled(desired_cursor);
          cursor_visible = desired_cursor;
        }

        const auto access = frame.Surface().as<winrt::IDirect3DDxgiInterfaceAccess>();
        winrt::com_ptr<ID3D11Texture2D> source;
        winrt::check_hresult(access->GetInterface(__uuidof(ID3D11Texture2D), source.put_void()));
        if (!matches_texture(source.get(), desc)) {
          fail(reinit_requested);
          return;
        }

        const auto timestamp = frame.SystemRelativeTime().count();
        auto index = ipc::next_slot(last_slot);
        auto acquired = slots[index].mutex->AcquireSync(0, 50);
        if (acquired == WAIT_TIMEOUT) {
          index = ipc::next_slot(index);
          acquired = slots[index].mutex->AcquireSync(0, 50);
        }
        if (acquired == WAIT_TIMEOUT) {
          return;
        }
        if (acquired != S_OK) {
          fail(fatal_error);
          return;
        }

        auto &slot = slots[index];
        texture_lock held {slot.mutex.get()};
        context->CopyResource(slot.texture.get(), source.get());
        context->Flush();

        // Keep a slot's metadata and its pixels together even if the host read an older latest_slot.
        const auto seq = ++sequence;
        shared.slots[index].qpc_timestamp.store(timestamp, std::memory_order_relaxed);
        shared.slots[index].seq.store(seq, std::memory_order_release);
        winrt::check_hresult(held.release());
        last_slot = index;
        shared.latest_slot.store(static_cast<std::uint32_t>(index), std::memory_order_release);
        shared.latest_seq.store(seq, std::memory_order_release);
        SetEvent(frame_event);
      } catch (...) {
        fail(fatal_error);
      }
    }

  private:
    /** @brief Stop publication and wake the host with the terminal capture status. */
    void fail(std::uint32_t status) {
      stopping = true;
      shared.worker_failed.store(status, std::memory_order_release);
      SetEvent(frame_event);
      SetEvent(cursor_event);
    }

    SharedState &shared;  ///< Borrowed mapping, used only while callbacks are enabled.
    HANDLE frame_event;  ///< Borrowed notification handle, used only while callbacks are enabled.
    HANDLE cursor_event;  ///< Wakes the desktop thread to apply physical cursor changes or exit on capture failure.
    winrt::GraphicsCaptureSession session;  ///< Session used to update the cursor setting.
    winrt::com_ptr<ID3D11DeviceContext> context;  ///< Immediate context used for worker writes.
    D3D11_TEXTURE2D_DESC desc;  ///< Dimensions, format, and flags of both slots.
    const bool excludes_cursor;  ///< Whether cursor composition must remain disabled.
    bool cursor_visible;  ///< Last cursor setting applied to the session.
    bool hide_physical_cursor = false;  ///< Last physical cursor request observed by a frame callback.
    std::mutex mutex;  ///< Serializes frame callbacks and shutdown.
    bool stopping = false;  ///< Prevents use of IPC after failure or shutdown.
    std::array<published_texture, ipc::kSlotCount> slots;  ///< Worker-owned textures in ring order.
    std::size_t last_slot = ipc::kSlotCount - 1;  ///< Prior slot, initialized to start publication at zero.
    std::uint64_t sequence = 0;  ///< Last assigned sequence, with zero reserved for an empty slot.
  };

  /**
   * @brief Configure optional WGC properties and apply the negotiated cursor mode.
   * @param session WGC session on the user's desktop.
   * @param exclude_cursor Whether cursor exclusion must be verified.
   * @param cursor_visible Desired cursor visibility if exclusion is disabled.
   */
  void configure_capture(const winrt::GraphicsCaptureSession &session, bool exclude_cursor, bool cursor_visible) {
    constexpr auto session_type = L"Windows.Graphics.Capture.GraphicsCaptureSession";
    try {
      if (winrt::ApiInformation::IsPropertyPresent(session_type, L"IsBorderRequired")) {
        session.IsBorderRequired(false);
      }
    } catch (const winrt::hresult_error &) {
    }
    try {
      if (winrt::ApiInformation::IsPropertyPresent(session_type, L"MinUpdateInterval")) {
        session.MinUpdateInterval(4ms);
      }
    } catch (const winrt::hresult_error &) {
    }
    session.IsCursorCaptureEnabled(cursor_visible);
    if (exclude_cursor && session.IsCursorCaptureEnabled()) {
      winrt::throw_hresult(E_FAIL);
    }
  }

  /** @brief Run WGC and shared-texture publication until the host requests a stop or exits. */
  int capture_on_user_desktop(std::string_view channel, SharedState &shared, HANDLE ready_event, HANDLE frame_event, HANDLE stop_event) {
    const auto host_process = checked_handle(OpenProcess(SYNCHRONIZE, FALSE, shared.host_pid));
    HANDLE raw_token = nullptr;
    winrt::check_bool(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token));
    const unique_win32_handle token {raw_token, CloseHandle};
    const auto descriptor = security_descriptor(ipc::worker_texture_sddl(token_user_sid(token.get())));
    auto attributes = security_attributes(descriptor);

    const auto adapter = find_adapter(shared);
    const auto monitor = find_monitor(shared);
    winrt::com_ptr<ID3D11Device> device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    winrt::check_hresult(D3D11CreateDevice(
      adapter.get(),
      D3D_DRIVER_TYPE_UNKNOWN,
      nullptr,
      D3D11_CREATE_DEVICE_BGRA_SUPPORT,
      nullptr,
      0,
      D3D11_SDK_VERSION,
      device.put(),
      nullptr,
      context.put()
    ));

    const auto dxgi_device = device.as<IDXGIDevice>();
    winrt::com_ptr<::IInspectable> d3d_comhandle;
    winrt::check_hresult(winrt::CreateDirect3D11DeviceFromDXGIDevice(dxgi_device.get(), d3d_comhandle.put()));
    const auto uwp_device = d3d_comhandle.as<winrt::IDirect3DDevice>();

    const auto factory = winrt::get_activation_factory<winrt::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
    winrt::GraphicsCaptureItem item {nullptr};
    winrt::check_hresult(factory->CreateForMonitor(monitor, winrt::guid_of<winrt::IGraphicsCaptureItem>(), winrt::put_abi(item)));
    const auto size = item.Size();
    if (size.Width <= 0 || size.Height <= 0) {
      winrt::throw_hresult(E_INVALIDARG);
    }
    const auto format = static_cast<DXGI_FORMAT>(shared.requested_format);
    const auto cursor_event = checked_handle(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    std::shared_ptr<frame_producer> producer;
    const auto pool = winrt::Direct3D11CaptureFramePool::CreateFreeThreaded(
      uwp_device,
      static_cast<winrt::Windows::Graphics::DirectX::DirectXPixelFormat>(format),
      ipc::kSlotCount,
      size
    );
    const auto close_pool = util::fail_guard([&] {
      close_capture_object(pool);
    });
    const auto session = pool.CreateCaptureSession(item);
    const auto close_session = util::fail_guard([&] {
      close_capture_object(session);
    });
    const bool exclude_cursor = shared.exclude_cursor != 0;
    const bool cursor_visible = !exclude_cursor && shared.cursor_visible.load(std::memory_order_relaxed) != 0;
    configure_capture(session, exclude_cursor, cursor_visible);

    const auto desc = capture_texture_desc(size.Width, size.Height, format, D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX);
    producer = std::make_shared<frame_producer>(shared, frame_event, cursor_event.get(), session, std::move(context), desc, cursor_visible);
    producer->create_textures(device.get(), channel, attributes);
    const auto subscription = pool.FrameArrived(winrt::auto_revoke, [producer](const auto &sender, const auto &) {
      producer->publish(sender);
    });
    const auto stop_producer = util::fail_guard([&] {
      producer->stop();
    });

    session.StartCapture();
    shared.init_hresult.store(S_OK, std::memory_order_release);
    winrt::check_bool(SetEvent(ready_event));

    platf::dxgi::physical_cursor_hider cursor;
    const HANDLE handles[] = {stop_event, host_process.get(), cursor_event.get()};
    DWORD status;
    do {
      if (shared.worker_failed.load(std::memory_order_acquire)) {
        return 1;
      }
      cursor.set_hidden(ipc::physical_cursor_hide_requested(shared));
      status = WaitForMultipleObjects(std::size(handles), handles, FALSE, exclude_cursor ? 50 : INFINITE);
    } while (status == WAIT_TIMEOUT || status == WAIT_OBJECT_0 + 2);
    return status == WAIT_OBJECT_0 || status == WAIT_OBJECT_0 + 1 ? 0 : 1;
  }
}  // namespace

/**
 * @brief Run the WGC-only entry point under the authenticated console user's token.
 * @param channelId Session-local IPC channel ID supplied by the host.
 * @return Zero after normal shutdown, or a nonzero worker exit code.
 */
int auroraRunServiceWgcWorker(const char *channelId) {
  SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_APPLICATION_DIR);
  using set_dpi_t = BOOL(WINAPI *)(DPI_AWARENESS_CONTEXT);
  if (const auto set_dpi = std::bit_cast<set_dpi_t>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext"))) {
    set_dpi(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  }
  if (!channelId || !ipc::is_valid_channel_id(channelId)) {
    return 1;
  }

  const auto apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  const auto uninitialize = util::fail_guard([&] {
    if (SUCCEEDED(apartment)) {
      CoUninitialize();
    }
  });

  try {
    const auto mapping = checked_handle(OpenFileMappingW(mapping_access, FALSE, ipc::object_name(channelId, host_object::shared_memory).c_str()));
    const auto ready = checked_handle(OpenEventW(signal_event_access, FALSE, ipc::object_name(channelId, host_object::ready).c_str()));
    const auto shared = map_state(mapping.get());
    if (shared->version != ipc::kProtocolVersion) {
      return 1;
    }
    const auto fail_init = [&](HRESULT status) {
      shared->init_hresult.store(status, std::memory_order_release);
      SetEvent(ready.get());
      return 1;
    };
    try {
      winrt::check_hresult(apartment);
      const auto frame = checked_handle(OpenEventW(signal_event_access, FALSE, ipc::object_name(channelId, host_object::frame).c_str()));
      const auto stop = checked_handle(OpenEventW(SYNCHRONIZE, FALSE, ipc::object_name(channelId, host_object::stop).c_str()));
      return capture_on_user_desktop(channelId, *shared, ready.get(), frame.get(), stop.get());
    } catch (const winrt::hresult_error &e) {
      return fail_init(e.code());
    } catch (const std::bad_alloc &) {
      return fail_init(E_OUTOFMEMORY);
    }
  } catch (const winrt::hresult_error &) {
    return 1;
  } catch (const std::bad_alloc &) {
    return 1;
  }
}

namespace platf::dxgi {
  /** @brief Own the host's end of one WGC worker channel. */
  struct service_wgc_proxy::state {
    /** @brief Signal the worker and bound the time it can outlive capture teardown. */
    ~state() {
      if (stop_event) {
        SetEvent(stop_event.get());
      }
      if (process && WaitForSingleObject(process.get(), 300) != WAIT_OBJECT_0 && !assigned_to_job) {
        TerminateProcess(process.get(), 1);
      }
      job.reset();
    }

    /** @brief Create the host-owned mapping and synchronization events. */
    void create_channel(std::string_view channel, const std::wstring &owner_sid) {
      const auto name = ipc::object_name(channel, host_object::shared_memory);
      const auto descriptor = host_security_descriptor(host_object::shared_memory, owner_sid);
      auto attributes = security_attributes(descriptor);
      mapping = new_named_handle(CreateFileMappingW(INVALID_HANDLE_VALUE, &attributes, PAGE_READWRITE, 0, sizeof(SharedState), name.c_str()));
      shared = map_state(mapping.get());
      new (shared.get()) SharedState {};
      ready_event = create_channel_event(channel, host_object::ready, owner_sid);
      frame_event = create_channel_event(channel, host_object::frame, owner_sid);
      stop_event = create_channel_event(channel, host_object::stop, owner_sid);
    }

    /** @brief Start the process on Default and wait for it to initialize the shared textures. */
    void start(std::string_view channel, const std::wstring &owner_sid, HANDLE token) {
      const auto exe = executable_path();
      const auto directory = exe.substr(0, exe.find_last_of(L"\\/") + 1);
      std::wstring command = L"\"" + exe + L"\" --aurora-wgc-worker ";
      command.append(channel.begin(), channel.end());
      void *raw_environment = nullptr;
      winrt::check_bool(CreateEnvironmentBlock(&raw_environment, token, FALSE));
      const std::unique_ptr<void, decltype(&DestroyEnvironmentBlock)> environment {raw_environment, DestroyEnvironmentBlock};

      job = checked_handle(CreateJobObjectW(nullptr, nullptr));
      JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits {};
      limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
      winrt::check_bool(SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)));

      const host_wait_access allow_worker_wait {owner_sid};
      wchar_t desktop[] = L"WinSta0\\Default";
      STARTUPINFOW startup {};
      startup.cb = sizeof(startup);
      startup.lpDesktop = desktop;
      PROCESS_INFORMATION info {};
      winrt::check_bool(CreateProcessAsUserW(
        token,
        exe.c_str(),
        command.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW | CREATE_SUSPENDED,
        environment.get(),
        directory.c_str(),
        &startup,
        &info
      ));
      process.reset(info.hProcess);
      const unique_win32_handle thread {info.hThread, CloseHandle};
      assigned_to_job = AssignProcessToJobObject(job.get(), process.get()) != FALSE;
      if (!assigned_to_job) {
        const auto error = GetLastError();
        BOOST_LOG(debug) << "Aurora service WGC could not assign the worker to its job, Win32 error " << error;
      }
      winrt::check_bool(ResumeThread(thread.get()) != static_cast<DWORD>(-1));

      const HANDLE handles[] = {ready_event.get(), process.get()};
      const auto status = WaitForMultipleObjects(std::size(handles), handles, FALSE, 3000);
      if (status == WAIT_TIMEOUT) {
        winrt::throw_hresult(HRESULT_FROM_WIN32(ERROR_TIMEOUT));
      }
      if (status == WAIT_FAILED) {
        winrt::throw_last_error();
      }

      const auto init_status = shared->init_hresult.load(std::memory_order_acquire);
      if (init_status != E_PENDING) {
        winrt::check_hresult(init_status);
      }
      const auto process_status = WaitForSingleObject(process.get(), 0);
      if (process_status == WAIT_FAILED) {
        winrt::throw_last_error();
      }
      if (status == WAIT_OBJECT_0 + 1 || process_status == WAIT_OBJECT_0) {
        DWORD exit_code = 0;
        if (GetExitCodeProcess(process.get(), &exit_code)) {
          BOOST_LOG(warning) << "Aurora service WGC worker exited during startup with code " << exit_code;
        }
        winrt::throw_hresult(HRESULT_FROM_WIN32(ERROR_PROCESS_ABORTED));
      }
      winrt::check_hresult(init_status);
    }

    /** @brief Open and validate both shared textures and allocate the host-local frame copy. */
    void open_textures(std::string_view channel, display_base_t &display, DXGI_FORMAT format) {
      const auto width = shared->active_width.load(std::memory_order_relaxed);
      const auto height = shared->active_height.load(std::memory_order_relaxed);
      if (!width || !height || width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
          shared->active_format.load(std::memory_order_relaxed) != format) {
        winrt::throw_hresult(E_INVALIDARG);
      }
      const auto desc = capture_texture_desc(width, height, format);
      device.copy_from(display.device.get());
      context.copy_from(display.device_ctx.get());
      const auto device1 = device.as<ID3D11Device1>();
      for (std::size_t i = 0; i < slot_textures.size(); ++i) {
        const auto &slot = shared->slots[i];
        const auto name = ipc::slot_name(channel, i);
        if (slot.width != width || slot.height != height || slot.format != format ||
            !std::equal(name.c_str(), name.c_str() + name.size() + 1, slot.texture_name)) {
          winrt::throw_hresult(E_INVALIDARG);
        }
        auto &texture = slot_textures[i];
        // The shared mapping is writable by the user. Open only the independently derived name.
        winrt::check_hresult(device1->OpenSharedResourceByName(name.c_str(), texture_access, __uuidof(ID3D11Texture2D), texture.put_void()));
        if (!matches_texture(texture.get(), desc)) {
          winrt::throw_hresult(E_INVALIDARG);
        }
        slot_mutexes[i] = texture.as<IDXGIKeyedMutex>();
      }
      winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, local_texture.put()));
    }

    /** @brief Translate the worker's terminal state into the existing capture interface. */
    capture_e failure() const {
      const auto status = shared->worker_failed.load(std::memory_order_acquire);
      if (status == reinit_requested) {
        return capture_e::reinit;
      }
      return status == 0 ? capture_e::ok : capture_e::error;
    }

    unique_win32_handle mapping {nullptr, CloseHandle};  ///< State mapping handle.
    mapping_t shared {nullptr, UnmapViewOfFile};  ///< Host view of the state.
    unique_win32_handle ready_event {nullptr, CloseHandle};  ///< Initialization completion event.
    unique_win32_handle frame_event {nullptr, CloseHandle};  ///< Frame and terminal status event.
    unique_win32_handle stop_event {nullptr, CloseHandle};  ///< Orderly shutdown request.
    unique_win32_handle job {nullptr, CloseHandle};  ///< Closes with the host to terminate the child.
    unique_win32_handle process {nullptr, CloseHandle};  ///< Child process handle.
    bool assigned_to_job = false;  ///< Whether closing the job will terminate the child.
    winrt::com_ptr<ID3D11Device> device;  ///< Host display's D3D11 device.
    winrt::com_ptr<ID3D11DeviceContext> context;  ///< Host display's immediate context.
    std::array<winrt::com_ptr<ID3D11Texture2D>, ipc::kSlotCount> slot_textures;  ///< Opened shared textures.
    std::array<winrt::com_ptr<IDXGIKeyedMutex>, ipc::kSlotCount> slot_mutexes;  ///< Protects each slot's GPU copy and metadata.
    winrt::com_ptr<ID3D11Texture2D> local_texture;  ///< Host-only destination forwarded to the capture backend.
    std::uint64_t last_consumed_seq = 0;  ///< Sequence last copied from a shared texture.
  };

  service_wgc_proxy::service_wgc_proxy() = default;

  service_wgc_proxy::~service_wgc_proxy() = default;

  int service_wgc_proxy::init(display_base_t *display, const DXGI_OUTPUT_DESC &output_desc, DXGI_FORMAT format, bool exclude_cursor) {
    stop();
    const char *stage = "verify the console user";
    try {
      const std::wstring owner_sid {auroraHostServiceOwnerSid()};
      if (!ipc::is_valid_account_sid(owner_sid)) {
        BOOST_LOG(warning) << "Aurora service WGC has no valid service owner SID";
        return -1;
      }
      const auto token = console_user_token(owner_sid);

      stage = "create IPC objects and identify the DXGI output";
      const auto channel = make_channel_id();
      auto candidate = std::make_unique<state>();
      candidate->create_channel(channel, owner_sid);
      DXGI_ADAPTER_DESC1 adapter_desc {};
      winrt::check_hresult(display->adapter->GetDesc1(&adapter_desc));
      auto &shared = *candidate->shared;
      shared.version = ipc::kProtocolVersion;
      shared.host_pid = GetCurrentProcessId();
      shared.adapter_luid_low = adapter_desc.AdapterLuid.LowPart;
      shared.adapter_luid_high = adapter_desc.AdapterLuid.HighPart;
      shared.monitor_left = output_desc.DesktopCoordinates.left;
      shared.monitor_top = output_desc.DesktopCoordinates.top;
      shared.monitor_right = output_desc.DesktopCoordinates.right;
      shared.monitor_bottom = output_desc.DesktopCoordinates.bottom;
      static_assert(std::extent_v<decltype(SharedState::device_name)> == std::extent_v<decltype(DXGI_OUTPUT_DESC::DeviceName)>);
      std::copy_n(std::begin(output_desc.DeviceName), std::size(shared.device_name) - 1, shared.device_name);
      shared.requested_format = format;
      shared.exclude_cursor = exclude_cursor ? 1u : 0u;
      shared.cursor_visible.store(exclude_cursor ? 0u : 1u, std::memory_order_relaxed);
      shared.init_hresult.store(E_PENDING, std::memory_order_relaxed);

      stage = "start the user-session worker";
      candidate->start(channel, owner_sid, token.get());
      stage = "open the shared capture textures";
      candidate->open_textures(channel, *display, format);
      worker = std::move(candidate);
      return 0;
    } catch (const winrt::hresult_error &e) {
      BOOST_LOG(warning) << "Aurora service WGC could not " << stage << " (HRESULT 0x"
                         << std::hex << static_cast<std::uint32_t>(e.code()) << ')';
      return -1;
    } catch (const std::bad_alloc &) {
      BOOST_LOG(warning) << "Aurora service WGC ran out of memory while attempting to " << stage;
      return -1;
    }
  }

  capture_e service_wgc_proxy::next_frame(std::chrono::milliseconds timeout, ID3D11Texture2D **out, std::uint64_t &out_time) {
    if (!worker) {
      return capture_e::error;
    }
    auto &client = *worker;
    auto &shared = *client.shared;
    if (const auto failure = client.failure(); failure != capture_e::ok) {
      return failure;
    }
    if (shared.latest_seq.load(std::memory_order_acquire) == client.last_consumed_seq) {
      const HANDLE handles[] = {client.frame_event.get(), client.process.get()};
      const auto wait_time = static_cast<DWORD>(std::clamp<std::int64_t>(timeout.count(), 0, MAXDWORD - 1));
      const auto status = WaitForMultipleObjects(std::size(handles), handles, FALSE, wait_time);
      if (status == WAIT_TIMEOUT) {
        return capture_e::timeout;
      }
      if (status != WAIT_OBJECT_0) {
        return capture_e::error;
      }
    }
    if (const auto failure = client.failure(); failure != capture_e::ok) {
      return failure;
    }
    if (WaitForSingleObject(client.process.get(), 0) != WAIT_TIMEOUT) {
      return capture_e::error;
    }
    const auto latest_seq = shared.latest_seq.load(std::memory_order_acquire);
    if (latest_seq == client.last_consumed_seq) {
      return capture_e::timeout;
    }
    const auto index = shared.latest_slot.load(std::memory_order_acquire);
    if (index >= ipc::kSlotCount) {
      return capture_e::error;
    }
    const auto acquired = client.slot_mutexes[index]->AcquireSync(0, 100);
    if (acquired == WAIT_TIMEOUT) {
      return capture_e::timeout;
    }
    if (acquired != S_OK) {
      return capture_e::error;
    }

    texture_lock held {client.slot_mutexes[index].get()};
    const auto &slot = shared.slots[index];
    const auto seq = slot.seq.load(std::memory_order_acquire);
    if (seq < latest_seq || seq <= client.last_consumed_seq) {
      return capture_e::timeout;
    }
    const auto timestamp = slot.qpc_timestamp.load(std::memory_order_relaxed);
    client.context->CopyResource(client.local_texture.get(), client.slot_textures[index].get());
    client.context->Flush();
    if (FAILED(held.release())) {
      return capture_e::error;
    }

    client.last_consumed_seq = seq;
    out_time = static_cast<std::uint64_t>(timestamp);
    client.local_texture->AddRef();
    *out = client.local_texture.get();
    return capture_e::ok;
  }

  void service_wgc_proxy::set_cursor_visible(bool visible) {
    if (worker && !worker->shared->exclude_cursor) {
      worker->shared->cursor_visible.store(visible ? 1u : 0u, std::memory_order_relaxed);
    }
  }

  void service_wgc_proxy::set_hide_physical_cursor(bool hide) {
    if (worker && worker->shared->exclude_cursor) {
      worker->shared->hide_physical_cursor.store(hide ? 1u : 0u, std::memory_order_relaxed);
    }
  }

  void service_wgc_proxy::stop() {
    worker.reset();
  }
}  // namespace platf::dxgi
