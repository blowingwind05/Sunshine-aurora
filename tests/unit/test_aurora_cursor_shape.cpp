/**
 * @file tests/unit/test_aurora_cursor_shape.cpp
 * @brief Tests for cursor mask conversion, content IDs, and the long-poll wire format.
 */
#if defined(AURORA_SUNSHINE_HOST) && (defined(_WIN32) || defined(__APPLE__))

  #include <array>
  #include <limits>

  #include <gtest/gtest.h>

  #include "src/aurora_cursor_shape.h"

namespace {
  namespace cursor = aurora::cursor_shape;
  using namespace std::chrono_literals;

  /** @brief Fix the hash's byte order, field order, and canonical lowercase formatting. */
  TEST(AuroraCursorShape, HashesLittleEndianMetadataAndRgba) {
    constexpr std::array<std::uint8_t, 4> rgba {1, 2, 3, 255};
    const auto hash = cursor::compute_shape_id(1, 1, 0, 0, 96, rgba);
    EXPECT_EQ(hash, 0x604e9c3f717a8e9cull);
    EXPECT_EQ(cursor::format_shape_id(hash), "604e9c3f717a8e9c");
    EXPECT_EQ(cursor::format_shape_id(0xabc), "0000000000000abc");
    EXPECT_EQ(cursor::format_shape_id(std::numeric_limits<std::uint64_t>::max()), "ffffffffffffffff");
    for (const auto &fields : {std::array {2, 1, 0, 0, 96}, std::array {1, 2, 0, 0, 96},
                               std::array {1, 1, 1, 0, 96}, std::array {1, 1, 0, 1, 96}, std::array {1, 1, 0, 0, 192}}) {
      EXPECT_NE(cursor::compute_shape_id(fields[0], fields[1], fields[2], fields[3], fields[4], rgba), hash);
    }
    EXPECT_NE(cursor::compute_shape_id(1, 1, 0, 0, 96, std::array<std::uint8_t, 4> {3, 2, 1, 255}), hash);
  }

  /** @brief Preserve original alpha and ignore the mask when any BGRA pixel has alpha. */
  TEST(AuroraCursorShape, ConvertsColorWithOriginalAlpha) {
    constexpr std::array<std::uint8_t, 8> bgra {9, 8, 7, 0, 6, 5, 4, 128};
    std::vector<std::uint8_t> rgba;
    ASSERT_TRUE(cursor::convert_bgra_with_mask_to_rgba(2, 1, bgra, {}, 0, rgba));
    EXPECT_EQ(rgba, (std::vector<std::uint8_t> {7, 8, 9, 0, 4, 5, 6, 128}));
  }

  /** @brief Apply padded, high-bit-first AND rows when all original alpha bytes are zero. */
  TEST(AuroraCursorShape, DerivesMissingAlphaFromPaddedMaskRows) {
    constexpr std::array<std::uint8_t, 16> bgra {3, 2, 1, 0, 6, 5, 4, 0, 9, 8, 7, 0, 12, 11, 10, 0};
    constexpr std::array<std::uint8_t, 8> mask {0x40, 0xff, 0xff, 0xff, 0x80, 0xff, 0xff, 0xff};
    std::vector<std::uint8_t> rgba;
    ASSERT_TRUE(cursor::convert_bgra_with_mask_to_rgba(2, 2, bgra, mask, 4, rgba));
    EXPECT_EQ(rgba, (std::vector<std::uint8_t> {1, 2, 3, 255, 4, 5, 6, 0, 7, 8, 9, 0, 10, 11, 12, 255}));
  }

  /** @brief Verify transparency, black, white, the inverted core, and the four outline directions. */
  TEST(AuroraCursorShape, ConvertsMonochromeAndOutlinesOnlyTransparentNeighbors) {
    constexpr std::array<std::uint8_t, 3> and_bits {0x60, 0xe0, 0xe0};
    constexpr std::array<std::uint8_t, 3> xor_bits {0, 0x40, 0x80};
    const std::array<std::uint8_t, 4> transparent {0, 0, 0, 0};
    const std::array<std::uint8_t, 4> white {255, 255, 255, 255};
    const std::array<std::uint8_t, 4> dark {20, 20, 20, 255};
    const std::array<std::uint8_t, 4> black {0, 0, 0, 255};
    std::vector<std::uint8_t> rgba;
    ASSERT_TRUE(cursor::convert_monochrome_mask_to_rgba(3, 3, and_bits, xor_bits, 1, rgba));
    const std::array expected {black, white, transparent, white, dark, white, dark, white, transparent};
    for (std::size_t index = 0; index < expected.size(); ++index) {
      EXPECT_TRUE(std::equal(expected[index].begin(), expected[index].end(), rgba.begin() + index * 4)) << index;
    }
    ASSERT_TRUE(cursor::convert_monochrome_mask_to_rgba(2, 1, std::array<std::uint8_t, 1> {0x80},
                                                      std::array<std::uint8_t, 1> {0xc0}, 1, rgba));
    EXPECT_EQ(rgba, (std::vector<std::uint8_t> {20, 20, 20, 255, 255, 255, 255, 255}));
  }

  /** @brief Reject invalid dimensions, missing rows, and unaddressable mask strides. */
  TEST(AuroraCursorShape, RejectsMalformedBitmapsWithoutReplacingOutput) {
    const std::array<std::uint8_t, 4> pixel {};
    const std::array<std::uint8_t, 1> mask {};
    std::vector<std::uint8_t> output {99};
    EXPECT_FALSE(cursor::convert_bgra_with_mask_to_rgba(0, 1, pixel, mask, 1, output));
    EXPECT_FALSE(cursor::convert_bgra_with_mask_to_rgba(1, 1, {}, mask, 1, output));
    EXPECT_FALSE(cursor::convert_bgra_with_mask_to_rgba(1, 1, pixel, {}, 1, output));
    EXPECT_FALSE(cursor::convert_bgra_with_mask_to_rgba(1, 1, pixel, mask, 0, output));
    EXPECT_FALSE(cursor::convert_monochrome_mask_to_rgba(129, 1, mask, mask, 1, output));
    EXPECT_FALSE(cursor::convert_monochrome_mask_to_rgba(1, 129, mask, mask, 1, output));
    EXPECT_FALSE(cursor::convert_monochrome_mask_to_rgba(1, 2, mask, mask, 1, output));
    EXPECT_FALSE(cursor::convert_monochrome_mask_to_rgba(1, 1, mask, {}, 1, output));
    EXPECT_FALSE(cursor::convert_monochrome_mask_to_rgba(9, 1, mask, mask, 1, output));
    EXPECT_FALSE(cursor::convert_monochrome_mask_to_rgba(1, 1, mask, mask, std::numeric_limits<std::size_t>::max(), output));
    EXPECT_EQ(output, (std::vector<std::uint8_t> {99}));
  }

  /** @brief Verify standard base64 padding and the exact speed-optimized zlib stream. */
  TEST(AuroraCursorShape, EncodesRfc1950ZlibWithStandardBase64) {
    constexpr std::array<std::uint8_t, 4> bytes {0, 1, 2, 3};
    const std::span<const std::uint8_t> rgba {bytes};
    EXPECT_EQ(cursor::encode_rgba_zlib_base64({}), "eAEDAAAAAAE=");
    EXPECT_EQ(cursor::encode_rgba_zlib_base64(rgba.first(1)), "eAFjAAAAAQAB");
    EXPECT_EQ(cursor::encode_rgba_zlib_base64(rgba.first(2)), "eAFjYAQAAAMAAg==");
    EXPECT_EQ(cursor::encode_rgba_zlib_base64(rgba.first(3)), "eAFjYGQCAAAHAAQ=");
    EXPECT_FALSE(cursor::encode_rgba_zlib_base64(std::vector<std::uint8_t>(128 * 128 * 4)).empty());
    EXPECT_TRUE(cursor::encode_rgba_zlib_base64(std::vector<std::uint8_t>(128 * 128 * 4 + 1)).empty());
  }

  /** @brief Verify every JSON response variant and enforce bitmap metadata limits. */
  TEST(AuroraCursorShape, SerializesOnlyFieldsNeededByClient) {
    const cursor::shape_t hidden {.seq = 43, .rgba = {}};
    const cursor::shape_t shape {
      .seq = 44, .visible = true, .shape_id = 0x604e9c3f717a8e9cull, .width = 1, .height = 1, .dpi = 96, .rgba = {1, 2, 3, 255}
    };
    EXPECT_EQ(cursor::serialize_json(shape, 44, {}), R"({"seq":44,"unchanged":true})");
    EXPECT_EQ(cursor::serialize_json(hidden, 44, {}), R"({"seq":43,"visible":false})");
    EXPECT_EQ(cursor::serialize_json(shape, 43, {"604e9c3f717a8e9c"}), R"({"seq":44,"visible":true,"shapeId":"604e9c3f717a8e9c"})");
    EXPECT_EQ(cursor::serialize_json(shape, 43, {"0000000000000000"}),
              R"({"seq":44,"visible":true,"shapeId":"604e9c3f717a8e9c","width":1,"height":1,"hotX":0,"hotY":0,"dpi":96,"rgbaZlibBase64":"eAFjZGL+DwABEwEG"})");
    auto invalid = shape;
    invalid.width = 0;
    EXPECT_TRUE(cursor::serialize_json(invalid, 43, {}).empty());
    invalid.width = 1;
    invalid.hot_x = 1;
    EXPECT_TRUE(cursor::serialize_json(invalid, 43, {}).empty());
    invalid.hot_x = 0;
    invalid.hot_y = 1;
    EXPECT_TRUE(cursor::serialize_json(invalid, 43, {}).empty());
    invalid.hot_y = 0;
    invalid.dpi = 71;
    EXPECT_TRUE(cursor::serialize_json(invalid, 43, {}).empty());
    invalid.dpi = 385;
    EXPECT_TRUE(cursor::serialize_json(invalid, 43, {}).empty());
    invalid.dpi = 384;
    EXPECT_FALSE(cursor::serialize_json(invalid, 43, {}).empty());
    invalid.rgba.clear();
    EXPECT_TRUE(cursor::serialize_json(invalid, 43, {}).empty());
  }

  /** @brief Accept optional fields, URL-encoded separators, integer boundaries, and 32 cache keys. */
  TEST(AuroraCursorShape, ParsesBoundedQuery) {
    const auto defaults = cursor::parse_query("");
    ASSERT_TRUE(defaults);
    EXPECT_EQ(defaults->since, 0u);
    EXPECT_EQ(defaults->wait_ms, 0u);
    EXPECT_TRUE(defaults->cached_ids.empty());
    const auto query = cursor::parse_query("wait=4294967295&since=18446744073709551615&cached=0123456789abcdef%2C0000000000000000");
    ASSERT_TRUE(query);
    EXPECT_EQ(query->since, std::numeric_limits<std::uint64_t>::max());
    EXPECT_EQ(query->wait_ms, 2500u);
    EXPECT_EQ(query->cached_ids, (std::vector<std::string> {"0123456789abcdef", "0000000000000000"}));
    EXPECT_EQ(cursor::parse_query("wait=20")->wait_ms, 20u);
    EXPECT_TRUE(cursor::parse_query("cached=")->cached_ids.empty());
    std::string cached = "cached=0123456789abcdef";
    for (int count = 1; count < 32; ++count) {
      cached += ",0123456789abcdef";
    }
    ASSERT_TRUE(cursor::parse_query(cached));
    EXPECT_EQ(cursor::parse_query(cached)->cached_ids.size(), 32u);
    EXPECT_FALSE(cursor::parse_query(cached + ",0123456789abcdef"));
  }

  /** @brief Reject invalid numbers, duplicate keys, malformed URL encoding, and noncanonical IDs. */
  TEST(AuroraCursorShape, RejectsMalformedQuery) {
    for (const auto query : {"since=18446744073709551616", "wait=4294967296", "since=-1", "wait=1x",
                             "wait=", "since=+1", "since=1&since=2", "wait=0&wait=1", "cached=&cached=",
                             "cached=0123456789ABCDEF", "cached=0123456789abcdef,", "cached=,0123456789abcdef",
                             "cached=%2", "cached=%2Z", "wait=0&", "since", "unknown=1", "%FF=1", "&wait=1"}) {
      EXPECT_FALSE(cursor::parse_query(query)) << query;
    }
    EXPECT_FALSE(cursor::parse_query(std::string(2049, 'x')));
  }

  /** @brief Check the sampler's session lifecycle and cancellation without relying on a desktop's cursor. */
  TEST(AuroraCursorShape, ReleasesWaitersWhenAuthorizationOrSamplingEnds) {
    cursor::set_session_active(false);
    EXPECT_EQ(cursor::wait_for_update(0, 100ms, [] { return true; }).seq, 0u);
    cursor::set_session_active(true);
    cursor::set_session_active(true);
    EXPECT_EQ(cursor::wait_for_update(0, 100ms, [] { return false; }).seq, 0u);
    EXPECT_GT(cursor::wait_for_update(0, 0ms, [] { return true; }).seq, 0u);
    cursor::set_session_active(false);
    cursor::set_session_active(false);
    EXPECT_EQ(cursor::wait_for_update(0, 100ms, [] { return true; }).seq, 0u);
  }
}  // namespace
#endif
