/**
 * @file tests/scripts/aurora_session_displays_test.cpp
 * @brief Standalone regression for validated commands, capture acknowledgement and lease ownership.
 *
 * Compile with C++23, -DAURORA_SESSION_DISPLAYS_STANDALONE_TEST, -I., and src/aurora_session_displays.cpp.
 */
#ifdef AURORA_SESSION_DISPLAYS_STANDALONE_TEST
#include "src/aurora_session_displays.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string_view>

namespace {
  using namespace aurora::session_display;

  /** @brief Fail the fixture with the applicable ownership check. */
  void require(bool condition, const char *message) {
    if (!condition) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }

  /** @brief Exercise native lifetime, topology readiness and revocation without touching any actual display. */
  class fake_backend final: public backend {
  public:
    mutable unsigned snapshots = 0;
    mutable unsigned creations = 0;
    mutable unsigned closes = 0;
    mutable bool ready = true;
    mutable bool visible = true;
    mutable bool close_succeeds = true;
    mutable bool is_available = true;
    mutable display_id next_id = 100;
    mutable std::map<display_id, display_mode> mounted;
    mutable display_mode requested_mode;
    display_mode primary_mode {3024, 1964, 60};
    double primary_refresh = 59.94;
    mutable bool *revoke_on_create = nullptr;

    /** @brief Simulate one native registration. */
    class monitor final: public lease {
    public:
      monitor(const fake_backend &driver, display_id id): driver {driver}, display {id} {}
      display_id id() const override { return display; }
      bool ready() const override { return driver.mounted.contains(display) && driver.ready; }
      bool close() override {
        ++driver.closes;
        if (!driver.close_succeeds) return false;
        driver.mounted.erase(display);
        return true;
      }
    private:
      const fake_backend &driver;
      display_id display;
    };

    bool available() const override { return is_available; }

    std::optional<std::vector<display>> topology() const override {
      ++snapshots;
      std::vector<display> outputs {
        {10, "Primary", false, true, false, primary_mode.width, primary_mode.height, primary_refresh},
        {20, "Secondary", false, true, false, 1920, 1200, 60},
        {99, "Unrelated lease", true, true, false, 1920, 1080, 60},
      };
      if (visible) {
        for (const auto &[id, mode] : mounted) {
          outputs.push_back({id, "Owned", true, ready, false, mode.width, mode.height, static_cast<double>(mode.fps)});
        }
      }
      return outputs;
    }

    std::unique_ptr<lease> create(display_mode mode, status &) const override {
      ++creations;
      mounted.insert_or_assign(next_id, mode);
      requested_mode = mode;
      if (revoke_on_create) *revoke_on_create = false;
      return std::make_unique<monitor>(*this, next_id);
    }
  };

  /** @brief Exercise request-scoped creation and mode-based retries from existing clients. */
  void check_create_requests() {
    fake_backend driver;
    controller session;
    session.capture.enable();
    session.capture.set_inventory_source(10);
    const auto run = [&](std::string_view query) {
      const auto request = parse(query);
      require(request.has_value(), "create request fixture must parse");
      return session.apply(*request, driver, [] { return true; }, false, {1920, 1080, 60});
    };
    constexpr auto first_request = "operation=create&width=1920&height=1080&fps=60&request=41";
    constexpr auto second_request = "request=42&operation=create&width=1920&height=1080&fps=60";
    constexpr auto legacy_request = "operation=create&width=1920&height=1080&fps=60";
    constexpr display_mode mode {1920, 1080, 60};

    const auto first = run(first_request);
    require(first.state == status::ok && first.affected == 100 && driver.creations == 1, "first request must create a display");
    require(session.owns_virtual_displays() && session.exclusive(), "a created virtual display prevents display-off");
    driver.next_id = 101;
    const auto second = run(second_request);
    require(second.state == status::ok && second.affected == 101 && driver.creations == 2,
      "different requests in the same mode must create different displays");
    require(driver.mounted.size() == 2 && driver.mounted.at(first.affected) == mode && driver.mounted.at(second.affected) == mode &&
      std::ranges::find(second.displays, first.affected, &display::id) != second.displays.end() &&
      std::ranges::find(second.displays, second.affected, &display::id) != second.displays.end(),
      "both same-mode displays must remain independently visible in the inventory");

    driver.next_id = 102;
    const auto replay = run(first_request);
    require(replay.state == status::ok && replay.affected == first.affected && driver.creations == 2,
      "replaying a request after another create must return its original display");
    const auto legacy_retry = run(legacy_request);
    require(legacy_retry.state == status::ok && driver.mounted.contains(legacy_retry.affected) && driver.creations == 2,
      "a legacy request must still reuse a matching lease by mode");

    require(run("operation=remove&id=100").state == status::ok && driver.closes == 1 &&
      !driver.mounted.contains(first.affected) && driver.mounted.contains(second.affected),
      "removing one request's display must preserve the other display");
    const auto retired = run(first_request);
    require(retired.state == status::not_ready && retired.affected == first.affected && driver.creations == 2 && driver.mounted.size() == 1,
      "replaying a retired request must neither recreate it nor reuse another request's display");

    require(run("operation=remove&id=101").state == status::ok && driver.mounted.empty(), "remove the remaining explicit lease");
    require(!session.owns_virtual_displays() && !session.exclusive(), "removing all session leases permits display-off");
    const auto retired_without_leases = run(second_request);
    require(retired_without_leases.state == status::not_ready && retired_without_leases.affected == second.affected &&
      driver.creations == 2 && driver.mounted.empty(), "a retired request must stay retired after all displays are removed");
    const auto legacy_create = run(legacy_request);
    require(legacy_create.state == status::ok && legacy_create.affected == 102 && driver.creations == 3,
      "a legacy request must still create a display when no matching lease exists");
    const auto legacy_replay = run(legacy_request);
    require(legacy_replay.state == status::ok && legacy_replay.affected == legacy_create.affected && driver.creations == 3,
      "repeated legacy creates must still deduplicate by mode");
    require(session.cleanup() && driver.mounted.empty(), "clean up the create request fixture");
  }

  /** @brief Failed encoder preflight must preserve the confirmed capture and its input generation. */
  void check_encoder_preflight_rejection() {
    capture_target capture;
    capture.enable();
    capture.set_inventory_source(10);
    require(capture.submit(20) == submit_result::pending, "stage physical display switch before testing its encoder");
    const auto first = capture.take_pending();
    require(first && capture.reject_before_capture(*first), "reject an incompatible encoder before pausing capture");
    const auto old = capture.snapshot();
    require(old.active == 10 && old.failed == 20 && !old.pending && !old.first_frame &&
            !capture.owns_override() && capture.video_allowed(10, 0, true), "preserve the original physical output");
    require(!capture.begin(*first), "the rejected ticket cannot pause input later");

    require(capture.submit(20) == submit_result::pending && !capture.snapshot().failed,
      "a newly accepted selection clears the previous failure and gets a fresh generation");
    const auto next = capture.take_pending();
    require(next && next->generation > first->generation && capture.begin(*next), "start a verified capture");
    require(!capture.reject_before_capture(*next) && capture.observe_source(20, false), "preflight rejection is unavailable after capture starts");
    capture.video_sent(20, next->generation, 4, true);
    require(capture.presented(next->generation, 4, [](display_id id) { return id == 20; }), "retain the exact presentation barrier");

    require(capture.submit(30) == submit_result::pending, "request a second exact display");
    const auto third = capture.take_pending();
    require(third && capture.reject_before_capture(*third) && capture.owns_override() &&
            capture.video_allowed(20, next->generation, false) && capture.viewport_generation(20) == next->generation,
      "reject before capture without changing a previously confirmed exact viewport");
  }

  /** @brief Keep a presented ordinary selection across a locked desktop, with epoch-scoped proofs. */
  void check_service_display_handoff() {
    constexpr std::uint64_t ordinary_epoch = 11;
    constexpr std::uint64_t locked_epoch = 12;
    constexpr std::uint64_t restored_epoch = 13;
    constexpr display_id original = 10;
    constexpr display_id selected = 20;
    constexpr display_id fallback = 30;

    capture_target capture;
    capture.enable();
    capture.set_inventory_source(original);
    require(capture.submit(selected) == submit_result::pending, "queue an ordinary display selection");
    const auto request = capture.take_pending();
    require(request && capture.begin(*request) && capture.observe_source(selected, false), "start exact capture");
    capture.video_sent(selected, request->generation, 42, true, ordinary_epoch);
    require(capture.presented(request->generation, 42, [](display_id id) { return id == selected; }, ordinary_epoch),
            "complete the original handoff in its own epoch");

    require(capture.video_allowed(fallback, 0, true, locked_epoch, true) &&
            !capture.video_allowed(selected, request->generation, true, locked_epoch, true) &&
            !capture.video_allowed(fallback, 0, true, 0, true) &&
            capture.snapshot().active == selected && !capture.snapshot().pending,
            "only an admitted lock epoch can send a fallback, preserving the ordinary preference");
    require(!capture.video_allowed(fallback, 0, true, restored_epoch) &&
            capture.video_allowed(selected, request->generation, true, restored_epoch) &&
            capture.viewport_generation(selected) == request->generation,
            "ordinary recovery reuses the confirmed generation only on the exact output");

    require(capture.submit(original) == submit_result::pending, "queue another selection after restoring the desktop");
    const auto interrupted = capture.take_pending();
    require(interrupted && capture.begin(*interrupted) && capture.observe_source(original, false), "begin another handoff");
    capture.video_sent(original, interrupted->generation, 43, true, restored_epoch);
    bool confirmed = false;
    const auto check_viewport = [&](display_id) {
      confirmed = true;
      return true;
    };
    require(!capture.presented(interrupted->generation, 43, check_viewport, restored_epoch + 1) &&
            !capture.presented(interrupted->generation, 43, check_viewport, restored_epoch + 2) && !confirmed,
            "an interrupted switch cannot confirm on lock or after the next unlock");
    require(!capture.video_allowed(original, interrupted->generation, true, restored_epoch + 2),
            "a pending handoff with an earlier first frame cannot cross epochs");
    capture.video_sent(original, interrupted->generation, 44, true, restored_epoch + 2);
    require(!capture.presented(interrupted->generation, 44, check_viewport, restored_epoch),
            "the new epoch cannot append frames to the earlier presentation proof");
  }

  /** @brief Exercise media mode negotiation, old samples, and a locked desktop during a same-output handoff. */
  void check_media_configure() {
    fake_backend driver;
    driver.primary_refresh = 143.856;
    controller session;
    auto &capture = session.capture;
    capture.enable();
    capture.set_inventory_source(10);
    constexpr display_mode initial {1920, 1080, 60};
    constexpr display_mode target {1280, 720, 144};
    constexpr command configure {operation::configure, 10, target};
    constexpr command list {operation::list};
    bool authorized = true;
    const auto run = [&](command request, bool supported = true) {
      return session.apply(request, driver, [&] { return authorized; }, true, initial, supported);
    };

    require(!run(list, false).can_configure && run(configure, false).state == status::switch_unavailable,
      "unsupported hosts and clients do not advertise the media capability");
    require(run(list).can_configure && run({operation::configure, 20, target}).state == status::not_found,
      "change only the currently streamed output");
    driver.primary_refresh = 60;
    require(run(configure).state == status::mode_unavailable && !capture.snapshot().pending,
      "do not stage a requested cadence exceeding the current source");
    driver.primary_refresh = 143.856;
    authorized = false;
    require(run(configure).state == status::denied && !capture.snapshot().pending,
      "a revoked request cannot stage encoder work");
    authorized = true;
    const auto unchanged = run({operation::configure, 10, initial});
    require(unchanged.state == status::ok && unchanged.video_mode == initial && !unchanged.pending,
      "current starting mode can be acknowledged without scheduling capture");

    const auto queued = run(configure);
    require(queued.state == status::pending && queued.active == 10 && queued.pending == 10 &&
            queued.generation && !queued.first_frame && !queued.video_mode.width, "keep standard pending reply for a same-ID switch");
    require(run(configure).generation == queued.generation &&
            run({operation::configure, 10, {1280, 720, 120}}).state == status::busy &&
            run({operation::select, 10}).state == status::busy, "only identical requests coalesce");
    const auto rejected = capture.take_pending();
    require(rejected && capture.reject_before_capture(*rejected) && capture.media_settings().first == display_mode {} &&
            !capture.owns_override(), "a failed probe leaves capture and input at the old mode");

    require(run(configure).generation > queued.generation, "retry gets a new generation");
    const auto change = capture.take_pending();
    require(change && capture.begin(*change) && capture.media_settings() == std::pair {target, change->generation},
      "apply dimensions and cadence together when starting capture");
    std::uint32_t observed = 0;
    constexpr auto ordinary = 11u;
    constexpr auto locked = 12u;
    constexpr auto restored = 13u;
    require(capture.observe_source(10, false, &observed, rejected->generation) && !observed &&
            !capture.video_allowed(10, change->generation, true, ordinary),
      "an IDR from the old capture of the same output cannot be attributed to the new mode");
    require(capture.observe_source(10, false, &observed, change->generation) && observed == change->generation,
      "only a newly configured capture supplies the target generation");
    capture.video_sent(10, observed, 42, false, ordinary);
    require(!run(list).first_frame, "a repeated frame or interframe cannot establish the new mode");
    capture.video_sent(10, observed, 43, true, ordinary);
    require(run(list).first_frame == 43 && !run(list).video_mode.width, "firstFrame is provisional until presentation");
    require(capture.video_allowed(10, 0, true, locked, true) &&
            !capture.video_allowed(10, observed, true, locked, true) &&
            capture.media_settings(false).first == display_mode {}, "locked capture retains the confirmed mode");
    const auto input = [](display_id id) { return id == 10; };
    require(!capture.presented(observed, 43, input, locked) && !capture.presented(observed, 43, input, restored),
      "presentation cannot reuse the old desktop epoch");
    require(!capture.video_allowed(10, observed, false, restored) && capture.video_allowed(10, observed, true, restored),
      "resume the pending target only on a real ordinary IDR in the restored epoch");
    capture.video_sent(10, observed, 44, true, restored);
    require(run(list).first_frame == 44 && !capture.presented(observed, 43, input, restored) &&
            capture.presented(observed, 44, input, restored), "the restored desktop needs a newly sent frame proof");
    const auto confirmed = run(list);
    require(!confirmed.pending && confirmed.active == 10 && confirmed.video_mode == target &&
            capture.media_settings(false).first == target && driver.creations == 0 && driver.closes == 0,
      "commit the encoding mode without changing the source or its leases");
    require(run(configure).state == status::ok && !capture.take_pending(), "a confirmed mode is idempotent");
    std::uint32_t frame = 44;
    for (const auto mode : {display_mode {1920, 1080, 120}, initial, display_mode {1280, 720, 30}}) {
      require(run({operation::configure, 10, mode}).state == status::pending, "stage another encoding mode on the same output");
      const auto next = capture.take_pending();
      require(next && next->generation > observed && capture.begin(*next) &&
              capture.observe_source(10, false, &observed, next->generation) &&
              capture.media_settings() == std::pair {mode, next->generation}, "apply a fresh capture and encoder generation");
      capture.video_sent(10, observed, ++frame, true, restored);
      require(capture.presented(observed, frame, input, restored) && run(list).video_mode == mode, "confirm successive modes");
    }
    require(run({operation::configure, 10, initial}).state == status::pending &&
            capture.expired(std::chrono::steady_clock::now() + std::chrono::seconds {20}) &&
            capture.media_settings().first == display_mode {1280, 720, 30},
      "queued work has a deadline and leaves the confirmed mode intact");
    capture.expire_queued_media(std::chrono::steady_clock::now() + std::chrono::seconds {20});
    require(!capture.snapshot().pending && capture.snapshot().failed == 10 && capture.owns_override() &&
            capture.media_settings().first == display_mode {1280, 720, 30}, "timeout before start retains the old exact route");
  }

  /** @brief Model the Mac handoff of an already prepared capture and encoder to the live workers. */
  void check_prepared_media_activation() {
    capture_target capture;
    capture.enable();
    capture.set_inventory_source(10);
    constexpr display_mode mode {1280, 720, 120};
    constexpr display_mode old_mode {};
    bool candidate_open = false;
    unsigned activations = 0;
    const auto activate = [&] {
      ++activations;
      return candidate_open;
    };

    require(capture.submit(10, mode) == submit_result::pending, "stage media while keeping the old Mac source");
    const auto first = capture.take_pending();
    require(first && !capture.begin(*first, activate) && activations == 1 &&
            capture.media_settings().first == old_mode && capture.video_allowed(10, 0, true),
            "a stale or broken native candidate leaves the old video configuration active");
    require(capture.reject_before_capture(*first) && !capture.owns_override() && capture.snapshot().failed == 10,
            "failed arm restores the normal input route");

    candidate_open = true;
    require(!capture.begin(*first, activate) && activations == 1, "a discarded candidate can never publish its native guard");
    require(capture.submit(10, mode) == submit_result::pending, "stage a fresh candidate on the same source");
    const auto second = capture.take_pending();
    require(second && second->generation > first->generation && capture.begin(*second, activate) && activations == 2 &&
            !capture.begin(*second, activate) && activations == 2 && capture.media_settings().first == mode,
            "activate the current native candidate exactly once");
    std::uint32_t observed = 0;
    require(capture.observe_source(10, false, &observed, first->generation) && !observed &&
            !capture.video_allowed(10, second->generation, true), "drained capture cannot be tagged as the prepared successor");
    require(capture.observe_source(10, false, &observed, second->generation) &&
            capture.video_allowed(10, observed, true), "real samples from the adopted capture can establish the barrier");
    require(!capture.presented(observed, 0, [](display_id) { return true; }), "the private PTS zero probe is never a presentation proof");
    capture.video_sent(10, observed, 270, true);
    require(!capture.presented(observed, 269, [](display_id) { return true; }) &&
            capture.presented(observed, 270, [](display_id id) { return id == 10; }),
            "confirm only a frame sent using the existing stream's counter");
  }

  /** @brief Exercise the session cap, idempotent replay and confirmed lease removal. */
  void check_lease_capacity() {
    fake_backend driver;
    controller session;
    session.capture.enable();
    session.capture.set_inventory_source(10);
    const auto run = [&](const command &request) {
      return session.apply(request, driver, [] { return true; }, false, {1920, 1080, 60});
    };
    constexpr display_mode mode {1920, 1080, 60};
    constexpr unsigned capacity = 5;
    for (unsigned request = 1; request <= capacity; ++request) {
      driver.next_id = 99 + request;
      const auto created = run({operation::create, 0, mode, request});
      require(created.state == status::ok && created.affected == driver.next_id &&
              driver.mounted.size() == request, "five distinct same-mode requests must create five leases");
    }
    driver.next_id = 105;
    constexpr command sixth {operation::create, 0, mode, capacity + 1};
    const auto blocked = run(sixth);
    require(blocked.state == status::capacity && !blocked.can_create && driver.creations == capacity,
      "a sixth request must be rejected before native creation");
    const auto replay = run({operation::create, 0, mode, 3});
    require(replay.state == status::ok && replay.affected == 102 && driver.creations == capacity,
      "replaying a previous request at capacity must return its original lease");

    driver.close_succeeds = false;
    require(run({operation::remove, 102}).state == status::cleanup_unconfirmed && run(sixth).state == status::capacity,
      "unconfirmed removal keeps the session at capacity");
    driver.close_succeeds = true;
    const auto removed = run({operation::remove, 102});
    require(removed.state == status::ok && removed.can_create && driver.mounted.size() == capacity - 1,
      "confirmed removal releases exactly one lease");
    const auto replacement = run(sixth);
    require(replacement.state == status::ok && replacement.affected == 105 && driver.mounted.size() == capacity,
      "the previously rejected request may create after confirmed removal");
    require(run(sixth).affected == replacement.affected && driver.creations == capacity + 1,
      "repeating the replacement request must remain idempotent");
    require(session.cleanup() && driver.mounted.empty(), "clean up the capacity fixture");
  }
}

/** @brief Run the offline capture channel and lease regression. */
int main() {
  using enum operation;
  const auto default_create = parse("operation=create");
  require(default_create && default_create->mode == display_mode {} && default_create->create_request == 0,
    "a legacy create follows the active host mode and has no request token");
  require(parse("operation=create&fps=60&height=1080&width=1920").has_value(), "unordered create");
  require(parse("operation=select&id=4294967295").has_value(), "full Quartz ID");
  for (const auto rate : {30, 60, 120, 144}) {
    const auto change = parse("operation=configure&width=1920&height=1080&id=10&fps=" + std::to_string(rate));
    require(change && change->action == configure && change->id == 10 &&
            change->mode == display_mode {1920, 1080, static_cast<unsigned>(rate)}, "four nominal media rates parse");
  }
  const auto max_request = parse("operation=create&request=4294967295");
  require(max_request && max_request->create_request == 4294967295u && max_request->mode == display_mode {}, "full uint32 create request");
  for (auto invalid : {"", "operation=list&id=1", "operation=select&id=0", "operation=select&id=4294967296",
                       "operation=select&id=4&id=5", "operation=remove&operation=list&id=4",
                       "operation=create&width=1921&height=1080&fps=60", "operation=create&width=1920&height=1080",
                       "operation=remove&id=%31", "operation=create&id=10", "operation=list&", "operation=select&id=+4", "operation=get",
                       "operation=create&request=0", "operation=create&request=-1", "operation=create&request=4294967296",
                       "operation=create&request=41&request=42", "operation=list&request=41",
                       "operation=select&id=100&request=41", "operation=remove&id=100&request=41",
                       "operation=configure&id=10&width=1920&height=1080&fps=59",
                       "operation=configure&id=10&width=1921&height=1080&fps=60",
                       "operation=configure&id=10&width=1920&height=4322&fps=60",
                       "operation=configure&id=10&width=1920&fps=60",
                       "operation=configure&width=1920&height=1080&fps=60",
                       "operation=configure&id=10&width=1920&height=1080&fps=60&fps=144",
                       "operation=configure&id=10&width=1920&height=1080&fps=60&request=4"}) {
    require(!parse(invalid), invalid);
  }
  check_create_requests();
  check_lease_capacity();
  check_encoder_preflight_rejection();
  check_service_display_handoff();
  check_media_configure();
  check_prepared_media_activation();

  constexpr command create_1080 {create, 0, {1920, 1080, 60}};
  constexpr command to_primary {select, 10};
  constexpr command to_virtual {select, 100};
  constexpr command remove_virtual {remove, 100};
  constexpr command display_list {list};
  fake_backend driver;
  driver.primary_mode = {2560, 1440, 60};
  controller session;
  bool paired = false;
  const auto authorized = [&] { return paired; };
  const auto run = [&](const auto &request) { return session.apply(request, driver, authorized, true); };

  require(run(create_1080).state == status::denied && !driver.snapshots && !driver.creations, "denial before topology");
  paired = true;
  require(run(display_list).state == status::unsupported, "unarmed stream");
  session.capture.enable();
  require(run(display_list).state == status::not_ready && !driver.snapshots, "require real first target");
  require(!session.capture.report_initial(0) && !session.capture.report_initial(10) &&
    session.capture.observe_source(10, false) && session.capture.report_initial(10) &&
    !session.capture.report_initial(20), "one initial capture backed by a real source");
  const auto initial = run(display_list);
  require(initial.active == 10 && initial.can_create && initial.displays.size() == 2, "hide foreign lease");
  require(run(command {select, 99}).state == status::not_found, "foreign virtual target cannot be selected");
  require(run(command {remove, 10}).state == status::not_found, "system displays cannot be removed");

  driver.visible = false;
  auto created = run(create_1080);
  require(created.state == status::not_ready && driver.creations == 1 && session.exclusive(), "native handle without snapshot cannot report success");
  driver.visible = true;
  created = run(create_1080);
  require(created.state == status::ok && created.affected == 100 && created.active == 10 && driver.creations == 1, "idempotent create has actual target");
  const auto incompatible = session.apply(to_virtual, driver, authorized, true, {1920, 1200, 60});
  const auto incompatible_target = std::ranges::find(incompatible.displays, 100, &display::id);
  require(incompatible.state == status::incompatible_aspect && incompatible_target != incompatible.displays.end() &&
    !incompatible_target->selectable && !session.capture.take_pending(), "different negotiated aspect is rejected before capture work");
  driver.primary_mode = {3024, 1964, 60};
  require(run(to_virtual).state == status::incompatible_aspect, "different observed source aspect is rejected");
  driver.primary_mode = {2560, 1440, 60};
  const auto enable_route = [](display_id) { return true; };
  require(!session.capture.presented(1, 100, enable_route), "unsolicited presentation acknowledgement");
  auto selected = run(to_virtual);
  require(selected.state == status::pending && selected.active == 10 && selected.pending == 100, "no success before capture/input confirmation");
  require(!session.capture.expired() && session.capture.expired(std::chrono::steady_clock::now() + std::chrono::seconds {16}),
    "bounded wait for capture confirmation");
  require(run(to_virtual).state == status::pending, "repeat pending select");
  require(run(command {select, 20}).state == status::busy, "competing pending select");
  require(run(remove_virtual).state == status::in_use, "cannot remove pending capture");
  auto ticket = session.capture.take_pending();
  require(ticket.has_value() && !session.capture.take_pending(), "claim only once");
  require(session.capture.begin(*ticket), "capture waits for ordered input pause");
  require(!session.capture.video_allowed(10, 0, true) && !session.capture.video_allowed(100, ticket->generation, true),
    "neither old video nor an unobserved target can cross the boundary");
  std::uint32_t sample_generation = 0;
  require(session.capture.observe_source(100, false, &sample_generation) && sample_generation == ticket->generation,
    "first real exact source is tagged with the requested generation");
  require(run(display_list).generation == ticket->generation && !run(display_list).first_frame &&
    !session.capture.video_allowed(100, ticket->generation, false), "discard dummy and non-IDR output until the first sent target IDR");
  require(!session.capture.presented(ticket->generation, 0xffffffffu, enable_route), "a captured or encoded frame is not yet sent");
  session.capture.video_sent(20, ticket->generation, 20, true);
  session.capture.video_sent(100, ticket->generation, 21, false);
  require(!run(display_list).first_frame, "wrong target and non-IDR cannot be published");
  session.capture.video_sent(100, ticket->generation, 0xffffffffu, true);
  session.capture.video_sent(100, ticket->generation, 1, false);
  require(run(display_list).active == 10 && run(display_list).first_frame == 0xffffffffu, "wire retains old active until barrier");
  require(!session.capture.presented(ticket->generation + 1, 1, enable_route), "different generation cannot be accepted");
  require(!session.capture.presented(ticket->generation, 0, enable_route), "a hole in wrapped frame numbers was never sent");
  require(!session.capture.presented(ticket->generation, 2, enable_route), "future frame was never sent");
  require(!session.capture.presented(ticket->generation, 1, [](display_id) { return false; }), "input route must be ready");
  require(session.capture.presented(ticket->generation, 1, enable_route), "accept an actual wrapped frame in this encrypted generation");
  require(!session.capture.presented(ticket->generation, 1, enable_route), "duplicate presentation cannot thaw input again");
  require(run(to_virtual).state == status::ok && run(display_list).active == 100, "confirm exact and deduplicate completed selection");
  require(run(display_list).can_select, "switch capability remains after confirmation");
  require(run(remove_virtual).state == status::in_use, "cannot remove confirmed live target");
  driver.ready = false;
  require(session.lost_target() && !run(display_list).active, "disappeared target must not be reported active");
  driver.ready = true;
  require(run(to_primary).state == status::pending && run(remove_virtual).state == status::in_use, "protect the previous capture while switching");
  const auto restore = session.capture.take_pending();
  require(restore && restore->generation != ticket->generation && session.capture.begin(*restore) &&
    session.capture.observe_source(10, false), "explicit physical target gets a fresh generation");
  session.capture.video_sent(10, restore->generation, 0, true);
  require(run(display_list).first_frame.has_value() && *run(display_list).first_frame == 0,
    "a real first frame at the uint32 rollover is present and distinct from an absent frame");
  require(!session.capture.presented(ticket->generation, 1, enable_route) &&
    session.capture.presented(restore->generation, 0, enable_route), "old generations cannot enable the new target's route");
  driver.close_succeeds = false;
  require(run(remove_virtual).state == status::cleanup_unconfirmed && driver.closes == 1, "unconfirmed native close cannot report success");
  require(run(to_virtual).state == status::not_ready, "retiring lease is not selectable");
  driver.close_succeeds = true;
  require(run(remove_virtual).state == status::ok && driver.closes == 2, "retry native removal");
  require(run(remove_virtual).state == status::ok && driver.closes == 2, "repeat removal is idempotent");
  require(run(create_1080).state == status::not_ready && driver.closes == 3, "reject Quartz ID reuse within one stream");
  driver.next_id = 101;
  driver.revoke_on_create = &paired;
  require(run(create_1080).state == status::denied && driver.closes == 4 && driver.mounted.empty(), "rollback created lease when authorization has expired");
  paired = true;
  driver.revoke_on_create = nullptr;
  require(run(create_1080).state == status::ok, "fresh authorized create");
  require(run(command {select, 101}).state == status::pending, "shutdown with queued target");
  const auto queued = session.capture.take_pending();
  session.capture.close();
  require(queued && !session.capture.presented(queued->generation, 2, enable_route) && !session.capture.take_pending() && !driver.mounted.empty(),
    "close requests before joining while keeping the lease alive");
  require(session.cleanup() && driver.mounted.empty(), "release after capture and input teardown");

  controller staging;
  fake_backend staging_driver;
  constexpr command create_default {create};
  const auto stage = [&](const auto &request) { return staging.apply(request, staging_driver, authorized, false); };
  staging.capture.enable();
  encoded_display_source encoder;
  encoder.observe(0, 1, true);
  require(!encoder.for_packet(1) && !staging.capture.report_inventory_ready(10), "placeholder cannot confirm a capture ID");
  require(staging.capture.observe_source(10, true), "first real frame records its Quartz ID");
  encoder.observe(10, 5, true);
  require(!encoder.for_packet(4) && encoder.for_packet(5) == 10 && encoder.for_packet(6) == 10 && encoder.allows_inventory(),
    "delayed placeholders remain untagged while real output and encoded duplicates retain the ID");
  require(stage(display_list).state == status::not_ready && !staging.capture.report_initial(20),
    "sender must confirm the exact observed source before listing");
  require(staging.capture.report_initial(encoder.for_packet(5)), "host source can be confirmed before lease exclusion is published");
  require(stage(display_list).active == 10 && !stage(display_list).can_create, "list works while staging remains gated");
  require(stage(to_virtual).state == status::switch_unavailable && !staging.capture.take_pending(), "production select cannot queue capture work");
  require(stage(create_default).state == status::not_ready && staging_driver.creations == 0, "cannot stage until capture excludes staged leases");
  require(staging.capture.report_inventory_ready(10) && stage(display_list).can_create && !stage(display_list).can_select,
    "inventory and live selection capabilities are independent");
  staging_driver.primary_refresh = 0;
  require(stage(create_default).state == status::mode_unavailable && staging_driver.creations == 0, "unknown refresh without a session rate");
  {
    fake_backend variable_refresh;
    variable_refresh.primary_refresh = 0;
    controller live;
    live.capture.enable();
    require(live.capture.observe_source(10, true) && live.capture.report_inventory_ready(10), "confirm the variable-refresh source");
    const auto created = live.apply(create_default, variable_refresh, authorized, true, {3024, 1964, 30});
    require(created.state == status::ok && variable_refresh.requested_mode == display_mode {3024, 1964, 30},
      "use the negotiated frame rate while preserving a variable-refresh screen's shape");
    require(live.cleanup(), "clean up the fallback monitor");
  }
  staging_driver.primary_refresh = 59.94;
  staging_driver.primary_mode.width = 3025;
  require(stage(create_default).state == status::mode_unavailable, "an unrepresentable host mode is rejected");
  staging_driver.primary_mode.width = 3024;
  const auto matched = stage(create_default);
  require(matched.state == status::ok && matched.active == 10 && staging_driver.requested_mode == display_mode {3024, 1964, 60},
    "host native non-16:9 dimensions and rounded refresh are retained");
  require(stage(create_default).affected == matched.affected && staging_driver.creations == 1, "default create retries reuse the mode");
  staging.capture.suspend_inventory();
  require(!stage(display_list).active, "drop an unconfirmed source from the published snapshot");
  require(stage(remove_virtual).state == status::not_ready && staging_driver.closes == 0, "do not detach a lease when ordinary capture protection is uncertain");
  require(staging.capture.report_inventory_ready(10) && stage(remove_virtual).state == status::ok, "remove only staged, non-capture lease");
  staging_driver.next_id = 101;
  require(stage(create_1080).state == status::ok && staging_driver.requested_mode == display_mode {1920, 1080, 60}, "explicit override is still available");
  require(!staging.capture.observe_source(20, true) && staging.capture.snapshot().source_lost &&
    !staging.capture.report_inventory_ready(10) && stage(display_list).state == status::not_ready,
    "a changed source revokes inventory and late packets cannot restore it");
  require(staging.cleanup(), "staging lease cleanup");

  controller windows_inventory;
  fake_backend windows_driver;
  windows_inventory.capture.enable();
  const auto windows = [&](const auto &request) {
    return windows_inventory.apply(request, windows_driver, authorized, false, {1920, 1080, 60});
  };
  require(windows(display_list).state == status::not_ready, "Windows inventory requires a transmitted source");
  windows_inventory.capture.set_inventory_source(10);
  const auto windows_created = windows(create_1080);
  require(windows_created.state == status::ok && windows_created.active == 10 && !windows_created.can_select,
    "Windows can stage a new display while the original remains the capture target");
  windows_inventory.capture.set_inventory_source(windows_created.affected);
  require(windows(remove_virtual).state == status::in_use, "Windows cannot remove the source that is still streaming");
  windows_inventory.capture.set_inventory_source(0);
  require(windows(remove_virtual).state == status::not_ready, "Windows cannot remove a display while the source is uncertain");
  windows_inventory.capture.set_inventory_source(10);
  require(windows(remove_virtual).state == status::ok && windows_driver.mounted.empty(),
    "Windows can remove its staged display once the physical capture source is confirmed");

  controller windows_switch;
  fake_backend windows_switch_driver;
  windows_switch_driver.primary_mode = {1920, 1080, 60};
  windows_switch.capture.enable();
  windows_switch.capture.set_inventory_source(10);
  const auto windows_control = [&](const command &request) {
    return windows_switch.apply(request, windows_switch_driver, authorized, true, {1920, 1080, 60});
  };
  const auto virtual_screen = windows_control(create_1080);
  require(virtual_screen.state == status::ok && virtual_screen.can_select, "opted-in Windows session can select its staged display");
  const auto select_screen = [&](display_id target, display_id previous, std::uint32_t first_frame) {
    require(windows_control(command {select, target}).state == status::pending, "request exact Windows capture");
    const auto ticket = windows_switch.capture.take_pending();
    require(ticket && windows_switch.capture.begin(*ticket), "pause the old input route before capture");
    require(windows_switch.capture.viewport_generation(target) == ticket->generation &&
      windows_switch.capture.viewport_generation(previous) != ticket->generation, "bind the new pointer viewport to the new generation");
    require(!windows_switch.capture.video_allowed(previous, 0, true), "discard old capture packets after switching starts");
    std::uint32_t observed = 0;
    require(windows_switch.capture.observe_source(target, false, &observed) && observed == ticket->generation, "tag only an exact target frame");
    require(!windows_switch.capture.video_allowed(target, observed, false) &&
      windows_switch.capture.video_allowed(target, observed, true), "wait for a real target keyframe");
    windows_switch.capture.video_sent(target, observed, first_frame, true);
    require(!windows_switch.capture.presented(observed, first_frame, [](auto) { return false; }) &&
      windows_control(display_list).active == previous, "a matching frame cannot reopen pointer input through a stale viewport");
    require(windows_switch.capture.presented(observed, first_frame, [target](auto id) { return id == target; }) &&
      windows_control(display_list).active == target, "confirm both the target frame and pointer coordinates");
  };
  select_screen(virtual_screen.affected, 10, 42);
  require(windows_control(command {remove, virtual_screen.affected}).state == status::in_use, "do not remove the currently captured virtual display");
  select_screen(10, virtual_screen.affected, 86);
  require(windows_control(command {remove, virtual_screen.affected}).state == status::ok, "return to the physical screen and release the virtual display");

  std::puts("Aurora display command, create request replay, capture acknowledgement and lease lifecycle passed");
}
#endif
