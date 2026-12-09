/**
 * @file tests/scripts/aurora_windows_session_displays_test.cpp
 * @brief Exercise Windows display leasing with a simulated WinApiLayer.
 */
#include "src/platform/windows/aurora_session_displays_detail.h"

#include <display_device/windows/win_api_utils.h>

#include <algorithm>
#include <cstdio>
#include <map>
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
    std::map<UINT32, std::optional<HdrState>> hdr;
    std::map<UINT32, HdrState> hdr_after_apply;
    std::vector<UINT32> hdr_writes;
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
      for (const auto &path : active.m_paths) {
        const auto reset = hdr_after_apply.find(path.targetInfo.id);
        if (reset != hdr_after_apply.end()) hdr[reset->first] = reset->second;
      }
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
    std::optional<HdrState> getHdrState(const DISPLAYCONFIG_PATH_INFO &entry) const override {
      const auto found = hdr.find(entry.targetInfo.id);
      return found == hdr.end() ? std::nullopt : found->second;
    }
    bool setHdrState(const DISPLAYCONFIG_PATH_INFO &entry, HdrState state) override {
      hdr_writes.push_back(entry.targetInfo.id);
      hdr[entry.targetInfo.id] = state;
      return true;
    }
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

  /** @brief Simulate independent HDR resets on physical monitors during add, remove and rollback. */
  void preserve_hdr() {
    for (const bool rollback : {false, true}) {
      fixture f;
      append_active(f.api->active, 10, 10, -3200, 0, 1600);
      f.api->hdr = {{1, HdrState::Enabled}, {2, HdrState::Disabled}, {10, HdrState::Enabled}, {existing_virtual, std::nullopt},
        {virtual_target, HdrState::Enabled}};
      f.api->hdr_after_apply = {{1, HdrState::Disabled}, {2, HdrState::Enabled}, {virtual_target, HdrState::Disabled}};
      if (rollback) f.api->after_apply = [](auto &data) { data.m_modes.back().sourceMode.width = 1280; };
      const auto lease = f.create();
      CHECK(f.api->hdr[1] == HdrState::Enabled && f.api->hdr[2] == HdrState::Disabled);
      CHECK((f.api->hdr_writes == std::vector<UINT32> {1, 2}));
      if (rollback) {
        CHECK(!lease && f.result == status::mode_unavailable && f.api->writes == 2);
      } else {
        CHECK(lease);
        f.api->hdr_writes.clear();
        // A user can change HDR during streaming. Close uses a fresh snapshot.
        f.api->hdr[10] = HdrState::Disabled;
        f.api->hdr_after_apply[10] = HdrState::Enabled;
        CHECK(lease->close());
        CHECK(f.api->hdr[1] == HdrState::Enabled && f.api->hdr[2] == HdrState::Disabled);
        CHECK(f.api->hdr[10] == HdrState::Disabled);
        CHECK((f.api->hdr_writes == std::vector<UINT32> {1, 2, 10}));
      }
      CHECK(!f.api->hdr[existing_virtual]);
    }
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
      const auto saved = f.api->active;
      f.api->active.m_modes.front().sourceMode.position.x = 3200;
      f.api->active.m_modes.back().sourceMode.position = {0, 0};
      CHECK(!lease->close() && f.api->writes == 1);
      f.api->active = saved;
      CHECK(lease->close());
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
}

int main() {
  try {
    extension_and_reuse();
    exact_capture_after_topology_transition();
    preserve_hdr();
    failure_paths();
    controller_readd();
    std::puts("PASS: temporary extension, stable capture mapping, lease IDs, HDR preservation and rollback");
  } catch (const std::exception &error) {
    std::fprintf(stderr, "Windows display fixture failed: %s\n", error.what());
    return 1;
  }
}
