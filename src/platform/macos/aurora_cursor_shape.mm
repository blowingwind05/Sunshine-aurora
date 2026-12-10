/**
 * @file src/platform/macos/aurora_cursor_shape.mm
 * @brief Sample the WindowServer cursor on the AppKit thread.
 */
#include "src/aurora_cursor_shape.h"

#if defined(__APPLE__) && defined(AURORA_SUNSHINE_HOST)
  #import <AppKit/AppKit.h>
  #import <CoreGraphics/CoreGraphics.h>
  #import <dispatch/dispatch.h>

  #include <algorithm>
  #include <cmath>

namespace aurora::cursor_shape {
  namespace {
    /** @brief Find the backing scale of the screen under the system pointer. */
    CGFloat cursor_scale() {
      const auto position = [NSEvent mouseLocation];
      for (NSScreen *screen in [NSScreen screens]) {
        if (NSPointInRect(position, screen.frame)) {
          return screen.backingScaleFactor;
        }
      }
      return 1;
    }

    /**
     * @brief Prefer the native bitmap for this backing scale, falling back to AppKit's image selection.
     * @param image AppKit image that owns the bitmap representations.
     * @param width Desired bitmap width in pixels.
     * @param height Desired bitmap height in pixels.
     * @return Borrowed cursor bitmap, or null if AppKit cannot provide one.
     */
    CGImageRef cursor_image(NSImage *image, std::size_t width, std::size_t height) {
      for (NSImageRep *representation in image.representations) {
        if ([representation isKindOfClass:[NSBitmapImageRep class]] &&
            representation.pixelsWide == static_cast<NSInteger>(width) &&
            representation.pixelsHigh == static_cast<NSInteger>(height)) {
          return [(NSBitmapImageRep *) representation CGImage];
        }
      }
      return [image CGImageForProposedRect:nullptr context:nil hints:nil];
    }

    /** @brief Read the current global cursor, rasterize its native image, and return straight-alpha RGBA. */
    shape_t read_cursor() {
  #pragma clang diagnostic push
  #pragma clang diagnostic ignored "-Wdeprecated-declarations"
      if (!CGCursorIsVisible()) {
        return {};
      }
      NSCursor *cursor = [NSCursor currentSystemCursor];
  #pragma clang diagnostic pop
      // The borrowed CGImage can depend on a representation owned by this NSImage.
      NSImage *image __attribute__((objc_precise_lifetime)) = cursor.image;
      if (!image) {
        return {};
      }
      const auto scale = cursor_scale();
      const auto size = image.size;
      const auto width = std::round(size.width * scale);
      const auto height = std::round(size.height * scale);
      if (!(width >= 1 && width <= max_dimension && height >= 1 && height <= max_dimension)) {
        return {};
      }
      shape_t shape;
      shape.width = static_cast<std::uint16_t>(width);
      shape.height = static_cast<std::uint16_t>(height);
      const auto hotspot = cursor.hotSpot;
      shape.hot_x = static_cast<std::uint16_t>(std::clamp(std::lround(hotspot.x * scale), 0l, static_cast<long>(shape.width - 1)));
      shape.hot_y = static_cast<std::uint16_t>(std::clamp(std::lround(hotspot.y * scale), 0l, static_cast<long>(shape.height - 1)));
      shape.dpi = static_cast<std::uint16_t>(std::clamp(std::lround(96 * scale), 72l, static_cast<long>(max_dpi)));
      const auto pixels = cursor_image(image, shape.width, shape.height);
      if (!pixels) {
        return {};
      }
      shape.rgba.resize(std::size_t {shape.width} * shape.height * 4);
      const auto color_space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
      if (!color_space) {
        return {};
      }
      constexpr auto bitmap_info = static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedLast) | kCGBitmapByteOrder32Big;
      const auto context = CGBitmapContextCreate(shape.rgba.data(), shape.width, shape.height, 8, shape.width * 4, color_space, bitmap_info);
      CGColorSpaceRelease(color_space);
      if (!context) {
        return {};
      }
      CGContextSetBlendMode(context, kCGBlendModeCopy);
      CGContextDrawImage(context, CGRectMake(0, 0, width, height), pixels);
      CGContextRelease(context);
      for (std::size_t i = 0; i < shape.rgba.size(); i += 4) {
        const unsigned alpha = shape.rgba[i + 3];
        if (alpha && alpha < 255) {
          for (std::size_t channel = 0; channel < 3; ++channel) {
            auto &value = shape.rgba[i + channel];
            value = static_cast<std::uint8_t>(std::min(255u, (value * 255u + alpha / 2) / alpha));
          }
        }
      }
      shape.visible = true;
      return shape;
    }
  }  // namespace

  void sample_macos(std::function<void(shape_t)> publish) {
    dispatch_async(dispatch_get_main_queue(), ^{
      @autoreleasepool {
        publish(read_cursor());
      }
    });
  }
}  // namespace aurora::cursor_shape
#endif
