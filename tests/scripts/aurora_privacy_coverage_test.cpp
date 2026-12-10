/**
 * @file tests/scripts/aurora_privacy_coverage_test.cpp
 * @brief Offline tests for the WindowServer curtain metadata and reorder policy.
 *
 * From the Sunshine source root:
 * c++ -std=c++17 -I. tests/scripts/aurora_privacy_coverage_test.cpp -o /tmp/aurora-privacy-coverage-test
 * /tmp/aurora-privacy-coverage-test
 */
#include "src/platform/macos/aurora_privacy_coverage.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace {
  namespace coverage = aurora_privacy::coverage;
  using coverage::result;
  using coverage::window_t;
  using namespace std::chrono_literals;

  constexpr std::int64_t level = 2147483631;  ///< Example maximum layer reported by WindowServer.
  constexpr coverage::rect_t screen {-25, 10, 1280, 720};
  constexpr window_t curtain {42, 111, level, 1, screen};
  constexpr window_t overlap {43, 222, level, 1, {-10, 20, 50, 50}};
  constexpr window_t transparent {44, 222, level, 0, screen};
  constexpr window_t outside {45, 222, level, 1, {1255, 10, 200, 200}};
  constexpr window_t higher {46, 222, level + 1, 1, screen};
  constexpr window_t lower {47, 222, level - 1, 1, screen};
  constexpr coverage::rect_t indicator_bounds {1219, 15, 36, 34};
  constexpr window_t system_indicator {48, 333, level - 1, 1, indicator_bounds, true};
  constexpr window_t lookalike_indicator {49, 222, level - 1, 1, indicator_bounds};
  constexpr window_t moved_indicator {50, 333, level, 0.85, {520, 2, 51, 44}, true};
  constexpr window_t large_system_window {51, 333, level - 1, 1, {400, 10, 360, 120}, true};
  constexpr window_t lower_system_window {52, 333, level - 1, 1, {1200, 200, 35, 35}, true};

  /** @brief Report a failing fixture and stop the test. */
  void require(bool condition, const char *message) {
    if (!condition) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }
}  // namespace

/** @brief Exercise the production decision logic without windows, capture, or permissions. */
int main() {
  struct fixture_t {
    const char *name;
    std::vector<window_t> windows;
    result expected;
  };

  const std::array fixtures {
    fixture_t {"empty snapshot", {}, result::unconfirmed},
    fixture_t {"covered", {curtain}, result::covered},
    fixture_t {"overscan covers the whole screen", {{42, 111, level, 1, {-26, 9, 1282, 722}}}, result::covered},
    fixture_t {"same-layer overlap", {overlap, curtain}, result::same_layer_overlap},
    fixture_t {"same-layer overlap behind curtain", {curtain, overlap}, result::covered},
    fixture_t {"transparent same-layer window", {transparent, curtain}, result::covered},
    fixture_t {"off-display edge touch", {outside, curtain}, result::covered},
    fixture_t {"higher-layer overlap", {higher, curtain}, result::unconfirmed},
    fixture_t {"inconsistent lower window in front", {lower, curtain}, result::unconfirmed},
    fixture_t {"verified system recording indicator", {system_indicator, curtain}, result::covered},
    fixture_t {"scaled status indicator in a different position and layer", {moved_indicator, curtain}, result::covered},
    fixture_t {"indicator does not replace the curtain", {system_indicator}, result::unconfirmed},
    fixture_t {"ordinary window with same indicator geometry", {lookalike_indicator, curtain}, result::unconfirmed},
    fixture_t {"large WindowServer window", {large_system_window, curtain}, result::unconfirmed},
    fixture_t {"small WindowServer window outside the top area", {lower_system_window, curtain}, result::unconfirmed},
    fixture_t {"indicator does not allow other overlap", {system_indicator, overlap, curtain}, result::same_layer_overlap},
    fixture_t {"overlap with missing curtain", {overlap}, result::unconfirmed},
    fixture_t {"replacement ID", {{41, 111, level, 1, screen}}, result::unconfirmed},
    fixture_t {"foreign PID", {{42, 112, level, 1, screen}}, result::unconfirmed},
    fixture_t {"wrong layer", {{42, 111, level - 1, 1, screen}}, result::unconfirmed},
    fixture_t {"transparent curtain", {{42, 111, level, 0.95, screen}}, result::unconfirmed},
    fixture_t {"shifted geometry", {{42, 111, level, 1, {-24, 10, 1280, 720}}}, result::unconfirmed},
    fixture_t {"short geometry", {{42, 111, level, 1, {-25, 10, 1280, 719}}}, result::unconfirmed},
    fixture_t {"malformed front metadata", {{44, 222, level, std::numeric_limits<double>::quiet_NaN(), screen}, curtain}, result::unconfirmed}
  };
  for (const auto &fixture : fixtures) {
    require(coverage::inspect(fixture.windows, curtain.id, curtain.owner_pid, level, screen) == fixture.expected, fixture.name);
  }
  require(coverage::inspect({curtain}, curtain.id, curtain.owner_pid, level, {}) == result::unconfirmed, "missing display geometry");

  constexpr coverage::rect_t external {1255, 10, 1920, 1080};
  constexpr window_t external_curtain {53, 111, level, 1, external};
  const std::vector<window_t> two_covered {external_curtain, curtain};
  require(coverage::inspect(two_covered, curtain.id, curtain.owner_pid, level, screen) == result::covered &&
          coverage::inspect(two_covered, external_curtain.id, external_curtain.owner_pid, level, external) == result::covered,
          "coverage is verified independently on built-in and external displays");
  require(coverage::inspect({curtain}, external_curtain.id, external_curtain.owner_pid, level, external) == result::unconfirmed,
          "one covered screen cannot authorize capture with an uncovered external screen");

  const auto check_reorder = [](result first, result after, bool expected, int expected_reorders) {
    int snapshots = 0;
    int reorders = 0;
    const bool confirmed = coverage::confirm(
      [&] {
        return snapshots++ == 0 ? first : after;
      },
      [&] {
        ++reorders;
      }
    );
    require(confirmed == expected && reorders == expected_reorders && snapshots == 1 + expected_reorders, "bounded reorder policy");
  };
  check_reorder(result::covered, result::unconfirmed, true, 0);
  check_reorder(result::unconfirmed, result::covered, false, 0);
  check_reorder(result::same_layer_overlap, result::covered, true, 1);
  check_reorder(result::same_layer_overlap, result::same_layer_overlap, false, 1);
  check_reorder(result::same_layer_overlap, result::unconfirmed, false, 1);

  const coverage::clock::time_point checked {1s};
  int checks = 0;
  int waits = 0;
  const bool delayed_visible = coverage::confirm_initial_coverage(
    [&] {
      ++checks;
      const auto windows = checks == 1 ? std::vector<window_t>{} : std::vector<window_t>{curtain};
      return coverage::inspect(windows, curtain.id, curtain.owner_pid, level, screen) == result::covered;
    },
    [&] { return ++waits == 1; }
  );
  require(delayed_visible && checks == 2 && waits == 1, "initial confirmation allows a delayed WindowServer snapshot");
  checks = waits = 0;
  const bool never_visible = coverage::confirm_initial_coverage(
    [&] {
      ++checks;
      return coverage::inspect({}, curtain.id, curtain.owner_pid, level, screen) == result::covered;
    },
    [&] { return ++waits < 3; }
  );
  require(!never_visible && checks == 3 && waits == 3, "missing coverage remains blocked after the verification budget");
  require(!coverage::fresh({}, checked), "missing confirmation");
  require(!coverage::fresh(checked, checked - 1ms), "confirmation from the future");
  require(coverage::fresh(checked, checked), "fresh confirmation");
  require(coverage::fresh(checked, checked + coverage::confirmation_timeout - 1ms), "confirmation just before timeout");
  require(!coverage::fresh(checked, checked + coverage::confirmation_timeout), "expired confirmation");
  coverage::capture_lifetime capture;
  require(capture.valid(), "filtered capture starts active");
  require(capture.invalidate() && !capture.valid(), "coverage loss stops filtered capture");
  require(!capture.invalidate(), "later curtain cleanup leaves filtered capture stopped");
  std::puts("PASS: curtain metadata, ordering, confirmation age, and capture transitions");
}
