/**
 * @file tests/scripts/aurora_virtual_monitor_policy_test.cpp
 * @brief Offline tests for the production virtual monitor guards. Does not link CoreGraphics.
 */
#include "src/platform/macos/aurora_virtual_monitor_policy.h"

#include <cstdio>
#include <cstdlib>

namespace {
  using namespace display_device::mac_virtual_monitor;

  /** @brief Fail the fixture with the applicable guard name. */
  void require(bool ok, const char *message) {
    if (!ok) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }

  /** @brief Build a snapshot with a physical primary and an existing display to its right. */
  topology_t original_layout() {
    topology_t topology;
    topology.main = 10;
    topology.displays[0] = {10, 0, 0, 1470, 956, true, false, true, 0};
    topology.displays[1] = {20, 1470, -100, 1920, 1080, true, false, false, 0};
    topology.count = 2;
    return topology;
  }
}  // namespace

/** @brief Exercise mode, placement, topology, activation and rollback-slot policy. */
int main() {
  require(legal_mode(1920, 1080, 60), "normal mode");
  require(legal_mode(640, 480, 30) && legal_mode(7680, 4320, 240), "mode limits");
  require(!legal_mode(-1920, 1080, 60) && !legal_mode(1921, 1080, 60) && !legal_mode(1920, 0, 60) && !legal_mode(1920, 1081, 60) && !legal_mode(7682, 1080, 60) && !legal_mode(1920, 4322, 60) && !legal_mode(1920, 1080, 29) && !legal_mode(1920, 1080, 241), "reject invalid mode");

  const auto before = original_layout();
  require(!extension_origin({}, 1920), "headless placement");
  auto malformed = before;
  malformed.displays[1].width = std::numeric_limits<double>::infinity();
  require(!extension_origin(malformed, 1920), "invalid geometry");
  malformed.displays[1].width = std::numeric_limits<int>::max();
  require(!extension_origin(malformed, 1920), "placement bounds overflow");
  const auto origin = extension_origin(before, 1920);
  require(origin && origin->x == 3390 && origin->y == 0, "placement to the right of all active outputs");

  auto after = before;
  after.displays[after.count++] = {42, 3390, 0, 1920, 1080, true, false, false, 0};
  require(may_configure(before, after, 42), "new owned output eligible");
  require(!may_configure(before, after, 20) && !may_configure(before, after, 0), "reject preexisting and invalid IDs");
  auto moved = after;
  moved.displays[0].x = 1;
  require(!may_configure(before, moved, 42), "reject changed physical geometry");
  moved = after;
  moved.main = 20;
  require(!may_configure(before, moved, 42), "reject changed main display");
  moved = after;
  moved.displays[moved.count++] = {43, -640, 0, 640, 480, true, false, false, 0};
  require(!may_configure(before, moved, 42), "reject unrelated hotplug");
  moved = after;
  moved.displays[2].builtin = true;
  require(!may_configure(before, moved, 42), "never configure a built-in display");

  auto mirroring = after;
  mirroring.displays[0].mirrored = true;
  mirroring.displays[2].mirrored = true;
  mirroring.displays[2].mirror_source = 10;
  require(may_configure(before, mirroring, 42), "only the new display may be unmirrored");
  require(!layout_preserved(before, mirroring, 42), "do not publish a transient mirror layout");
  mirroring.displays[2].mirror_source = 20;
  require(!may_configure(before, mirroring, 42), "reject unrelated mirror change");

  const auto &virtual_display = after.displays[2];
  require(ready(virtual_display, *origin, 1920, 1080, 60, 1920, 1080, 59.94), "verified mode and origin");
  require(!ready(virtual_display, *origin, 1920, 1080, 60, 1280, 720, 60) && !ready(virtual_display, *origin, 1920, 1080, 60, 1920, 1080, 0) && !ready(virtual_display, {1470, 0}, 1920, 1080, 60, 1920, 1080, 60), "reject mismatched mode and origin");

  const pixel_mode_t configured {1920, 1080, 60};
  const auto fallback = observed_mode(virtual_display, std::nullopt, configured);
  require(fallback && ready(virtual_display, *origin, 1920, 1080, 60,
    fallback->width, fallback->height, fallback->refresh_rate), "missing Quartz mode can use verified 1x geometry");
  require(observed_mode(virtual_display, pixel_mode_t {1920, 1080, 0}, configured).has_value(),
    "missing refresh can use the applied virtual refresh rate");
  require(!observed_mode(virtual_display, std::nullopt, {2940, 1912, 60}),
    "missing mode cannot hide mismatched screen bounds");
  require(!observed_mode(virtual_display, pixel_mode_t {1280, 720, 0}, configured),
    "missing refresh cannot hide mismatched reported pixels");
  const auto measured = observed_mode(virtual_display, pixel_mode_t {1920, 1080, 59.94}, configured);
  require(measured && measured->refresh_rate == 59.94, "complete Quartz mode takes precedence");

  slots_t slots;
  auto full = before;
  constexpr std::size_t capacity = 5;
  constexpr display_id_t first_id = 42;
  for (std::size_t index = 0; index < capacity; ++index) {
    const auto slot = slots.reserve();
    require(slot == index && !slots.published(*slot), "five distinct slots are available before native creation");
    const auto placement = extension_origin(full, 1920);
    require(placement.has_value(), "another virtual output fits to the right");
    const auto id = first_id + static_cast<display_id_t>(index);
    auto extended = full;
    extended.displays[extended.count++] = {id, static_cast<double>(placement->x), static_cast<double>(placement->y),
      1920, 1080, true, false, false, 0};
    require(layout_preserved(full, extended, id), "extend without moving existing physical or virtual displays");
    slots.publish(*slot, id, {1920, 1080, 60});
    require(slots.published(*slot) == id && slots.configured_mode(*slot).width == 1920, "retain each output's ID and mode");
    full = extended;
  }
  require(!slots.reserve(), "a sixth virtual output exceeds the Host-wide cap");
  slots.retire(0, first_id);
  require(slots.contains(first_id) && slots.contains(46) && !slots.contains(47), "capture excludes both live and retiring IDs");
  slots.reap(full);
  require(!slots.reserve() && slots.published(4) == 46 && !slots.published(0), "retired output still online holds its slot");

  auto remaining = full;
  remaining.displays[before.count] = remaining.displays[--remaining.count];
  slots.reap(remaining);
  require(!slots.contains(first_id) && slots.published(4) == 46, "reap only the confirmed removed output");
  require(slots.reserve() == 0 && !slots.reserve(), "confirmed removal frees exactly one slot, including a pending replacement");
  slots.abandon(0);
  require(slots.reserve() == 0, "failure before native allocation frees its slot");
  slots.retire(0, 0);
  slots.reap(remaining);
  require(!slots.reserve(), "unknown native ID cannot yield an unverified reusable slot");
  std::puts("PASS: virtual monitor mode, extension, topology, activation and owned-slot rollback");
}
