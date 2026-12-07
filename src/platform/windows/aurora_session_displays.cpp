/**
 * @file src/platform/windows/aurora_session_displays.cpp
 * @brief Lease an inactive MttVDD target without replacing the Windows desktop layout.
 */
#include "aurora_session_displays_detail.h"
#include <atomic>

#include <display_device/windows/win_api_layer.h>
#include <display_device/windows/win_api_utils.h>

#include <setupapi.h>

#include <algorithm>
#include <cmath>
#include <compare>
#include <cwchar>
#include <limits>
#include <map>
#include <mutex>
#include <tuple>
#include <utility>

namespace aurora::session_display {
  namespace {
    using display_device::PathAndModeData;
    using display_device::QueryType;
    using display_device::WinApiLayerInterface;
    namespace win = display_device::win_utils;

    constexpr auto topology_flags = SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_VIRTUAL_MODE_AWARE;

    struct endpoint {
      LONG adapter_high;
      DWORD adapter_low;
      UINT32 id;
      auto operator<=>(const endpoint &) const = default;
    };

    template<class Info>
    endpoint address(const Info &info) {
      return {info.adapterId.HighPart, info.adapterId.LowPart, info.id};
    }

    struct target {
      endpoint path;
      std::string device_id;
      auto operator<=>(const target &) const = default;
    };

    const DISPLAYCONFIG_SOURCE_MODE *source_mode(const PathAndModeData &data, const DISPLAYCONFIG_PATH_INFO &path) {
      const auto index = win::getSourceIndex(path, data.m_modes);
      return index && address(data.m_modes[*index]) == address(path.sourceInfo)
        ? win::getSourceMode(index, data.m_modes) : nullptr;
    }

    bool same_point(POINTL left, POINTL right) {
      return left.x == right.x && left.y == right.y;
    }

    bool same_rate(DISPLAYCONFIG_RATIONAL left, DISPLAYCONFIG_RATIONAL right) {
      if (!left.Denominator || !right.Denominator) {
        return left.Numerator == right.Numerator && left.Denominator == right.Denominator;
      }
      return std::uint64_t {left.Numerator} * right.Denominator ==
             std::uint64_t {right.Numerator} * left.Denominator;
    }

    double refresh_rate(const DISPLAYCONFIG_PATH_INFO &path) {
      const auto rate = path.targetInfo.refreshRate;
      return rate.Denominator ? double(rate.Numerator) / rate.Denominator : 0.0;
    }

    bool same_configuration(const PathAndModeData &expected, const PathAndModeData &current) {
      return expected.m_paths.size() == current.m_paths.size() &&
        std::ranges::all_of(expected.m_paths, [&](const auto &path) {
          const auto found = std::ranges::find_if(current.m_paths, [&](const auto &other) {
            return address(other.targetInfo) == address(path.targetInfo) && address(other.sourceInfo) == address(path.sourceInfo);
          });
          if (found == current.m_paths.end()) return false;
          const auto *left = source_mode(expected, path);
          const auto *right = source_mode(current, *found);
          return left && right && left->width == right->width && left->height == right->height &&
            left->pixelFormat == right->pixelFormat && same_point(left->position, right->position) &&
            path.targetInfo.rotation == found->targetInfo.rotation && path.targetInfo.scaling == found->targetInfo.scaling &&
            path.targetInfo.scanLineOrdering == found->targetInfo.scanLineOrdering &&
            same_rate(path.targetInfo.refreshRate, found->targetInfo.refreshRate);
        });
    }

    bool usable_desktop(const PathAndModeData &data) {
      bool primary = false;
      for (const auto &path : data.m_paths) {
        const auto *mode = source_mode(data, path);
        if (!win::isActive(path) || !mode || !mode->width || !mode->height) return false;
        primary |= win::isPrimary(*mode);
      }
      return primary;
    }

    const DISPLAYCONFIG_PATH_INFO *find_path(const PathAndModeData &data, endpoint target_path) {
      const auto path = std::ranges::find_if(data.m_paths, [target_path](const auto &entry) {
        return address(entry.targetInfo) == target_path;
      });
      return path == data.m_paths.end() ? nullptr : &*path;
    }

    bool independent_extension(const PathAndModeData &data, const DISPLAYCONFIG_PATH_INFO &path) {
      const auto *mode = source_mode(data, path);
      return mode && !win::isPrimary(*mode) && std::ranges::none_of(data.m_paths, [&](const auto &other) {
        if (&other == &path) return false;
        const auto *other_mode = source_mode(data, other);
        return !other_mode || address(other.sourceInfo) == address(path.sourceInfo) ||
          same_point(mode->position, other_mode->position);
      });
    }

    // Remove unused mode entries and fix up indexes in the retained paths.
    bool compact_modes(PathAndModeData &config) {
      auto old_modes = std::exchange(config.m_modes, {});
      std::map<UINT32, UINT32> indexes;
      const auto remap = [&](UINT32 old, UINT32 invalid, auto setter, DISPLAYCONFIG_PATH_INFO &path) {
        if (old == invalid) return true;
        if (old >= old_modes.size()) return false;
        const auto [entry, added] = indexes.try_emplace(old, static_cast<UINT32>(config.m_modes.size()));
        if (added) config.m_modes.push_back(old_modes[old]);
        setter(path, entry->second);
        return true;
      };
      for (auto &path : config.m_paths) {
        if (!remap(path.sourceInfo.sourceModeInfoIdx, DISPLAYCONFIG_PATH_SOURCE_MODE_IDX_INVALID, win::setSourceIndex, path) ||
            !remap(path.targetInfo.targetModeInfoIdx, DISPLAYCONFIG_PATH_TARGET_MODE_IDX_INVALID, win::setTargetIndex, path) ||
            !remap(path.targetInfo.desktopModeInfoIdx, DISPLAYCONFIG_PATH_DESKTOP_IMAGE_IDX_INVALID, win::setDesktopIndex, path)) {
          return false;
        }
      }
      return true;
    }

    bool mttvdd_target(const DISPLAYCONFIG_PATH_INFO &path) {
      DISPLAYCONFIG_ADAPTER_NAME adapter {};
      adapter.header = {DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME, sizeof(adapter), path.targetInfo.adapterId, 0};
      if (DisplayConfigGetDeviceInfo(&adapter.header) != ERROR_SUCCESS) return false;

      const auto list = SetupDiCreateDeviceInfoList(nullptr, nullptr);
      if (list == INVALID_HANDLE_VALUE) return false;
      const auto destroy = [](void *value) { SetupDiDestroyDeviceInfoList(value); };
      const std::unique_ptr<void, decltype(destroy)> devices {list, destroy};
      SP_DEVICE_INTERFACE_DATA interface_data {sizeof(SP_DEVICE_INTERFACE_DATA)};
      if (!SetupDiOpenDeviceInterfaceW(list, adapter.adapterDevicePath, 0, &interface_data)) return false;
      DWORD required = 0;
      SetupDiGetDeviceInterfaceDetailW(list, &interface_data, nullptr, 0, &required, nullptr);
      if (required < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) return false;
      auto storage = std::make_unique<std::byte[]>(required);
      auto *detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W *>(storage.get());
      detail->cbSize = sizeof(*detail);
      SP_DEVINFO_DATA device {sizeof(SP_DEVINFO_DATA)};
      if (!SetupDiGetDeviceInterfaceDetailW(list, &interface_data, detail, required, nullptr, &device)) return false;
      wchar_t ids[512] {};
      DWORD type = 0;
      if (!SetupDiGetDeviceRegistryPropertyW(list, &device, SPDRP_HARDWAREID, &type,
          reinterpret_cast<BYTE *>(ids), sizeof(ids) - sizeof(wchar_t), nullptr) || type != REG_MULTI_SZ) return false;
      for (const auto *id = ids; *id; id += std::wcslen(id) + 1) {
        if (_wcsicmp(id, L"Root\\MttVDD") == 0) return true;
      }
      return false;
    }
  }

  namespace windows_detail {
    struct display_state {
      struct capture_output {
        display entry;
        std::string capture_name;
        endpoint source;
      };

      std::shared_ptr<WinApiLayerInterface> api;
      windows_display_backend::driver_match is_mttvdd;
      std::mutex mutex;
      std::map<target, display_id> desktop_ids;
      std::map<display_id, target> leases;
      std::uint64_t next_id = 1;

      display_id allocate_id() {
        return next_id <= std::numeric_limits<display_id>::max() ? static_cast<display_id>(next_id++) : 0;
      }

      std::optional<target> identity(const DISPLAYCONFIG_PATH_INFO &path) const {
        auto id = api->getDeviceId(path);
        if (id.empty()) return {};
        return target {address(path.targetInfo), std::move(id)};
      }

      const DISPLAYCONFIG_PATH_INFO *standby(const PathAndModeData &active, const PathAndModeData &all) const {
        const auto candidate = std::ranges::find_if(all.m_paths, [&](const auto &path) {
          if (win::isActive(path) || !win::isAvailable(path) || find_path(active, address(path.targetInfo)) ||
              std::ranges::any_of(active.m_paths, [&](const auto &other) {
                return address(other.sourceInfo) == address(path.sourceInfo);
              }) || !is_mttvdd(path)) return false;
          const auto id = identity(path);
          return id && std::ranges::none_of(leases, [&](const auto &entry) {
            return entry.second.path == id->path || entry.second.device_id == id->device_id;
          }) && std::ranges::none_of(active.m_paths, [&](const auto &other) {
            return api->getDeviceId(other) == id->device_id;
          });
        });
        return candidate == all.m_paths.end() ? nullptr : &*candidate;
      }

      using hdr_states = std::map<std::string, display_device::HdrState>;

      /**
       * @brief Save HDR preferences for active displays outside the host's leases.
       * @param active Validated topology immediately before a mode change.
       * @return Supported displays keyed by their stable monitor identity.
       */
      hdr_states snapshot_hdr(const PathAndModeData &active) const {
        hdr_states saved;
        for (const auto &path : active.m_paths) {
          const auto id = api->getDeviceId(path);
          if (id.empty() || std::ranges::any_of(leases, [&](const auto &lease) {
                return lease.second.device_id == id;
              })) continue;
          if (const auto hdr = api->getHdrState(path)) saved.emplace(id, *hdr);
        }
        return saved;
      }

      /**
       * @brief Restore changed HDR preferences on monitors still present after a mode change.
       * @param saved Preferences from immediately before the mutation.
       * @param active Newly queried active paths, including their current target addresses.
       */
      void restore_hdr(const hdr_states &saved, const PathAndModeData &active) const {
        for (const auto &path : active.m_paths) {
          const auto it = saved.find(api->getDeviceId(path));
          if (it == saved.end()) continue;
          const auto current = api->getHdrState(path);
          if (current && *current != it->second) api->setHdrState(path, it->second);
        }
      }

      // The host lock serializes leases. Rechecking also catches changes made
      // by Windows or another app while validation was in progress.
      std::optional<bool> apply(const PathAndModeData &before, const PathAndModeData &after,
          const DISPLAYCONFIG_PATH_INFO &affected, const target &expected, hdr_states &saved) {
        if (api->setDisplayConfig(after.m_paths, after.m_modes, topology_flags | SDC_VALIDATE) != ERROR_SUCCESS) return {};
        const auto current = api->queryDisplayConfig(QueryType::Active);
        if (!current || !same_configuration(before, *current) || identity(affected) != expected) return {};
        saved = snapshot_hdr(*current);
        return api->setDisplayConfig(after.m_paths, after.m_modes, topology_flags | SDC_APPLY) == ERROR_SUCCESS;
      }

      bool close_locked(display_id id) {
        const auto owner = leases.find(id);
        if (owner == leases.end()) return true;
        const auto before = api->queryDisplayConfig(QueryType::Active);
        if (!before || !usable_desktop(*before)) return false;
        const auto *path = find_path(*before, owner->second.path);
        if (path) {
          if (identity(*path) != owner->second || !independent_extension(*before, *path)) return false;
          auto after = *before;
          after.m_paths.erase(after.m_paths.begin() + (path - before->m_paths.data()));
          if (!compact_modes(after)) return false;
          hdr_states saved;
          const auto applied = apply(*before, after, *path, owner->second, saved);
          const auto verified = api->queryDisplayConfig(QueryType::Active);
          if (applied && verified) restore_hdr(saved, *verified);
          if (!verified || !same_configuration(after, *verified)) return false;
        }
        leases.erase(owner);
        return true;
      }

      std::optional<std::vector<capture_output>> inventory() {
        const auto active = api->queryDisplayConfig(QueryType::Active);
        if (!active || !usable_desktop(*active)) return {};
        std::vector<capture_output> outputs;
        for (const auto &path : active->m_paths) {
          const auto key = identity(path);
          auto name = api->getDisplayName(path);
          if (!key || name.empty()) continue;
          std::ranges::transform(name, name.begin(), [](char ch) {
            return ch >= 'a' && ch <= 'z' ? char(ch - 'a' + 'A') : ch;
          });
          const auto source = address(path.sourceInfo);
          const auto duplicate = std::ranges::find(outputs, name, &capture_output::capture_name);
          if (duplicate != outputs.end()) {
            if (duplicate->source != source) return {};
            continue;
          }
          const auto owner = std::ranges::find_if(leases, [&](const auto &entry) { return entry.second == *key; });
          const bool owned = owner != leases.end();
          display_id id = 0;
          if (owned) {
            id = owner->first;
          } else {
            auto &known = desktop_ids[*key];
            if (!known) known = allocate_id();
            id = known;
          }
          if (!id) return {};
          // A cloned source has no exact capture target. Count all paths, including
          // ones whose monitor identity or name could not be read.
          const bool shared_source = std::ranges::count(active->m_paths, source, [](const auto &row) {
            return address(row.sourceInfo);
          }) > 1;
          const bool ready = !shared_source && (!owned || independent_extension(*active, path));
          const auto *mode = source_mode(*active, path);
          auto title = owned ? std::string {"Aurora Virtual Display"} : api->getFriendlyName(path);
          if (title.empty()) title = name;
          outputs.push_back({{id, std::move(title), owned, ready, false,
            mode->width, mode->height, refresh_rate(path)},
            std::move(name), source});
        }
        return outputs;
      }
    };

    namespace {
      class windows_lease final: public lease {
      public:
        windows_lease(std::shared_ptr<display_state> state, display_id id, display_mode mode):
            state {std::move(state)}, id_ {id}, mode {mode} {}

        ~windows_lease() override {
          std::ignore = close();
        }

        display_id id() const override {
          return id_;
        }

        bool ready() const override {
          std::lock_guard lock {state->mutex};
          const auto outputs = state->inventory();
          if (!outputs) return false;
          return std::ranges::any_of(*outputs, [&](const auto &output) {
            return output.entry.id == id_ && output.entry.ready &&
              output.entry.width == mode.width && output.entry.height == mode.height;
          });
        }

        bool close() override {
          std::lock_guard lock {state->mutex};
          return state->close_locked(id_);
        }

      private:
        std::shared_ptr<display_state> state;
        display_id id_;
        display_mode mode;
      };

      std::optional<PathAndModeData> extend(const PathAndModeData &active, DISPLAYCONFIG_PATH_INFO path, display_mode mode) {
        auto right = std::numeric_limits<std::int64_t>::min();
        LONG y = 0;
        for (const auto &existing : active.m_paths) {
          const auto *source = source_mode(active, existing);
          const auto edge = std::int64_t {source->position.x} + source->width;
          if (edge > right) {
            right = edge;
            y = source->position.y;
          }
        }
        if (right + mode.width > std::numeric_limits<LONG>::max() ||
            std::int64_t {y} + mode.height > std::numeric_limits<LONG>::max() ||
            active.m_modes.size() >= DISPLAYCONFIG_PATH_SOURCE_MODE_IDX_INVALID) return {};
        auto config = active;
        auto source_index = static_cast<UINT32>(config.m_modes.size());
        DISPLAYCONFIG_MODE_INFO source {};
        source.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
        source.id = path.sourceInfo.id;
        source.adapterId = path.sourceInfo.adapterId;
        source.sourceMode = {mode.width, mode.height, DISPLAYCONFIG_PIXELFORMAT_32BPP, {static_cast<LONG>(right), y}};
        config.m_modes.push_back(source);
        win::setCloneGroupId(path, std::nullopt);
        win::setSourceIndex(path, source_index);
        win::setTargetIndex(path, std::nullopt);
        win::setDesktopIndex(path, std::nullopt);
        path.targetInfo.rotation = DISPLAYCONFIG_ROTATION_IDENTITY;
        path.targetInfo.scaling = DISPLAYCONFIG_SCALING_IDENTITY;
        path.targetInfo.refreshRate = {mode.fps, mode.fps ? 1u : 0u};
        path.targetInfo.scanLineOrdering = mode.fps ? DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE :
          DISPLAYCONFIG_SCANLINE_ORDERING_UNSPECIFIED;
        win::setActive(path);
        config.m_paths.push_back(path);
        return config;
      }
    }

    windows_display_backend::windows_display_backend(std::shared_ptr<WinApiLayerInterface> api, driver_match is_mttvdd):
        state {std::make_shared<display_state>()} {
      state->api = std::move(api);
      state->is_mttvdd = std::move(is_mttvdd);
    }

    bool windows_display_backend::available() const {
      std::lock_guard lock {state->mutex};
      const auto active = state->api->queryDisplayConfig(QueryType::Active);
      const auto all = state->api->queryDisplayConfig(QueryType::All);
      return active && all && usable_desktop(*active) && state->standby(*active, *all);
    }

    std::optional<std::vector<display>> windows_display_backend::topology() const {
      std::lock_guard lock {state->mutex};
      auto outputs = state->inventory();
      if (!outputs) return {};
      std::vector<display> result;
      for (auto &output : *outputs) result.push_back(std::move(output.entry));
      return result;
    }

    display_id windows_display_backend::capture_id(std::string_view name) const {
      if (name.empty()) return 0;
      std::lock_guard lock {state->mutex};
      const auto outputs = state->inventory();
      if (!outputs) return 0;
      const auto found = std::ranges::find_if(*outputs, [&](const auto &output) {
        return output.entry.ready && output.capture_name.size() == name.size() &&
          _strnicmp(output.capture_name.c_str(), name.data(), name.size()) == 0;
      });
      return found == outputs->end() ? 0 : found->entry.id;
    }

    std::optional<std::string> windows_display_backend::capture_name(display_id id) const {
      if (!id) return {};
      std::lock_guard lock {state->mutex};
      const auto outputs = state->inventory();
      if (!outputs) return {};
      const auto found = std::ranges::find_if(*outputs, [id](const auto &output) {
        return output.entry.ready && output.entry.id == id;
      });
      if (found == outputs->end()) return {};
      return found->capture_name;
    }

    std::unique_ptr<lease> windows_display_backend::create(display_mode mode, status &failure) const {
      failure = status::unavailable;
      if (!mode.width || !mode.height || mode.width > 7680 || mode.height > 4320 || mode.fps > 240) {
        failure = status::invalid_request;
        return {};
      }
      std::lock_guard lock {state->mutex};
      const auto active = state->api->queryDisplayConfig(QueryType::Active);
      const auto all = state->api->queryDisplayConfig(QueryType::All);
      if (!active || !all || !usable_desktop(*active)) return {};
      const auto *path = state->standby(*active, *all);
      if (!path) return {};
      const auto key = state->identity(*path);
      const auto config = extend(*active, *path, mode);
      if (!key || !config) return {};
      const auto id = state->allocate_id();
      if (!id) return {};
      state->leases.emplace(id, *key);

      display_state::hdr_states saved;
      const auto applied = state->apply(*active, *config, *path, *key, saved);
      if (!applied.value_or(false)) {
        // Until Windows accepts the change, an output that appears could be
        // someone else's. Never disable it as part of a failed request.
        state->leases.erase(id);
        failure = status::mode_unavailable;
        if (applied) {
          const auto current = state->api->queryDisplayConfig(QueryType::Active);
          if (current) state->restore_hdr(saved, *current);
          if (!current || !same_configuration(*active, *current)) failure = status::cleanup_unconfirmed;
        }
        return {};
      }

      auto verified = state->api->queryDisplayConfig(QueryType::Active);
      const auto *live = verified ? find_path(*verified, key->path) : nullptr;
      if (live && state->identity(*live) == key && independent_extension(*verified, *live) &&
          !state->api->getDisplayName(*live).empty()) {
        const auto &submitted = config->m_paths.back();
        if (address(live->sourceInfo) == address(submitted.sourceInfo)) {
          const auto *source = source_mode(*verified, *live);
          const auto *requested = source_mode(*config, submitted);
          const bool exact_size = source->width == mode.width && source->height == mode.height &&
            same_point(source->position, requested->position);
          // The protocol specifies whole Hz. Keep fractional Windows rates that round to it.
          const bool matching_refresh = !mode.fps || std::abs(refresh_rate(*live) - mode.fps) < 0.5;
          std::erase_if(verified->m_paths, [&](const auto &entry) { return address(entry.targetInfo) == key->path; });
          if (exact_size && matching_refresh && same_configuration(*active, *verified)) {
            state->restore_hdr(saved, *verified);
            failure = status::ok;
            return std::make_unique<windows_lease>(state, id, mode);
          }
        }
      }
      failure = state->close_locked(id) ? status::mode_unavailable : status::cleanup_unconfirmed;
      // Rollback may have observed HDR already reset by the original apply.
      if (const auto current = state->api->queryDisplayConfig(QueryType::Active)) state->restore_hdr(saved, *current);
      return {};
    }
  }

  namespace {
    std::atomic<display_id> exact_windows_target {0};

    const windows_detail::windows_display_backend &native_backend() {
      static const windows_detail::windows_display_backend backend {std::make_shared<display_device::WinApiLayer>(), mttvdd_target};
      return backend;
    }
  }

  const backend &windows_backend() {
    return native_backend();
  }

  display_id windows_capture_id(std::string_view output_name) {
    return native_backend().capture_id(output_name);
  }

  std::optional<std::string> windows_capture_name(display_id id) {
    return native_backend().capture_name(id);
  }

  void set_windows_capture_target(display_id id) {
    exact_windows_target.store(id, std::memory_order_release);
  }

  display_id windows_capture_target() {
    return exact_windows_target.load(std::memory_order_acquire);
  }
}
