/**
 * @file src/aurora_cursor_shape.h
 * @brief Aurora cursor bitmap conversion, wire format, and stream-scoped sampling.
 */
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace aurora::cursor_shape {
  inline constexpr std::uint16_t max_dimension = 256;  ///< Largest supported cursor width or height in pixels.
  inline constexpr std::uint16_t max_dpi = 768;  ///< Maximum DPI described by the extended wire format.

  /** @brief A published cursor snapshot with tightly packed, top-down RGBA8888 pixels. */
  struct shape_t {
    std::uint64_t seq = 0;  ///< Monotonic publication sequence.
    bool visible = false;  ///< Whether the host cursor should be shown.
    std::uint64_t shape_id = 0;  ///< Content hash of a visible cursor.
    std::uint16_t width = 0;  ///< Bitmap width in pixels.
    std::uint16_t height = 0;  ///< Bitmap height in pixels.
    std::uint16_t hot_x = 0;  ///< Horizontal hotspot in pixels.
    std::uint16_t hot_y = 0;  ///< Vertical hotspot in pixels.
    std::uint16_t dpi = 96;  ///< Display DPI associated with the bitmap.
    std::vector<std::uint8_t> rgba;  ///< Pixel bytes in RGBA channel order.
  };

  /**
   * @brief Hash five little-endian 16-bit fields followed by the pixel bytes using 64-bit FNV-1a.
   * @param width Bitmap width in pixels.
   * @param height Bitmap height in pixels.
   * @param hot_x Horizontal hotspot in pixels.
   * @param hot_y Vertical hotspot in pixels.
   * @param dpi Display DPI associated with the bitmap.
   * @param rgba Top-down RGBA8888 pixels.
   * @return The content hash.
   */
  std::uint64_t compute_shape_id(std::uint16_t width, std::uint16_t height, std::uint16_t hot_x, std::uint16_t hot_y, std::uint16_t dpi, std::span<const std::uint8_t> rgba);

  /**
   * @brief Format the content hash as exactly 16 lowercase hexadecimal characters.
   * @param id The cursor's content hash.
   * @return The wire identifier.
   */
  std::string format_shape_id(std::uint64_t id);

  /**
   * @brief Convert a color cursor, using its AND mask when the bitmap has no alpha.
   * @param width Bitmap width in pixels.
   * @param height Bitmap height in pixels.
   * @param bgra Top-down tightly packed BGRA8888 pixels.
   * @param mask_bits Top-down AND-mask rows, most significant bit first.
   * @param mask_stride Bytes per mask row, including padding.
   * @param out_rgba Receives tightly packed RGBA8888 pixels on success.
   * @return Whether the supplied bitmap and any required mask were valid.
   */
  bool convert_bgra_with_mask_to_rgba(std::uint16_t width, std::uint16_t height, std::span<const std::uint8_t> bgra, std::span<const std::uint8_t> mask_bits, std::size_t mask_stride, std::vector<std::uint8_t> &out_rgba);

  /**
   * @brief Convert a monochrome cursor, approximating inversion with a dark core and white outline.
   * @param width Bitmap width in pixels.
   * @param height Bitmap height in pixels.
   * @param and_bits Top-down AND-mask rows, most significant bit first.
   * @param xor_bits Top-down XOR-mask rows, most significant bit first.
   * @param stride Bytes per row of either mask, including padding.
   * @param out_rgba Receives tightly packed RGBA8888 pixels on success.
   * @return Whether both masks were valid.
   */
  bool convert_monochrome_mask_to_rgba(std::uint16_t width, std::uint16_t height, std::span<const std::uint8_t> and_bits, std::span<const std::uint8_t> xor_bits, std::size_t stride, std::vector<std::uint8_t> &out_rgba);

  /**
   * @brief Encode cursor pixels as standard Base64 of a zlib stream.
   * @param rgba Raw RGBA8888 pixels.
   * @return The encoded bytes, or an empty string on failure.
   */
  std::string encode_rgba_zlib_base64(std::span<const std::uint8_t> rgba);

  /**
   * @brief Serialize the smallest response for the client's sequence and bitmap cache.
   * @param shape Current cursor snapshot.
   * @param since Sequence last received by the client.
   * @param cached_ids Content hashes already cached by the client.
   * @return The JSON body, or an empty string if an uncached bitmap could not be encoded.
   */
  std::string serialize_json(const shape_t &shape, std::uint64_t since, const std::vector<std::string> &cached_ids);

  /** @brief Fit the current bitmap to the limits of clients without extended cursor support. */
  shape_t legacy_shape(shape_t shape);

  /** @brief Optional parameters accepted by the cursor endpoint. */
  struct query_t {
    std::uint64_t since = 0;  ///< Last sequence received by the client.
    std::uint32_t wait_ms = 0;  ///< Maximum wait time in milliseconds.
    std::vector<std::string> cached_ids;  ///< Bitmap identifiers already cached by the client.
  };

  /**
   * @brief Parse a URL query string with an optional bounded cursor cache list.
   * @param query Raw query string without the leading question mark.
   * @return Parsed parameters, or no value for malformed or duplicate parameters.
   */
  std::optional<query_t> parse_query(std::string_view query);

  /**
   * @brief Start or stop the background cursor sampler.
   * @param active Whether at least one streaming session is running.
   */
  void set_session_active(bool active);

  /**
   * @brief Wait for a new cursor sequence while the request still belongs to the active session.
   * @param since Sequence last received by the client.
   * @param wait Maximum time to wait.
   * @param still_authorized Rechecks the request's ownership outside the tracker lock.
   * @return A snapshot, or a default value if authorization or sampling ended.
   */
  shape_t wait_for_update(std::uint64_t since, std::chrono::milliseconds wait, const std::function<bool()> &still_authorized);

#if defined(__APPLE__) && defined(AURORA_SUNSHINE_HOST)
  /**
   * @brief Schedule a cursor read on the AppKit thread.
   * @param publish Receives the sampled cursor after the read completes.
   */
  void sample_macos(std::function<void(shape_t)> publish);
#endif
}  // namespace aurora::cursor_shape
