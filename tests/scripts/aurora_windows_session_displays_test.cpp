/**
 * @file tests/scripts/aurora_windows_session_displays_test.cpp
 * @brief Exercise Windows display leasing with a simulated WinApiLayer.
 */
#include "src/platform/windows/aurora_session_displays_detail.h"

#include <display_device/windows/win_api_utils.h>

#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <utility>

namespace {
  using namespace aurora::session_display;
  using namespace display_device;
  using aurora::session_display::windows_detail::windows_display_backend;

  #define CHECK(condition) do { if (!(condition)) throw std::runtime_error(#condition); } while (false)

  const LUID adapter {3, 0};
  constexpr UINT32 virtual_target = 42;
  constexpr UINT32 existing_virtual = 41;
  constexpr UINT32 other_driver = 43;

  DISPLAYCONFIG_PATH_INFO path(UINT32 target, UINT32 source, bool active) {
    DISPLAYCONFIG_PATH_INFO result {};
    result.sourceInfo.adapterId = result.targetInfo.adapterId = adapter;
    result.sourceInfo.id = source;
    result.targetInfo.id = target;
    result.targetInfo.targetAvailable = TRUE;
    result.targetInfo.rotation = DISPLAYCONFIG_ROTATION_IDENTITY;
    result.targetInfo.scaling = DISPLAYCONFIG_SCALING_IDENTITY;
    result.targetInfo.refreshRate = {60, 1};
    result.targetInfo.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
    result.flags = active ? DISPLAYCONFIG_PATH_ACTIVE : 0;
    win_utils::setCloneGroupId(result, {});
    win_utils::setSourceIndex(result, {});
    win_utils::setTargetIndex(result, {});
    win_utils::setDesktopIndex(result, {});
    return result;
  }

  void append_active(PathAndModeData &data, UINT32 target, UINT32 source, LONG x, LONG y, UINT32 width = 1920) {
    auto display = path(target, source, true);
    DISPLAYCONFIG_MODE_INFO source_mode {};
    source_mode.adapterId = adapter;
    source_mode.id = source;
    source_mode.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
    source_mode.sourceMode = {width, 1080, DISPLAYCONFIG_PIXELFORMAT_32BPP, {x, y}};
    win_utils::setSourceIndex(display, static_cast<UINT32>(data.m_modes.size()));
    data.m_modes.push_back(source_mode);

    DISPLAYCONFIG_MODE_INFO target_mode {};
    target_mode.adapterId = adapter;
    target_mode.id = target;
    target_mode.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_TARGET;
    target_mode.targetMode.targetVideoSignalInfo.activeSize = {width, 1080};
    win_utils::setTargetIndex(display, static_cast<UINT32>(data.m_modes.size()));
    data.m_modes.push_back(target_mode);
    data.m_paths.push_back(display);
  }

  class fake_api final: public WinApiLayerInterface {
  public:
    PathAndModeData active;
    std::vector<DISPLAYCONFIG_PATH_INFO> standby;
    std::function<void(const PathAndModeData &)> during_validation;
    std::function<void(PathAndModeData &)> after_apply;
    bool reject_validate = false;
    bool reject_apply = false;
    bool swap_target_id = false;
    int validates = 0;
    int writes = 0;

    fake_api() {
      append_active(active, 1, 1, 0, 0);
      append_active(active, 2, 2, -1600, 160, 1600);
      append_active(active, existing_virtual, 3, 1920, 20, 1280);
      standby = {path(virtual_target, 1, false), path(other_driver, 4, false), path(virtual_target, 5, false)};
    }

    std::optional<PathAndModeData> queryDisplayConfig(QueryType type) const override {
      auto result = active;
      if (type == QueryType::All) result.m_paths.insert(result.m_paths.end(), standby.begin(), standby.end());
      return result;
    }

    LONG setDisplayConfig(std::vector<DISPLAYCONFIG_PATH_INFO> paths, std::vector<DISPLAYCONFIG_MODE_INFO> modes,
        UINT32 flags) override {
      constexpr UINT32 base = SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_VIRTUAL_MODE_AWARE;
      CHECK((flags == (base | SDC_VALIDATE) || flags == (base | SDC_APPLY)));
      for (const auto &entry : paths) {
        const auto source = win_utils::getSourceIndex(entry, modes);
        CHECK(source && modes[*source].id == entry.sourceInfo.id);
        const UINT32 target_index = entry.targetInfo.targetModeInfoIdx;
        CHECK(target_index == DISPLAYCONFIG_PATH_TARGET_MODE_IDX_INVALID ||
          (target_index < modes.size() && modes[target_index].id == entry.targetInfo.id));
      }
      if (flags & SDC_VALIDATE) {
        ++validates;
        if (auto hook = std::exchange(during_validation, {})) hook({paths, modes});
        return reject_validate ? ERROR_BAD_CONFIGURATION : ERROR_SUCCESS;
      }
      ++writes;
      if (reject_apply) return ERROR_BAD_CONFIGURATION;
      active = {std::move(paths), std::move(modes)};
      if (auto hook = std::exchange(after_apply, {})) hook(active);
      return ERROR_SUCCESS;
    }

    std::string getDeviceId(const DISPLAYCONFIG_PATH_INFO &entry) const override {
      const auto id = entry.targetInfo.id;
      return "fixture-" + std::to_string(id) + (id == virtual_target && swap_target_id ? "-changed" : "");
    }
    std::string getDisplayName(const DISPLAYCONFIG_PATH_INFO &entry) const override {
      return R"(\\.\DISPLAY)" + std::to_string(entry.sourceInfo.id);
    }
    std::string getFriendlyName(const DISPLAYCONFIG_PATH_INFO &entry) const override {
      return getDeviceId(entry);
    }
    std::string getMonitorDevicePath(const DISPLAYCONFIG_PATH_INFO &entry) const override {
      return getDeviceId(entry);
    }

    std::string getErrorString(LONG) const override { return {}; }
    bool wakeDisplay(std::chrono::milliseconds) override { return false; }
    bool keepDisplayAwake() override { return false; }
    bool restorePowerRequest() override { return false; }
    std::vector<std::byte> getEdid(const DISPLAYCONFIG_PATH_INFO &) const override { return {}; }
    std::optional<HdrState> getHdrState(const DISPLAYCONFIG_PATH_INFO &) const override { return {}; }
    bool setHdrState(const DISPLAYCONFIG_PATH_INFO &, HdrState) override { return false; }
    std::optional<Rational> getDisplayScale(std::string_view, const DISPLAYCONFIG_SOURCE_MODE &) const override { return {}; }
  };

  struct fixture {
    std::shared_ptr<fake_api> api = std::make_shared<fake_api>();
    windows_display_backend platform {api, [](const auto &entry) {
      return entry.targetInfo.id == virtual_target || entry.targetInfo.id == existing_virtual;
    }};
    status result = status::unavailable;

    std::unique_ptr<lease> create() {
      return platform.create({1920, 1080, 60}, result);
    }
  };

  const DISPLAYCONFIG_SOURCE_MODE &mode_for(const fake_api &api, UINT32 id) {
    const auto entry = std::ranges::find_if(api.active.m_paths, [id](const auto &candidate) {
      return candidate.targetInfo.id == id;
    });
    CHECK(entry != api.active.m_paths.end());
    const auto *mode = win_utils::getSourceMode(win_utils::getSourceIndex(*entry, api.active.m_modes), api.active.m_modes);
    CHECK(mode);
    return *mode;
  }

  void extension_and_reuse() {
    fixture f;
    CHECK(f.platform.available());
    const auto physical = f.platform.capture_id(R"(\\.\DISPLAY1)");
    CHECK(physical);
    auto lease = f.create();
    CHECK(lease && f.result == status::ok && lease->ready() && !f.platform.available());
    CHECK(f.api->active.m_paths.size() == 4 && f.api->writes == 1 && f.api->validates == 1);
    CHECK(mode_for(*f.api, 1).position.x == 0 && mode_for(*f.api, 2).position.x == -1600);
    CHECK(mode_for(*f.api, existing_virtual).position.y == 20);
    const auto &added = mode_for(*f.api, virtual_target);
    CHECK(added.position.x == 3200 && added.position.y == 20 && added.width == 1920 && added.height == 1080);
    const auto leased_id = lease->id();
    CHECK(f.platform.capture_id(R"(\\.\DISPLAY1)") == physical);
    CHECK(f.platform.capture_id(R"(\\.\display5)") == leased_id);
    CHECK(f.platform.capture_name(physical) == R"(\\.\DISPLAY1)");
    CHECK(f.platform.capture_name(leased_id) == R"(\\.\DISPLAY5)");
    CHECK(!f.platform.capture_name(leased_id + 50));
    const auto inventory = f.platform.topology();
    CHECK(inventory && inventory->size() == 4);
    const auto item = std::ranges::find(*inventory, leased_id, &display::id);
    CHECK(item != inventory->end() && item->owned_virtual && item->ready);

    // A local topology change after activation must survive closing the lease.
    append_active(f.api->active, 10, 10, -3200, 0, 1600);
    CHECK(lease->close() && lease->close() && !lease->ready());
    CHECK(f.api->writes == 2 && f.api->active.m_paths.size() == 4);
    CHECK(mode_for(*f.api, 10).position.x == -3200 && mode_for(*f.api, existing_virtual).position.x == 1920);
    CHECK(f.platform.capture_id(R"(\\.\DISPLAY5)") == 0);
    CHECK(!f.platform.capture_name(leased_id));

    const auto again = f.create();
    CHECK(again && again->id() != leased_id && f.platform.capture_id(R"(\\.\DISPLAY5)") == again->id());
  }

  void accept_driver_layout_adjustments() {
    fixture f;
    f.api->after_apply = [](auto &applied) {
      applied.m_paths.front().targetInfo.refreshRate = {60000, 1001};
      auto &extended = applied.m_paths.back();
      auto &source = applied.m_modes[*win_utils::getSourceIndex(extended, applied.m_modes)];
      source.sourceMode.position.y += 10;
      extended.sourceInfo.id = source.id = 8;
    };
    const auto lease = f.create();
    CHECK(lease && lease->ready() && f.api->writes == 1);
    CHECK(f.platform.capture_name(lease->id()) == R"(\\.\DISPLAY8)");
    auto &live = f.api->active.m_paths.back();
    auto &current_mode = f.api->active.m_modes[*win_utils::getSourceIndex(live, f.api->active.m_modes)].sourceMode;
    current_mode.width = 1280;
    current_mode.height = 720;
    CHECK(lease->ready() && f.platform.capture_name(lease->id()) == R"(\\.\DISPLAY8)");

    f.api->after_apply = [](auto &applied) {
      applied.m_paths.front().targetInfo.refreshRate = {60, 1};
    };
    CHECK(lease->close() && f.api->writes == 2 && f.api->active.m_paths.size() == 3);
  }

  /** @brief A temporary shared source must not take over a selected physical output's ID. */
  void exact_capture_after_topology_transition() {
    fixture f;
    const auto secondary = f.platform.capture_id(R"(\\.\DISPLAY2)");
    const auto virtual_output = f.platform.capture_id(R"(\\.\DISPLAY3)");
    CHECK(secondary && virtual_output);

    const auto extended = f.api->active;
    auto &primary_path = f.api->active.m_paths[0];
    auto &secondary_path = f.api->active.m_paths[1];
    secondary_path.sourceInfo = primary_path.sourceInfo;
    // Put the selected target first to catch a lookup that keeps the first clone.
    std::swap(primary_path, secondary_path);
    CHECK(!f.platform.capture_name(secondary));
    CHECK(f.platform.capture_id(R"(\\.\DISPLAY1)") == 0);
    CHECK(f.platform.capture_name(virtual_output) == R"(\\.\DISPLAY3)");

    // While only the virtual output is usable, the old exact lookup must stay unresolved.
    f.api->active = {};
    append_active(f.api->active, existing_virtual, 3, 0, 0);
    CHECK(!f.platform.capture_name(secondary));
    CHECK(f.platform.capture_id(R"(\\.\DISPLAY3)") == virtual_output);

    // The secondary returns under a new GDI name and another target takes its old name.
    f.api->active = extended;
    auto &returned = f.api->active.m_paths[1];
    returned.sourceInfo.id = 7;
    f.api->active.m_modes[returned.sourceInfo.sourceModeInfoIdx].id = 7;
    append_active(f.api->active, 10, 2, -3200, 0, 1600);
    CHECK(f.platform.capture_name(secondary) == R"(\\.\DISPLAY7)");
    CHECK(f.platform.capture_id(R"(\\.\DISPLAY7)") == secondary);
    CHECK(f.platform.capture_id(R"(\\.\DISPLAY2)") != secondary);
    CHECK(f.api->writes == 0 && f.api->validates == 0);
  }

  void failure_paths() {
    {
      fixture f;
      f.api->standby.pop_back();
      CHECK(!f.platform.available() && !f.create() && f.api->validates == 0);
    }
    {
      fixture f;
      f.api->reject_validate = true;
      CHECK(!f.create() && f.result == status::mode_unavailable && f.api->writes == 0);
    }
    {
      fixture f;
      f.api->during_validation = [&](const auto &submitted) { f.api->active = submitted; };
      CHECK(!f.create() && f.api->writes == 0 && f.api->active.m_paths.size() == 4);
      const auto inventory = f.platform.topology();
      CHECK(inventory && std::ranges::none_of(*inventory, &display::owned_virtual));
    }
    {
      fixture f;
      f.api->after_apply = [](auto &applied) { applied.m_modes.back().sourceMode.width = 1280; };
      CHECK(!f.create() && f.result == status::mode_unavailable);
      CHECK(f.api->writes == 2 && f.api->active.m_paths.size() == 3);
      CHECK(mode_for(*f.api, 2).position.x == -1600 && mode_for(*f.api, existing_virtual).position.x == 1920);
    }
    {
      fixture f;
      f.api->after_apply = [&](auto &applied) {
        applied.m_modes.back().sourceMode.width = 1280;
        f.api->reject_validate = true;
      };
      CHECK(!f.create() && f.result == status::cleanup_unconfirmed);
      CHECK(f.api->writes == 1 && !f.platform.available());
    }
    {
      fixture f;
      const auto lease = f.create();
      CHECK(lease);
      f.api->swap_target_id = true;
      CHECK(!lease->close() && f.api->writes == 1);
      f.api->swap_target_id = false;
      f.api->during_validation = [&](const auto &) { f.api->swap_target_id = true; };
      CHECK(!lease->close() && f.api->writes == 1);
      f.api->swap_target_id = false;
      f.api->reject_apply = true;
      CHECK(!lease->close() && lease->ready());
      f.api->reject_apply = false;
      CHECK(lease->close());
    }
    {
      fixture f;
      const auto lease = f.create();
      CHECK(lease);
      // The user can make the leased output primary after creating it.
      f.api->active.m_modes.front().sourceMode.position.x = 3200;
      f.api->active.m_modes.back().sourceMode.position = {0, 0};
      CHECK(lease->ready() && lease->close() && f.api->writes == 2);
      CHECK(f.api->active.m_paths.size() == 3 && mode_for(*f.api, 1).position.x == 0);
    }
  }

  void controller_readd() {
    fixture f;
    controller owner;
    const auto source = f.platform.capture_id(R"(\\.\DISPLAY1)");
    owner.capture.enable();
    CHECK(owner.capture.observe_source(source, true) && owner.capture.report_inventory_ready(source));
    const auto authorized = [] { return true; };
    const command add {operation::create, 0, {1920, 1080, 60}};
    const auto first = owner.apply(add, f.platform, authorized, false);
    CHECK(first.state == status::ok && first.affected && first.active == source);
    const auto retired = owner.apply({operation::remove, first.affected}, f.platform, authorized, false);
    CHECK(retired.state == status::ok && retired.affected == first.affected);
    const auto second = owner.apply(add, f.platform, authorized, false);
    CHECK(second.state == status::ok && second.affected && second.affected != first.affected);
    const auto replay = owner.apply({operation::remove, first.affected}, f.platform, authorized, false);
    CHECK(replay.state == status::ok && f.platform.capture_id(R"(\\.\DISPLAY5)") == second.affected);
    CHECK(owner.cleanup() && f.api->active.m_paths.size() == 3);
  }

  void privacy_topology_precedes_capture(bool keep_existing_virtual) {
    fixture f;
    controller owner;
    f.api->active = {};
    append_active(f.api->active, 1, 1, 0, 0);
    append_active(f.api->active, 2, 2, 1920, 0);
    if (keep_existing_virtual) append_active(f.api->active, existing_virtual, 3, -1920, 0);
    const auto before = f.api->active;
    const auto old_source = f.platform.capture_id(R"(\\.\DISPLAY1)");
    owner.capture.enable();
    owner.capture.set_inventory_source(old_source);
    const auto output_id = keep_existing_virtual ? existing_virtual : virtual_target;
    const auto virtual_device = f.api->getDeviceId(path(output_id, 5, true));
    const display_mode stream_mode {1920, 1080, 60};
    CHECK(f.platform.display_off_inventory(virtual_device, stream_mode).state == status::not_ready);

    f.api->active = {};
    append_active(f.api->active, output_id, 5, 0, 0);
    const auto display_off = f.platform.display_off_inventory(virtual_device, stream_mode);
    CHECK(display_off.state == status::ok && display_off.displays.size() == 1);
    CHECK(display_off.active && display_off.active != old_source);
    CHECK(owner.capture.snapshot().active == old_source);
    const auto &output = display_off.displays.front();
    CHECK(output.id == display_off.active && output.ready && output.virtual_output &&
          output.width == 1920 && output.height == 1080 && !output.removable && !output.selectable);
    CHECK(!display_off.can_create && !display_off.can_select && !display_off.can_configure);
    CHECK(f.platform.display_off_inventory("unrelated-device", stream_mode).state == status::not_ready);
    f.api->active = before;
    CHECK(f.platform.display_off_inventory(virtual_device, stream_mode).state == status::not_ready);

    owner.capture.set_inventory_source(display_off.active);
    const auto restoring = owner.list_without_capture(f.platform, [] { return true; }, stream_mode);
    CHECK(restoring.state == status::ok && !restoring.active && !restoring.can_select && !restoring.can_create);
    CHECK(restoring.displays.size() == (keep_existing_virtual ? 3u : 2u));
    CHECK(owner.capture.snapshot().active == display_off.active);
    CHECK(owner.list_without_capture(f.platform, [] { return false; }, stream_mode).state == status::denied);
    CHECK(std::ranges::any_of(restoring.displays, [&](const auto &row) { return row.id == display_off.active; }) == keep_existing_virtual);
    owner.capture.set_inventory_source(old_source);
    const auto restored = owner.apply({operation::list}, f.platform, [] { return true; }, true, stream_mode);
    CHECK(restored.state == status::ok && restored.active == old_source && restored.can_select);
  }
}

int main() {
  try {
    extension_and_reuse();
    accept_driver_layout_adjustments();
    exact_capture_after_topology_transition();
    failure_paths();
    controller_readd();
    privacy_topology_precedes_capture(false);
    privacy_topology_precedes_capture(true);
    std::puts("PASS: temporary extension, stable capture mapping, new lease IDs and precise rollback");
  } catch (const std::exception &error) {
    std::fprintf(stderr, "Windows display fixture failed: %s\n", error.what());
    return 1;
  }
}
