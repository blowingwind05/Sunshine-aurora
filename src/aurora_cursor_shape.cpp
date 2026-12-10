/**
 * @file src/aurora_cursor_shape.cpp
 * @brief Cursor pixel conversion, wire encoding, and demand-limited host sampling.
 */
#include "aurora_cursor_shape.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <thread>

#include <zlib.h>

#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
  #include <bit>
  #include <memory>

  #include "platform/windows/aurora_capture_desktop.h"
#elif defined(__APPLE__) && defined(AURORA_SUNSHINE_HOST)
  #include <future>
#endif

namespace aurora::cursor_shape {
  namespace {
    using namespace std::chrono_literals;

    constexpr std::string_view hex_digits = "0123456789abcdef";  ///< Canonical cursor ID alphabet.
    constexpr std::uint32_t max_wait_ms = 2500;  ///< Upper limit on a client long poll.
    constexpr std::size_t max_cached_ids = 32;  ///< Maximum number of cache identifiers per request.

    /** @brief Check the protocol's cursor dimension limits. */
    bool valid_dimensions(unsigned width, unsigned height) {
      return width && height && width <= max_dimension && height <= max_dimension;
    }

    /** @brief Check that every row contains its pixel bits and that the full mask fits. */
    bool valid_mask(unsigned width, unsigned height, std::span<const std::uint8_t> mask, std::size_t stride) {
      return stride >= (width + 7) / 8 && mask.size() / stride >= height;
    }

    /** @brief Read a GDI mask pixel, starting with the high bit of each byte. */
    bool mask_pixel(std::span<const std::uint8_t> bits, std::size_t stride, unsigned x, unsigned y) {
      return (bits[y * stride + x / 8] & (0x80u >> (x % 8))) != 0;
    }

    /** @brief Decode URL escaping inside a single query parameter component. */
    std::optional<std::string> decode_component(std::string_view raw) {
      std::string decoded;
      decoded.reserve(raw.size());
      const auto hex_value = [](char digit) {
        if (digit >= 'A' && digit <= 'F') {
          digit += 'a' - 'A';
        }
        return hex_digits.find(digit);
      };
      while (!raw.empty()) {
        if (raw.front() != '%') {
          decoded += raw.front();
          raw.remove_prefix(1);
          continue;
        }
        if (raw.size() < 3) {
          return std::nullopt;
        }
        const auto high = hex_value(raw[1]);
        const auto low = hex_value(raw[2]);
        if (high == std::string_view::npos || low == std::string_view::npos) {
          return std::nullopt;
        }
        decoded += static_cast<char>(high * 16 + low);
        raw.remove_prefix(3);
      }
      return decoded;
    }

    /** @brief Parse a decimal unsigned integer and require the entire value to match. */
    template<class Integer>
    bool parse_decimal(std::string_view text, Integer &value) {
      const auto end = text.data() + text.size();
      const auto result = std::from_chars(text.data(), end, value);
      return result.ec == std::errc {} && result.ptr == end;
    }

    /** @brief Parse a comma-separated list of canonical hexadecimal cursor IDs. */
    bool parse_cached(std::string_view text, std::vector<std::string> &ids) {
      while (!text.empty()) {
        const auto separator = text.find(',');
        const auto id = text.substr(0, separator);
        if (ids.size() == max_cached_ids || id.size() != 16 || id.find_first_not_of(hex_digits) != std::string_view::npos) {
          return false;
        }
        ids.emplace_back(id);
        if (separator == std::string_view::npos) {
          return true;
        }
        text.remove_prefix(separator + 1);
        if (text.empty()) {
          return false;
        }
      }
      return true;
    }

#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
    /** @brief Read a GDI bitmap in top-down order with the requested DIB pixel format. */
    std::vector<std::uint8_t> read_bitmap(HDC dc, HBITMAP bitmap, unsigned width, unsigned rows, WORD bits_per_pixel) {
      struct {
        BITMAPINFOHEADER header;
        RGBQUAD palette[2];
      } info {};
      info.header.biSize = sizeof(info.header);
      info.header.biWidth = static_cast<LONG>(width);
      info.header.biHeight = -static_cast<LONG>(rows);
      info.header.biPlanes = 1;
      info.header.biBitCount = bits_per_pixel;
      info.header.biCompression = BI_RGB;
      const auto stride = ((width * bits_per_pixel + 31) / 32) * 4;
      std::vector<std::uint8_t> pixels(stride * rows);
      if (GetDIBits(dc, bitmap, 0, rows, pixels.data(), reinterpret_cast<BITMAPINFO *>(&info), DIB_RGB_COLORS) != static_cast<int>(rows)) {
        return {};
      }
      return pixels;
    }

    /** @brief Read and validate the color or monochrome bitmap of a system cursor. */
    shape_t read_cursor(HCURSOR cursor, std::uint16_t dpi) {
      ICONINFO icon {};
      if (!GetIconInfo(cursor, &icon)) {
        return {};
      }
      const std::unique_ptr<std::remove_pointer_t<HBITMAP>, decltype(&DeleteObject)> color {icon.hbmColor, DeleteObject};
      const std::unique_ptr<std::remove_pointer_t<HBITMAP>, decltype(&DeleteObject)> mask {icon.hbmMask, DeleteObject};
      const HBITMAP source = color ? color.get() : mask.get();
      BITMAP bitmap {};
      if (!source || GetObjectW(source, sizeof(bitmap), &bitmap) != sizeof(bitmap) ||
          (!color && bitmap.bmHeight % 2 != 0)) {
        return {};
      }
      const auto height = color ? bitmap.bmHeight : bitmap.bmHeight / 2;
      if (!valid_dimensions(bitmap.bmWidth, height)) {
        return {};
      }
      const std::unique_ptr<std::remove_pointer_t<HDC>, decltype(&DeleteDC)> dc {CreateCompatibleDC(nullptr), DeleteDC};
      if (!dc) {
        return {};
      }
      shape_t result;
      result.width = static_cast<std::uint16_t>(bitmap.bmWidth);
      result.height = static_cast<std::uint16_t>(height);
      result.hot_x = static_cast<std::uint16_t>(std::min<DWORD>(icon.xHotspot, result.width - 1));
      result.hot_y = static_cast<std::uint16_t>(std::min<DWORD>(icon.yHotspot, result.height - 1));
      result.dpi = dpi;
      const auto stride = ((result.width + 31u) / 32) * 4;
      if (color) {
        const auto bgra = read_bitmap(dc.get(), color.get(), result.width, result.height, 32);
        BITMAP mask_info {};
        std::vector<std::uint8_t> and_bits;
        if (mask && GetObjectW(mask.get(), sizeof(mask_info), &mask_info) == sizeof(mask_info) &&
            mask_info.bmWidth == result.width && mask_info.bmHeight == result.height) {
          and_bits = read_bitmap(dc.get(), mask.get(), result.width, result.height, 1);
        }
        result.visible = convert_bgra_with_mask_to_rgba(result.width, result.height, bgra, and_bits, stride, result.rgba);
      } else {
        const auto bits = read_bitmap(dc.get(), mask.get(), result.width, 2 * result.height, 1);
        const auto plane_size = stride * result.height;
        if (bits.size() == 2 * plane_size) {
          const std::span<const std::uint8_t> planes {bits};
          result.visible = convert_monochrome_mask_to_rgba(result.width, result.height, planes.first(plane_size), planes.last(plane_size), stride, result.rgba);
        }
      }
      return result;
    }

    /** @brief Sample the cursor and reuse the last bitmap across unchanged handle and DPI readings. */
    class windows_sampler {
    public:
      /** @brief Use monitor DPI on the sampling thread, without a static Shcore import. */
      windows_sampler() {
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        if (shcore) {
          get_dpi = std::bit_cast<get_monitor_dpi>(GetProcAddress(shcore, "GetDpiForMonitor"));
        }
      }

      /** @brief Unload the monitor DPI provider. */
      ~windows_sampler() {
        if (shcore) {
          FreeLibrary(shcore);
        }
      }

      /** @brief Publish a changed cursor bitmap or visibility state when needed. */
      std::optional<shape_t> sample() {
        if (aurora::host_service::active()) {
          std::optional<shape_t> result;
          if (!aurora::host_service::ordinary_desktop_allowed() ||
              FAILED(platf::capture_desktop::on_input_desktop([&] {
                result = sample_bound_desktop();
                return S_OK;
              })) ||
              !aurora::host_service::ordinary_desktop_allowed()) {
            return hide();
          }
          return result;
        }
        return sample_bound_desktop();
      }

    private:
      /** @brief Clear any cached handle and emit a hidden cursor. */
      shape_t hide() {
        last_cursor = nullptr;
        return {};
      }

      /** @brief Read effective DPI for the cursor monitor, falling back to system or default DPI. */
      std::uint16_t monitor_dpi(HMONITOR monitor) const {
        UINT x = 0, y = 0;
        if (!get_dpi || !monitor || FAILED(get_dpi(monitor, 0, &x, &y))) {
          x = GetDpiForSystem();
        }
        return static_cast<std::uint16_t>(std::clamp(x ? x : 96u, 72u, static_cast<unsigned>(max_dpi)));
      }

      /** @brief Sample from the desktop bound to the calling thread. */
      std::optional<shape_t> sample_bound_desktop() {
        CURSORINFO info {};
        info.cbSize = sizeof(info);
        if (!GetCursorInfo(&info) || !(info.flags & CURSOR_SHOWING) || !info.hCursor) {
          return hide();
        }
        const auto monitor = MonitorFromPoint(info.ptScreenPos, MONITOR_DEFAULTTONEAREST);
        const auto now = std::chrono::steady_clock::now();
        if (monitor != last_monitor || info.hCursor != last_cursor || now >= next_dpi_check) {
          last_monitor = monitor;
          dpi = monitor_dpi(monitor);
          next_dpi_check = now + 250ms;
        }
        if (info.hCursor == last_cursor && dpi == last_bitmap_dpi) {
          return std::nullopt;
        }
        auto shape = read_cursor(info.hCursor, dpi);
        if (!shape.visible) {
          return hide();
        }
        last_cursor = info.hCursor;
        last_bitmap_dpi = dpi;
        return shape;
      }

      using get_monitor_dpi = HRESULT(WINAPI *)(HMONITOR, int, UINT *, UINT *);
      HMODULE shcore = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);  ///< Optional per-monitor DPI provider.
      get_monitor_dpi get_dpi = nullptr;  ///< Dynamically resolved GetDpiForMonitor.
      HCURSOR last_cursor = nullptr;  ///< Last successfully sampled visible cursor handle.
      HMONITOR last_monitor = nullptr;  ///< Monitor used for the last DPI query.
      std::uint16_t dpi = 96;  ///< Latest DPI for the cursor's monitor.
      std::uint16_t last_bitmap_dpi = 0;  ///< DPI used for the cached bitmap.
      std::chrono::steady_clock::time_point next_dpi_check {};  ///< Deadline to refresh DPI on the same monitor.
    };
#endif

    /** @brief Own the sampler and the current cursor snapshot shared by HTTPS requests. */
    struct tracker_t {
      std::mutex lifecycle;  ///< Serializes starting and joining the sampler.
      std::mutex mutex;  ///< Protects the published cursor and active flag.
      std::condition_variable changed;  ///< Wakes waiters on publication or stream shutdown.
      bool active = false;  ///< Whether streaming currently allows sampling.
      shape_t current {.seq = 1, .rgba = {}};  ///< Sequence one represents the initial hidden cursor.
      std::jthread worker;  ///< Joins before the remaining state is destroyed.

      /** @brief Publish only changes to visibility or bitmap content. */
      void publish(shape_t shape) {
        if (shape.visible) {
          shape.shape_id = compute_shape_id(shape.width, shape.height, shape.hot_x, shape.hot_y, shape.dpi, shape.rgba);
        } else {
          shape = {};
        }
        const std::lock_guard lock {mutex};
        if (active && (shape.visible != current.visible || shape.shape_id != current.shape_id)) {
          shape.seq = current.seq + 1;
          current = std::move(shape);
          changed.notify_all();
        }
      }

      /** @brief Poll the supported platform every 16 ms until the session ends. */
      void sample(std::stop_token stop) {
#if defined(_WIN32) && defined(AURORA_SUNSHINE_HOST)
        windows_sampler sampler;
        while (!stop.stop_requested()) {
          if (auto shape = sampler.sample()) {
            publish(std::move(*shape));
          }
          std::this_thread::sleep_for(16ms);
        }
#elif defined(__APPLE__) && defined(AURORA_SUNSHINE_HOST)
        std::future<shape_t> pending;
        while (!stop.stop_requested()) {
          if (pending.valid() && pending.wait_for(0ms) == std::future_status::ready) {
            publish(pending.get());
          }
          if (!pending.valid()) {
            auto result = std::make_shared<std::promise<shape_t>>();
            pending = result->get_future();
            sample_macos([result](shape_t shape) { result->set_value(std::move(shape)); });
          }
          std::this_thread::sleep_for(16ms);
        }
#else
        (void) stop;
#endif
      }
    };

    /** @brief Access the single cursor tracker for the process. */
    tracker_t &tracker() {
      static tracker_t state;
      return state;
    }
  }  // namespace

  std::uint64_t compute_shape_id(std::uint16_t width, std::uint16_t height, std::uint16_t hot_x, std::uint16_t hot_y, std::uint16_t dpi, std::span<const std::uint8_t> rgba) {
    std::uint64_t hash = 14695981039346656037ull;
    const auto append = [&](std::uint8_t byte) {
      hash = (hash ^ byte) * 1099511628211ull;
    };
    for (const auto field : {width, height, hot_x, hot_y, dpi}) {
      append(static_cast<std::uint8_t>(field));
      append(static_cast<std::uint8_t>(field >> 8));
    }
    for (const auto byte : rgba) {
      append(byte);
    }
    return hash;
  }

  std::string format_shape_id(std::uint64_t id) {
    std::string result(16, '0');
    for (auto digit = result.rbegin(); digit != result.rend(); ++digit, id >>= 4) {
      *digit = hex_digits[id & 0xf];
    }
    return result;
  }

  bool convert_bgra_with_mask_to_rgba(std::uint16_t width, std::uint16_t height, std::span<const std::uint8_t> bgra, std::span<const std::uint8_t> mask_bits, std::size_t mask_stride, std::vector<std::uint8_t> &out_rgba) {
    if (!valid_dimensions(width, height) || bgra.size() != std::size_t {width} * height * 4) {
      return false;
    }
    bool has_alpha = false;
    for (std::size_t i = 3; i < bgra.size(); i += 4) {
      has_alpha |= bgra[i] != 0;
    }
    if (!has_alpha && !valid_mask(width, height, mask_bits, mask_stride)) {
      return false;
    }
    std::vector<std::uint8_t> rgba(bgra.size());
    for (unsigned y = 0; y < height; ++y) {
      for (unsigned x = 0; x < width; ++x) {
        const auto i = (y * width + x) * 4;
        rgba[i] = bgra[i + 2];
        rgba[i + 1] = bgra[i + 1];
        rgba[i + 2] = bgra[i];
        rgba[i + 3] = has_alpha ? bgra[i + 3] : (mask_pixel(mask_bits, mask_stride, x, y) ? 0 : 255);
      }
    }
    out_rgba = std::move(rgba);
    return true;
  }

  bool convert_monochrome_mask_to_rgba(std::uint16_t width, std::uint16_t height, std::span<const std::uint8_t> and_bits, std::span<const std::uint8_t> xor_bits, std::size_t stride, std::vector<std::uint8_t> &out_rgba) {
    if (!valid_dimensions(width, height) || !valid_mask(width, height, and_bits, stride) || !valid_mask(width, height, xor_bits, stride)) {
      return false;
    }
    std::vector<std::uint8_t> rgba(std::size_t {width} * height * 4);
    const auto paint = [&](unsigned x, unsigned y, std::uint8_t gray) {
      const auto i = (y * width + x) * 4;
      std::fill_n(rgba.begin() + i, 3, gray);
      rgba[i + 3] = 255;
    };
    const auto inverted = [&](unsigned x, unsigned y) {
      return mask_pixel(and_bits, stride, x, y) && mask_pixel(xor_bits, stride, x, y);
    };
    for (unsigned y = 0; y < height; ++y) {
      for (unsigned x = 0; x < width; ++x) {
        const bool and_bit = mask_pixel(and_bits, stride, x, y);
        const bool xor_bit = mask_pixel(xor_bits, stride, x, y);
        if (xor_bit || !and_bit) {
          paint(x, y, xor_bit ? (and_bit ? 20 : 255) : 0);
        }
      }
    }
    for (unsigned y = 0; y < height; ++y) {
      for (unsigned x = 0; x < width; ++x) {
        if (rgba[(y * width + x) * 4 + 3] == 0 &&
            ((x > 0 && inverted(x - 1, y)) || (x + 1 < width && inverted(x + 1, y)) ||
             (y > 0 && inverted(x, y - 1)) || (y + 1 < height && inverted(x, y + 1)))) {
          paint(x, y, 255);
        }
      }
    }
    out_rgba = std::move(rgba);
    return true;
  }

  shape_t legacy_shape(shape_t shape) {
    constexpr unsigned legacy_edge = 128;
    if (!shape.visible) return shape;
    const auto edge = std::max<unsigned>(shape.width, shape.height);
    if (edge > legacy_edge) {
      const auto width = std::max(1u, shape.width * legacy_edge / edge);
      const auto height = std::max(1u, shape.height * legacy_edge / edge);
      std::vector<std::uint8_t> pixels(width * height * 4);
      for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width; ++x) {
          const auto source = (y * shape.height / height * shape.width + x * shape.width / width) * 4;
          std::copy_n(shape.rgba.data() + source, 4, pixels.data() + (y * width + x) * 4);
        }
      }
      shape.hot_x = static_cast<std::uint16_t>(shape.hot_x * width / shape.width);
      shape.hot_y = static_cast<std::uint16_t>(shape.hot_y * height / shape.height);
      shape.width = static_cast<std::uint16_t>(width);
      shape.height = static_cast<std::uint16_t>(height);
      shape.dpi = static_cast<std::uint16_t>(std::max(72u, shape.dpi * legacy_edge / edge));
      shape.rgba = std::move(pixels);
    }
    shape.dpi = std::min<std::uint16_t>(shape.dpi, 384);
    shape.shape_id = compute_shape_id(shape.width, shape.height, shape.hot_x, shape.hot_y, shape.dpi, shape.rgba);
    return shape;
  }

  std::string encode_rgba_zlib_base64(std::span<const std::uint8_t> rgba) {
    if (rgba.size() > std::size_t {max_dimension} * max_dimension * 4) {
      return {};
    }
    const auto size = static_cast<uLong>(rgba.size());
    auto compressed_size = compressBound(size);
    std::vector<std::uint8_t> compressed(compressed_size);
    if (compress2(compressed.data(), &compressed_size, rgba.data(), size, Z_BEST_SPEED) != Z_OK) {
      return {};
    }
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string encoded;
    encoded.reserve(((compressed_size + 2) / 3) * 4);
    for (std::size_t i = 0; i < compressed_size; i += 3) {
      const bool second = i + 1 < compressed_size;
      const bool third = i + 2 < compressed_size;
      const auto value = (std::uint32_t {compressed[i]} << 16) |
                         (second ? std::uint32_t {compressed[i + 1]} << 8 : 0) |
                         (third ? compressed[i + 2] : 0);
      encoded += alphabet[(value >> 18) & 0x3f];
      encoded += alphabet[(value >> 12) & 0x3f];
      encoded += second ? alphabet[(value >> 6) & 0x3f] : '=';
      encoded += third ? alphabet[value & 0x3f] : '=';
    }
    return encoded;
  }

  std::string serialize_json(const shape_t &shape, std::uint64_t since, const std::vector<std::string> &cached_ids) {
    auto json = "{\"seq\":" + std::to_string(shape.seq);
    if (shape.seq == since) {
      return json + ",\"unchanged\":true}";
    }
    if (!shape.visible) {
      return json + ",\"visible\":false}";
    }
    const auto id = format_shape_id(shape.shape_id);
    json += ",\"visible\":true,\"shapeId\":\"" + id + '"';
    if (std::ranges::find(cached_ids, id) != cached_ids.end()) {
      return json + '}';
    }
    if (!valid_dimensions(shape.width, shape.height) || shape.hot_x >= shape.width || shape.hot_y >= shape.height ||
        shape.dpi < 72 || shape.dpi > max_dpi || shape.rgba.size() != std::size_t {shape.width} * shape.height * 4) {
      return {};
    }
    const auto encoded = encode_rgba_zlib_base64(shape.rgba);
    if (encoded.empty()) {
      return {};
    }
    return json + ",\"width\":" + std::to_string(shape.width) + ",\"height\":" + std::to_string(shape.height) +
           ",\"hotX\":" + std::to_string(shape.hot_x) + ",\"hotY\":" + std::to_string(shape.hot_y) +
           ",\"dpi\":" + std::to_string(shape.dpi) + ",\"rgbaZlibBase64\":\"" + encoded + "\"}";
  }

  std::optional<query_t> parse_query(std::string_view query) {
    if (query.size() > 2048) {
      return std::nullopt;
    }
    query_t result;
    bool since = false, wait = false, cached = false;
    while (!query.empty()) {
      const auto separator = query.find('&');
      const auto field = query.substr(0, separator);
      const auto equal = field.find('=');
      if (equal == std::string_view::npos) {
        return std::nullopt;
      }
      const auto name = decode_component(field.substr(0, equal));
      const auto value = decode_component(field.substr(equal + 1));
      if (!value) {
        return std::nullopt;
      }
      if (name == "since" && !since && parse_decimal(*value, result.since)) {
        since = true;
      } else if (name == "wait" && !wait && parse_decimal(*value, result.wait_ms)) {
        wait = true;
      } else if (name == "cached" && !cached && parse_cached(*value, result.cached_ids)) {
        cached = true;
      } else {
        return std::nullopt;
      }
      if (separator == std::string_view::npos) {
        break;
      }
      query.remove_prefix(separator + 1);
      if (query.empty()) {
        return std::nullopt;
      }
    }
    result.wait_ms = std::min(result.wait_ms, max_wait_ms);
    return result;
  }

  void set_session_active(bool active) {
    auto &state = tracker();
    const std::lock_guard lifecycle {state.lifecycle};
    {
      const std::lock_guard lock {state.mutex};
      if (state.active == active) {
        return;
      }
      if (active) {
        state.worker = std::jthread([&state](std::stop_token stop) { state.sample(stop); });
      } else if (state.current.visible) {
        state.current = {.seq = state.current.seq + 1, .rgba = {}};
      }
      state.active = active;
      state.changed.notify_all();
    }
    if (!active) {
      state.worker.request_stop();
      state.worker.join();
    }
  }

  shape_t wait_for_update(std::uint64_t since, std::chrono::milliseconds wait, const std::function<bool()> &still_authorized) {
    auto &state = tracker();
    const auto deadline = std::chrono::steady_clock::now() + std::clamp(wait, 0ms, std::chrono::milliseconds {max_wait_ms});
    while (still_authorized()) {
      std::unique_lock lock {state.mutex};
      if (!state.active) {
        return {};
      }
      const auto now = std::chrono::steady_clock::now();
      if (state.current.seq != since || now >= deadline) {
        return state.current;
      }
      state.changed.wait_until(lock, std::min(deadline, now + 50ms), [&] {
        return !state.active || state.current.seq != since;
      });
    }
    return {};
  }
}  // namespace aurora::cursor_shape
