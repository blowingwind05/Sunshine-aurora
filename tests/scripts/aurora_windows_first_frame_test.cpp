/**
 * @file tests/scripts/aurora_windows_first_frame_test.cpp
 * @brief Offline regression for Windows capture startup and silent-output recovery.
 */
#include "src/display_device.h"

#include <cstdio>
#include <cstdlib>

using namespace std::chrono_literals;
using recovery_t = display_device::aurora_first_frame_recovery;
using action = recovery_t::action;

namespace {
  /** @brief Report the failed scenario without relying on debug assertions. */
  void require(bool condition, const char *scenario) {
    if (!condition) {
      std::fprintf(stderr, "%s\n", scenario);
      std::exit(1);
    }
  }

  /** @brief A temporarily unavailable output can return during ordinary startup. */
  void output_reappears() {
    const recovery_t::clock::time_point start {};
    recovery_t capture {start, false};

    require(capture.waiting() && !capture.expired(start + 1200ms), "retry fresh enumeration while there is no output");
    const auto opened = start + 1400ms;
    require(capture.observe(true, opened, opened + 10ms) == action::keep_capturing, "deliver pixels from the newly opened output");
    require(!capture.waiting() && !capture.expired(start + 10s), "retire the startup budget after the first real sample");
    require(capture.observe(false, opened, start + 15s) == action::keep_capturing, "a static desktop after video is ready must never reopen");
  }

  /** @brief A warm encoder or a cursor-only acquisition does not satisfy first-frame recovery. */
  void reopen_silent_capture() {
    const recovery_t::clock::time_point start {};
    recovery_t capture {start, false};

    require(capture.observe(false, start, start + 1499ms) == action::keep_capturing, "allow the desktop to settle");
    require(capture.observe(false, start, start + 1500ms) == action::reopen, "request fresh capture instead of waiting on a stalled instance");
    const auto reopened = start + 1800ms;
    require(capture.observe(false, reopened, reopened + 1500ms) == action::keep_capturing, "do not repeat the silent-capture reopen");
    require(capture.observe(true, reopened, reopened + 1600ms) == action::keep_capturing, "accept pixels from the replacement capture");
    require(!capture.waiting(), "replacement capture satisfies the first-frame gate");
  }

  /** @brief Missing and non-producing ordinary outputs have a finite startup window. */
  void no_output_or_pixels() {
    const recovery_t::clock::time_point start {};
    recovery_t no_output {start, false};

    require(!no_output.expired(start + 4999ms), "retry opening while the startup window remains");
    require(no_output.expired(start + 5s), "stop trying if fresh enumeration still has no output");
    require(no_output.waiting(), "expiration does not mark a desktop sample as delivered");

    recovery_t no_pixels {start, false};
    require(no_pixels.observe(false, start, start + 1500ms) == action::reopen, "reopen a silent output");
    require(no_pixels.observe(false, start + 1700ms, start + 5s) == action::stop, "silence after reopening terminates ordinary startup");
  }

  /** @brief The service's control-thread deadline still owns failure across desktop transitions. */
  void service_uses_existing_deadline() {
    const recovery_t::clock::time_point start {};
    recovery_t capture {start, true};
    const auto opened = start + 6s;

    require(!capture.expired(opened), "do not apply the ordinary deadline to the service");
    require(capture.observe(false, opened, opened + 1500ms) == action::reopen, "reopen a silent service capture once");
    require(capture.observe(false, opened + 2s, opened + 4s) == action::keep_capturing, "leave further service timeout handling to its control thread");
    require(capture.observe(true, opened + 2s, opened + 5s) == action::keep_capturing, "accept the first service sample after reopening");
    require(!capture.waiting(), "the service received actual pixels");
  }
}

int main() {
  output_reappears();
  reopen_silent_capture();
  no_output_or_pixels();
  service_uses_existing_deadline();
  std::puts("4 Windows first-frame recovery scenarios passed.");
}
