/**
 * @file src/platform/windows/display_wgc.cpp
 * @brief Definitions for WinRT Windows.Graphics.Capture API
 */
// platform includes
#include <dxgi1_2.h>

#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <utility>

// local includes
#include "display.h"
#include "misc.h"
#include "src/logging.h"
#ifdef AURORA_SUNSHINE_HOST
  #include "aurora_capture_desktop.h"
  #include "aurora_service_wgc_worker.h"
  #include "display_wgc.h"
  #include "src/config.h"
  #include "src/display_device.h"
  #include "utf_utils.h"
#endif

// Gross hack to work around MINGW-packages#22160
#define ____FIReference_1_boolean_INTERFACE_DEFINED__

#include <Windows.Graphics.Capture.Interop.h>
#include <winrt/windows.foundation.h>
#include <winrt/windows.foundation.metadata.h>
#include <winrt/windows.graphics.directx.direct3d11.h>

namespace platf {
  using namespace std::literals;
}

namespace winrt {
  using namespace Windows::Foundation;
  using namespace Windows::Foundation::Metadata;
  using namespace Windows::Graphics::Capture;
  using namespace Windows::Graphics::DirectX::Direct3D11;

  extern "C" {
    /**
     * @brief Create direct3 D11 device from DXGI device.
     *
     * @param dxgiDevice DXGI device.
     * @param graphicsDevice Graphics device.
     * @return Created direct3 D11 device from DXGI device object or status.
     */
    HRESULT __stdcall CreateDirect3D11DeviceFromDXGIDevice(::IDXGIDevice *dxgiDevice, ::IInspectable **graphicsDevice);
  }

  /**
   * Windows structures sometimes have compile-time GUIDs. GCC supports this, but in a roundabout way.
   * If WINRT_IMPL_HAS_DECLSPEC_UUID is true, then the compiler supports adding this attribute to a struct. For example, Visual Studio.
   * If not, then MinGW GCC has a workaround to assign a GUID to a structure.
   */
  struct
#if WINRT_IMPL_HAS_DECLSPEC_UUID
    __declspec(uuid("A9B3D012-3DF2-4EE3-B8D1-8695F457D3C1"))
#endif
    IDirect3DDxgiInterfaceAccess: ::IUnknown {
    /**
     * @brief Retrieve a DXGI interface from a WinRT Direct3D object.
     *
     * @param id COM interface ID requested from the WinRT wrapper.
     * @param object Output pointer that receives the requested COM interface.
     * @return HRESULT from the WinRT object's interface query.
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
  // compare with __declspec(uuid(...)) for the struct above.
};

/**
 * @brief Return the GUID used to request IDirect3DDxgiInterfaceAccess.
 *
 * @return GUID for the WinRT DXGI interface-access helper.
 */
template<>
constexpr auto __mingw_uuidof<winrt::IDirect3DDxgiInterfaceAccess>() -> GUID const & {
  return GUID__IDirect3DDxgiInterfaceAccess;
}
#endif

namespace platf::dxgi {
#ifdef AURORA_SUNSHINE_HOST
  namespace {
    using clock = std::chrono::steady_clock;

    /** @brief States of the one exclusion check owned by the active WGC capture. */
    enum class probe_state { idle, paused, observing, matched, verified };

    /** @brief Shared metadata between the live WGC reader and the curtain worker. */
    struct {
      std::mutex mutex;
      std::condition_variable changed;
      wgc_capture_t *cursorless_service_capture = nullptr;  ///< Live service capture with verified exclusion.
      const wgc_capture_t *cursorless_desktop_capture = nullptr;  ///< Live in-process capture with verified exclusion.
      bool hide_physical_cursor = false;  ///< Preference retained across service capture reinitialization.
      const void *owner = nullptr;
      std::uint64_t generation = 0;
      RECT output {};
      bool received_frame = false;
      probe_state stage = probe_state::idle;
      std::uint64_t id = 0;
      std::int64_t composed_after = 0;
    } service_wgc;
    thread_local const void *service_wgc_reader = nullptr;  ///< The live wrapper calling wgc_capture_t on this thread.

    /** @brief Use the same 100 ns system-relative scale as WGC frame timestamps. */
    std::int64_t composition_time() {
      LARGE_INTEGER ticks {}, frequency {};
      if (!QueryPerformanceCounter(&ticks) || !QueryPerformanceFrequency(&frequency)) return 0;
      using system_time = std::chrono::duration<std::int64_t, std::ratio<1, 10000000>>;
      return std::chrono::duration_cast<system_time>(
        std::chrono::duration<long double> {static_cast<long double>(ticks.QuadPart) / frequency.QuadPart}
      ).count();
    }

    /** @brief Return the centered probe rectangle in coordinates relative to a monitor or texture. */
    RECT probe_rectangle(const RECT &output) {
      const LONG x = output.left + (output.right - output.left - wgc_privacy_probe::side) / 2;
      const LONG y = output.top + (output.bottom - output.top - wgc_privacy_probe::side) / 2;
      return {x, y, x + wgc_privacy_probe::side, y + wgc_privacy_probe::side};
    }

    /** @brief Read only the tiny generated reference tile from the actual WGC texture. */
    bool probe_is_captured(ID3D11Texture2D &source) {
      D3D11_TEXTURE2D_DESC desc {};
      source.GetDesc(&desc);
      constexpr auto side = wgc_privacy_probe::side;
      if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM || desc.Width < side || desc.Height < side) return false;
      const auto x = (desc.Width - side) / 2;
      const auto y = (desc.Height - side) / 2;

      device_t device;
      source.GetDevice(&device);
      device_ctx_t context;
      device->GetImmediateContext(&context);
      texture2d_t staging;
      const D3D11_TEXTURE2D_DESC tile {
        side, side, 1, 1, desc.Format, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0
      };
      if (FAILED(device->CreateTexture2D(&tile, nullptr, &staging))) return false;
      const D3D11_BOX region {x, y, 0, x + side, y + side, 1};
      context->CopySubresourceRegion(staging.get(), 0, 0, 0, 0, &source, 0, &region);
      D3D11_MAPPED_SUBRESOURCE mapped {};
      if (FAILED(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
      const auto unmap = util::fail_guard([&] { context->Unmap(staging.get(), 0); });
      const auto pixel = [&](int col, int row) {
        std::uint32_t value;
        const auto *bytes = static_cast<const std::byte *>(mapped.pData);
        std::memcpy(&value, bytes + row * mapped.RowPitch + col * sizeof(value), sizeof(value));
        return value;
      };
      return wgc_privacy_probe::matches({
        pixel(side / 4, side / 4), pixel(side * 3 / 4, side / 4),
        pixel(side / 4, side * 3 / 4), pixel(side * 3 / 4, side * 3 / 4)
      });
    }

    /** @brief Withhold proof frames and release only authorized ordinary desktop images. */
    capture_e filter_service_frame(ID3D11Texture2D &texture, std::int64_t timestamp) {
      const auto generation = service_wgc_generation();
      std::unique_lock lock {service_wgc.mutex};
      if (service_wgc.owner != service_wgc_reader ||
          !aurora::host_service::same_desktop(service_wgc.generation, generation)) return capture_e::reinit;

      if (timestamp <= service_wgc.composed_after || service_wgc.stage == probe_state::paused ||
          service_wgc.stage == probe_state::matched) return capture_e::timeout;
      if (service_wgc.stage != probe_state::observing) return capture_e::ok;

      const auto id = service_wgc.id;
      RECT output = service_wgc.output;
      lock.unlock();
      D3D11_TEXTURE2D_DESC desc {};
      texture.GetDesc(&desc);
      const bool matched = desc.Width == static_cast<UINT>(output.right - output.left) &&
                           desc.Height == static_cast<UINT>(output.bottom - output.top) && probe_is_captured(texture);
      lock.lock();
      if (matched && service_wgc.id == id && service_wgc.stage == probe_state::observing) {
        service_wgc.stage = probe_state::matched;
        service_wgc.changed.notify_all();
      }
      return capture_e::timeout;
    }

    /** @brief Use ordinary WGC's RAM or VRAM path and bind its samples to the service generation. */
    template<class Capture>
    class service_wgc_display_t final: public Capture {
    public:
      /** @brief Start WGC on the desktop that the service admitted. */
      bool open(std::uint64_t generation, const std::string &name, const ::video::config_t &config) {
        admitted = generation;
        return SUCCEEDED(capture_desktop::on_input_desktop([&] {
          const auto apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
          if (FAILED(apartment) && apartment != RPC_E_CHANGED_MODE) return apartment;
          const auto uninitialize = util::fail_guard([&] { if (SUCCEEDED(apartment)) CoUninitialize(); });
          if (!allowed() || Capture::init(config, name) || !allowed()) return E_FAIL;
          DXGI_OUTPUT_DESC desc {};
          if (FAILED(this->output->GetDesc(&desc)) ||
              desc.DesktopCoordinates.right - desc.DesktopCoordinates.left < wgc_privacy_probe::side ||
              desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top < wgc_privacy_probe::side) return E_FAIL;
          output_bounds = desc.DesktopCoordinates;
          return S_OK;
        }));
      }

      /** @brief Register only a running capture, leaving encoder validation probes unadvertised. */
      capture_e capture(const display_t::push_captured_image_cb_t &push, const display_t::pull_free_image_cb_t &pull, bool *cursor) override {
        if (!allowed()) return capture_e::reinit;
        const auto apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(apartment) && apartment != RPC_E_CHANGED_MODE) {
          aurora::host_service::desktop_access.defer_wgc(admitted, true);
          BOOST_LOG(warning) << "Aurora service WGC could not initialize COM on the capture thread";
          return capture_e::reinit;
        }
        const auto uninitialize = util::fail_guard([&] { if (SUCCEEDED(apartment)) CoUninitialize(); });
        {
          const std::lock_guard lock {service_wgc.mutex};
          ++service_wgc.id;  // Retire outstanding curtain requests from the previous reader.
          service_wgc.owner = this;
          service_wgc.generation = admitted;
          service_wgc.output = output_bounds;
          service_wgc.received_frame = false;
          service_wgc.stage = probe_state::idle;
          service_wgc.composed_after = 0;
        }
        service_wgc_reader = this;
        const auto detach = util::fail_guard([&] {
          service_wgc_reader = nullptr;
          const std::lock_guard lock {service_wgc.mutex};
          if (service_wgc.owner == this) {
            service_wgc.owner = nullptr;
            service_wgc.changed.notify_all();
          }
        });
        started = clock::now();
        const auto status = Capture::capture(push, pull, cursor);
        if (status == capture_e::error && allowed()) {
          aurora::host_service::desktop_access.defer_wgc(admitted, true);
          BOOST_LOG(warning) << "Aurora service WGC lost capture";
        }
        return status;
      }

      /** @brief Discard in-flight samples on any admission change and tag valid images for transport. */
      capture_e snapshot(const display_t::pull_free_image_cb_t &pull, std::shared_ptr<img_t> &image,
                         std::chrono::milliseconds timeout, bool cursor) override {
        if (!allowed()) return capture_e::reinit;
        const auto status = Capture::snapshot(pull, image, timeout, cursor);
        if (!allowed()) {
          image.reset();
          return capture_e::reinit;
        }
        if (status == capture_e::ok && image) {
          if (!std::exchange(got_frame, true)) {
            const std::lock_guard lock {service_wgc.mutex};
            if (service_wgc.owner == this) service_wgc.received_frame = true;
          }
          image->service_generation = admitted;
        } else if (!got_frame && status == capture_e::timeout && clock::now() - started >= 1200ms) {
          aurora::host_service::desktop_access.defer_wgc(admitted, true);
          BOOST_LOG(warning) << "Aurora service WGC timed out waiting 1200 ms for its first frame";
          return capture_e::reinit;
        }
        return status;
      }

    private:
      /** @brief Compare with the same generation policy used by service DDA and transport. */
      bool allowed() const {
        return aurora::host_service::same_desktop(admitted, service_wgc_generation());
      }

      std::uint64_t admitted = 0;  ///< Ordinary desktop generation that opened this backend.
      RECT output_bounds {};  ///< Screen coordinates of the actual captured monitor.
      clock::time_point started;  ///< Start of live acquisition.
      bool got_frame = false;  ///< Whether this instance has delivered a real sample.
    };
  }

  bool service_wgc_enabled() {
    return service_wgc_generation() != 0;
  }

  bool service_wgc_ready() {
    const auto generation = service_wgc_generation();
    const std::lock_guard lock {service_wgc.mutex};
    return service_wgc.owner && service_wgc.received_frame &&
           aurora::host_service::same_desktop(service_wgc.generation, generation);
  }

  bool service_wgc_privacy_verified() {
    const auto generation = service_wgc_generation();
    const std::lock_guard lock {service_wgc.mutex};
    return service_wgc.owner && service_wgc.stage == probe_state::verified &&
           aurora::host_service::same_desktop(service_wgc.generation, generation);
  }

  void set_service_wgc_hide_physical_cursor(bool hide) {
    const std::lock_guard lock {service_wgc.mutex};
    service_wgc.hide_physical_cursor = hide;
    if (service_wgc.cursorless_service_capture) {
      service_wgc.cursorless_service_capture->set_hide_physical_cursor(hide);
    }
  }

  bool wgc_excludes_cursor() {
    const std::lock_guard lock {service_wgc.mutex};
    return service_wgc.cursorless_desktop_capture != nullptr;
  }

  void wgc_capture_t::set_hide_physical_cursor(bool hide) {
    if (service_proxy && excludes_cursor) {
      service_proxy->set_hide_physical_cursor(hide);
    }
  }

  capture_e wgc_capture_t::track_cursor_mode(const std::function<capture_e()> &capture) {
    if (!excludes_cursor) {
      return capture();
    }
    {
      const std::lock_guard lock {service_wgc.mutex};
      if (service_proxy) {
        if (service_wgc.cursorless_service_capture) {
          service_wgc.cursorless_service_capture->set_hide_physical_cursor(false);
        }
        service_wgc.cursorless_service_capture = this;
        set_hide_physical_cursor(service_wgc.hide_physical_cursor);
      } else {
        service_wgc.cursorless_desktop_capture = this;
      }
    }
    const auto detach = util::fail_guard([&] {
      const std::lock_guard lock {service_wgc.mutex};
      if (service_wgc.cursorless_service_capture == this) {
        set_hide_physical_cursor(false);
        service_wgc.cursorless_service_capture = nullptr;
      }
      if (service_wgc.cursorless_desktop_capture == this) {
        service_wgc.cursorless_desktop_capture = nullptr;
      }
    });
    return capture();
  }

  capture_e display_wgc_ram_t::capture(const push_captured_image_cb_t &push, const pull_free_image_cb_t &pull, bool *cursor) {
    return dup.track_cursor_mode([&] { return display_ram_t::capture(push, pull, cursor); });
  }

  capture_e display_wgc_vram_t::capture(const push_captured_image_cb_t &push, const pull_free_image_cb_t &pull, bool *cursor) {
    return dup.track_cursor_mode([&] { return display_vram_t::capture(push, pull, cursor); });
  }

  std::optional<wgc_privacy_probe> begin_wgc_privacy_probe() {
    const auto generation = service_wgc_generation();
    const std::lock_guard lock {service_wgc.mutex};
    if (!service_wgc.owner || !service_wgc.received_frame || service_wgc.stage != probe_state::idle ||
        !aurora::host_service::same_desktop(service_wgc.generation, generation)) return std::nullopt;
    service_wgc.stage = probe_state::paused;
    return wgc_privacy_probe {++service_wgc.id, probe_rectangle(service_wgc.output)};
  }

  bool verify_wgc_privacy_probe(const wgc_privacy_probe &probe, std::chrono::milliseconds timeout, const std::function<bool()> &paint) {
    const auto generation = service_wgc_generation();
    const auto before_paint = composition_time();
    std::unique_lock lock {service_wgc.mutex};
    if (!before_paint || !service_wgc.owner || service_wgc.id != probe.id ||
        service_wgc.stage != probe_state::paused ||
        !aurora::host_service::same_desktop(service_wgc.generation, generation)) return false;
    service_wgc.composed_after = before_paint;
    service_wgc.stage = probe_state::observing;
    lock.unlock();
    if (!paint()) return false;
    lock.lock();
    return service_wgc.changed.wait_for(lock, timeout, [&] {
      return !service_wgc.owner || service_wgc.id != probe.id ||
             service_wgc.generation != generation || service_wgc.stage == probe_state::matched;
    }) && service_wgc.owner && service_wgc.id == probe.id &&
           service_wgc.generation == generation && service_wgc.stage == probe_state::matched;
  }

  bool finish_wgc_privacy_probe(const wgc_privacy_probe &probe, bool verified) {
    const auto generation = service_wgc_generation();
    const auto after_removal = composition_time();
    const std::lock_guard lock {service_wgc.mutex};
    if (!service_wgc.owner || service_wgc.id != probe.id ||
        !aurora::host_service::same_desktop(service_wgc.generation, generation)) return false;
    if (verified && after_removal && service_wgc.stage == probe_state::matched) {
      service_wgc.composed_after = after_removal;
      service_wgc.stage = probe_state::verified;
      return true;
    }
    aurora::host_service::desktop_access.defer_wgc(generation, true);
    BOOST_LOG(warning) << "Aurora service WGC could not verify curtain exclusion; using desktop duplication";
    return false;
  }

  void release_wgc_privacy_probe(const wgc_privacy_probe &probe) {
    const std::lock_guard lock {service_wgc.mutex};
    if (service_wgc.id == probe.id && service_wgc.stage == probe_state::verified) {
      service_wgc.stage = probe_state::idle;
    }
  }

  std::shared_ptr<display_t> open_service_wgc(mem_type_e type, const std::string &name, const ::video::config_t &config) {
    if (!display_device::aurora_service_wgc_available()) return {};
    if (config.dynamicRange) {
      BOOST_LOG(info) << "Aurora service uses desktop duplication for an HDR capture request";
      return {};
    }
    const auto generation = service_wgc_generation();
    if (!generation) return {};
    if (type == mem_type_e::dxgi) {
      auto display = std::make_shared<service_wgc_display_t<display_wgc_vram_t>>();
      if (display->open(generation, name, config)) return display;
    } else if (type == mem_type_e::system) {
      auto display = std::make_shared<service_wgc_display_t<display_wgc_ram_t>>();
      if (display->open(generation, name, config)) return display;
    } else {
      return {};
    }
    if (aurora::host_service::same_desktop(generation, service_wgc_generation())) {
      aurora::host_service::desktop_access.defer_wgc(generation, false);
      BOOST_LOG(warning) << "Aurora service WGC could not open the ordinary desktop; using desktop duplication";
    }
    return {};
  }
#endif

  wgc_capture_t::wgc_capture_t() {
    InitializeConditionVariable(&frame_present_cv);
  }

  wgc_capture_t::~wgc_capture_t() {
#ifdef AURORA_SUNSHINE_HOST
    service_proxy.reset();
#endif
    const auto close = [](const auto &object) {
      try {
        if (object) object.Close();
      } catch (const winrt::hresult_error &e) {
        BOOST_LOG(debug) << "Windows Graphics Capture object already unavailable during close: "sv << e.code();
      }
    };
    close(capture_session);
    close(frame_pool);
    item = nullptr;
    capture_session = nullptr;
    frame_pool = nullptr;
  }

  /** @brief Create matching WGC objects for production capture and the cursor preflight. */
  bool wgc_capture_t::create_session(ID3D11Device *device, HMONITOR monitor, DXGI_FORMAT format) {
    try {
      if (!winrt::GraphicsCaptureSession::IsSupported()) {
        return false;
      }

      dxgi_t dxgi;
      winrt::check_hresult(device->QueryInterface(IID_IDXGIDevice, (void **) &dxgi));
      winrt::com_ptr<::IInspectable> d3d_comhandle;
      winrt::check_hresult(winrt::CreateDirect3D11DeviceFromDXGIDevice(dxgi.get(), d3d_comhandle.put()));
      uwp_device = d3d_comhandle.as<winrt::IDirect3DDevice>();

      auto factory = winrt::get_activation_factory<winrt::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
      winrt::check_hresult(factory->CreateForMonitor(monitor, winrt::guid_of<winrt::IGraphicsCaptureItem>(), winrt::put_abi(item)));
      frame_pool = winrt::Direct3D11CaptureFramePool::CreateFreeThreaded(
        uwp_device, static_cast<winrt::Windows::Graphics::DirectX::DirectXPixelFormat>(format), 2, item.Size()
      );
      capture_session = frame_pool.CreateCaptureSession(item);
      return true;
    } catch (const winrt::hresult_error &e) {
      BOOST_LOG(warning) << "Could not create a Windows Graphics Capture session: [0x"sv << util::hex(e.code()).to_string_view() << ']';
      return false;
    }
  }

  /** @brief Disable WGC cursor composition and require a false readback. */
  bool wgc_capture_t::exclude_cursor() {
    try {
      capture_session.IsCursorCaptureEnabled(false);
      return !capture_session.IsCursorCaptureEnabled();
    } catch (const winrt::hresult_error &) {
      return false;
    }
  }

#ifdef AURORA_SUNSHINE_HOST
  bool wgc_capture_t::can_exclude_cursor(ID3D11Device *device, HMONITOR monitor) {
    wgc_capture_t probe;
    return probe.create_session(device, monitor, DXGI_FORMAT_B8G8R8A8_UNORM) && probe.exclude_cursor();
  }
#endif

  int wgc_capture_t::init(display_base_t *display, const ::video::config_t &config) {
    DXGI_OUTPUT_DESC output_desc {};
    if (FAILED(display->output->GetDesc(&output_desc))) {
      return -1;
    }
#ifdef AURORA_SUNSHINE_HOST
    const bool service = aurora::host_service::active();
    const auto capture_generation = service_wgc_generation();
    if (service && (!capture_generation ||
        (output_desc.Rotation != DXGI_MODE_ROTATION_IDENTITY && output_desc.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED))) {
      return -1;
    }
#endif

    display->capture_format = config.dynamicRange ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
#ifdef AURORA_SUNSHINE_HOST
    if (service) {
      auto proxy = std::make_unique<service_wgc_proxy>();
      if (proxy->init(display, output_desc, display->capture_format, config.aurora_client_cursor) ||
          !aurora::host_service::same_desktop(capture_generation, service_wgc_generation())) {
        return -1;
      }
      excludes_cursor = config.aurora_client_cursor;
      service_proxy = std::move(proxy);
      return 0;
    }
#endif
    if (!create_session(display->device.get(), output_desc.Monitor, display->capture_format)) {
      return -1;
    }
    if (config.aurora_client_cursor && !exclude_cursor()) {
      BOOST_LOG(warning) << "Windows Graphics Capture could not verify the negotiated Aurora cursor mode";
      return -1;
    }
    excludes_cursor = config.aurora_client_cursor;

    try {
      if (winrt::ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsBorderRequired")) {
        capture_session.IsBorderRequired(false);
      } else {
        BOOST_LOG(warning) << "Can't disable colored border around capture area on this version of Windows";
      }
    } catch (winrt::hresult_error &e) {
      BOOST_LOG(warning) << "Screen capture may not be fully supported on this device for this release of Windows: failed to disable border around capture area: [0x"sv << util::hex(e.code()).to_string_view() << ']';
    }
    try {
      if (winrt::ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"MinUpdateInterval")) {
        capture_session.MinUpdateInterval(4ms);  // 250Hz
      } else {
        BOOST_LOG(warning) << "Can't set MinUpdateInterval on this version of Windows";
      }
    } catch (winrt::hresult_error &e) {
      BOOST_LOG(warning) << "Screen capture may be capped to 60fps on this device for this release of Windows: failed to set MinUpdateInterval: [0x"sv << util::hex(e.code()).to_string_view() << ']';
    }
    try {
      frame_pool.FrameArrived({this, &wgc_capture_t::on_frame_arrived});
      capture_session.StartCapture();
    } catch (winrt::hresult_error &e) {
      BOOST_LOG(error) << "Screen capture is not supported on this device for this release of Windows: failed to start capture: [0x"sv << util::hex(e.code()).to_string_view() << ']';
      return -1;
    }
    return 0;
  }

  /**
   * This function runs in a separate thread spawned by the frame pool and is a producer of frames.
   * To maintain parity with the original display interface, this frame will be consumed by the capture thread.
   * Acquire a read-write lock, make the produced frame available to the capture thread, then wake the capture thread.
   */
  void wgc_capture_t::on_frame_arrived(winrt::Direct3D11CaptureFramePool const &sender, winrt::IInspectable const &) {
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame frame {nullptr};
    try {
      frame = sender.TryGetNextFrame();
    } catch (winrt::hresult_error &e) {
      BOOST_LOG(warning) << "Failed to capture frame: "sv << e.code();
      return;
    }
    if (frame != nullptr) {
      AcquireSRWLockExclusive(&frame_lock);
      if (produced_frame) {
        produced_frame.Close();
      }

      produced_frame = frame;
      ReleaseSRWLockExclusive(&frame_lock);
      WakeConditionVariable(&frame_present_cv);
    }
  }

  /**
   * @brief Get the next frame from the producer thread.
   * If not available, the capture thread blocks until one is, or the wait times out.
   */
  capture_e wgc_capture_t::next_frame(std::chrono::milliseconds timeout, ID3D11Texture2D **out, uint64_t &out_time) {
#ifdef AURORA_SUNSHINE_HOST
    if (service_proxy) {
      ID3D11Texture2D *texture_ptr = nullptr;
      std::uint64_t timestamp = 0;
      const auto status = service_proxy->next_frame(timeout, &texture_ptr, timestamp);
      texture2d_t texture {texture_ptr};
      if (status != capture_e::ok) {
        return status;
      }
      if (service_wgc_reader) {
        const auto filtered = filter_service_frame(*texture, static_cast<std::int64_t>(timestamp));
        if (filtered != capture_e::ok) {
          return filtered;
        }
      }
      out_time = timestamp;
      *out = texture.release();
      return capture_e::ok;
    }
#endif
    // this CONSUMER runs in the capture thread
    release_frame();

    AcquireSRWLockExclusive(&frame_lock);
    if (produced_frame == nullptr && SleepConditionVariableSRW(&frame_present_cv, &frame_lock, timeout.count(), 0) == 0) {
      ReleaseSRWLockExclusive(&frame_lock);
      if (GetLastError() == ERROR_TIMEOUT) {
        return capture_e::timeout;
      } else {
        return capture_e::error;
      }
    }
    if (produced_frame) {
      consumed_frame = produced_frame;
      produced_frame = nullptr;
    }
    ReleaseSRWLockExclusive(&frame_lock);
    if (consumed_frame == nullptr) {  // spurious wakeup
      return capture_e::timeout;
    }

    try {
      const auto capture_access = consumed_frame.Surface().as<winrt::IDirect3DDxgiInterfaceAccess>();
      texture2d_t texture;
      if (!capture_access || FAILED(capture_access->GetInterface(IID_ID3D11Texture2D, (void **) &texture)) || !texture) {
        return capture_e::error;
      }
      const auto timestamp = consumed_frame.SystemRelativeTime().count();
      out_time = timestamp;
      *out = texture.release();
      return capture_e::ok;
    } catch (const winrt::hresult_error &e) {
      BOOST_LOG(warning) << "Could not read a Windows Graphics Capture sample: "sv << e.code();
      return capture_e::error;
    }
  }

  capture_e wgc_capture_t::release_frame() {
    if (consumed_frame != nullptr) {
      consumed_frame.Close();
      consumed_frame = nullptr;
    }
    return capture_e::ok;
  }

  int wgc_capture_t::set_cursor_visible(bool x) {
    if (excludes_cursor) {
      return 0;
    }

#ifdef AURORA_SUNSHINE_HOST
    if (service_proxy) {
      service_proxy->set_cursor_visible(x);
      return 0;
    }
#endif
    try {
      if (capture_session.IsCursorCaptureEnabled() != x) {
        capture_session.IsCursorCaptureEnabled(x);
      }
      return 0;
    } catch (winrt::hresult_error &) {
      return -1;
    }
  }

  int display_wgc_ram_t::init(const ::video::config_t &config, const std::string &display_name) {
    if (display_base_t::init(config, display_name) || dup.init(this, config)) {
      return -1;
    }

    texture.reset();
    return 0;
  }

  /**
   * @brief Get the next frame from the Windows.Graphics.Capture API and copy it into a new snapshot texture.
   */
  capture_e display_wgc_ram_t::snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool cursor_visible) {
    HRESULT status;
    texture2d_t src;
    uint64_t frame_qpc;
    dup.set_cursor_visible(cursor_visible);
    auto capture_status = dup.next_frame(timeout, &src, frame_qpc);
    if (capture_status != capture_e::ok) {
      return capture_status;
    }

    auto frame_timestamp = std::chrono::steady_clock::now() - qpc_time_difference(qpc_counter(), frame_qpc);
    D3D11_TEXTURE2D_DESC desc;
    src->GetDesc(&desc);

    // Create the staging texture if it doesn't exist. It should match the source in size and format.
    if (texture == nullptr) {
      capture_format = desc.Format;
      BOOST_LOG(info) << "Capture format ["sv << dxgi_format_to_string(capture_format) << ']';

      D3D11_TEXTURE2D_DESC t {};
      t.Width = width;
      t.Height = height;
      t.MipLevels = 1;
      t.ArraySize = 1;
      t.SampleDesc.Count = 1;
      t.Usage = D3D11_USAGE_STAGING;
      t.Format = capture_format;
      t.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

      auto status = device->CreateTexture2D(&t, nullptr, &texture);

      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to create staging texture [0x"sv << util::hex(status).to_string_view() << ']';
        return capture_e::error;
      }
    }

    // It's possible for our display enumeration to race with mode changes and result in
    // mismatched image pool and desktop texture sizes. If this happens, just reinit again.
    if (desc.Width != width || desc.Height != height) {
      BOOST_LOG(info) << "Capture size changed ["sv << width << 'x' << height << " -> "sv << desc.Width << 'x' << desc.Height << ']';
      return capture_e::reinit;
    }
    // It's also possible for the capture format to change on the fly. If that happens,
    // reinitialize capture to try format detection again and create new images.
    if (capture_format != desc.Format) {
      BOOST_LOG(info) << "Capture format changed ["sv << dxgi_format_to_string(capture_format) << " -> "sv << dxgi_format_to_string(desc.Format) << ']';
      return capture_e::reinit;
    }

    // Copy from GPU to CPU
    device_ctx->CopyResource(texture.get(), src.get());

    if (!pull_free_image_cb(img_out)) {
      return capture_e::interrupted;
    }
    auto img = (img_t *) img_out.get();

    // Map the staging texture for CPU access (making it inaccessible for the GPU)
    if (FAILED(status = device_ctx->Map(texture.get(), 0, D3D11_MAP_READ, 0, &img_info))) {
      BOOST_LOG(error) << "Failed to map texture [0x"sv << util::hex(status).to_string_view() << ']';

      return capture_e::error;
    }

    // Now that we know the capture format, we can finish creating the image
    if (complete_img(img, false)) {
      device_ctx->Unmap(texture.get(), 0);
      img_info.pData = nullptr;
      return capture_e::error;
    }

    std::copy_n((std::uint8_t *) img_info.pData, height * img_info.RowPitch, (std::uint8_t *) img->data);

    // Unmap the staging texture to allow GPU access again
    device_ctx->Unmap(texture.get(), 0);
    img_info.pData = nullptr;

    if (img) {
      img->frame_timestamp = frame_timestamp;
    }

    return capture_e::ok;
  }

  capture_e display_wgc_ram_t::release_snapshot() {
    return dup.release_frame();
  }
}  // namespace platf::dxgi

#ifdef AURORA_SUNSHINE_HOST
namespace platf {
  bool aurora_can_exclude_client_cursor(const std::string &display_name) {
    if (aurora::host_service::active()) {
      return display_device::aurora_service_wgc_available();
    }
    if (!display_device::aurora_wgc_capture_selected()) {
      return false;
    }

    const auto apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(apartment) && apartment != RPC_E_CHANGED_MODE) {
      return false;
    }
    auto uninitialize = util::fail_guard([apartment] {
      if (SUCCEEDED(apartment)) {
        CoUninitialize();
      }
    });

    const auto output_name = utf_utils::from_utf8(display_name);
    const auto adapter_name = utf_utils::from_utf8(config::video.adapter_name);
    dxgi::factory1_t factory;
    if (FAILED(CreateDXGIFactory1(IID_IDXGIFactory1, (void **) &factory))) {
      return false;
    }

    dxgi::adapter_t adapter;
    for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, &adapter)); ++i, adapter.reset()) {
      DXGI_ADAPTER_DESC1 adapter_desc {};
      if (FAILED(adapter->GetDesc1(&adapter_desc)) ||
          (!adapter_name.empty() && adapter_name != adapter_desc.Description)) {
        continue;
      }

      dxgi::output_t output;
      for (UINT j = 0; SUCCEEDED(adapter->EnumOutputs(j, &output)); ++j, output.reset()) {
        DXGI_OUTPUT_DESC desc {};
        if (FAILED(output->GetDesc(&desc)) || !desc.AttachedToDesktop ||
            (!output_name.empty() && output_name != desc.DeviceName)) {
          continue;
        }

        dxgi::device_t device;
        return SUCCEEDED(D3D11CreateDevice(
                 adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, dxgi::D3D11_CREATE_DEVICE_FLAGS,
                 nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr
               )) &&
               dxgi::wgc_capture_t::can_exclude_cursor(device.get(), desc.Monitor);
      }
    }
    return false;
  }
}  // namespace platf
#endif
