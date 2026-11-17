#include "compositors/umbriel/umbriel_workspace_backend.h"

#include "compositors/umbriel/umbriel_runtime.h"
#include "compositors/unix_socket.h"
#include "config/toml.h"
#include "core/deferred_call.h"
#include "core/log.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <glib.h>
#include <limits>
#include <system_error>
#include <unordered_set>
#include <utility>

namespace {

  constexpr Logger kLog("umbriel_workspace_backend");

  std::string jsonString(const nlohmann::json& json, std::string_view key) {
    const auto it = json.find(key);
    if (it == json.end() || !it->is_string()) {
      return {};
    }
    return it->get<std::string>();
  }

  std::int32_t jsonInt32(const nlohmann::json& json, std::string_view key) {
    const auto it = json.find(key);
    if (it == json.end() || !it->is_number()) {
      return 0;
    }
    const auto value = std::round(it->get<double>());
    return value >= std::numeric_limits<std::int32_t>::min() && value <= std::numeric_limits<std::int32_t>::max()
        ? static_cast<std::int32_t>(value)
        : 0;
  }

  bool jsonBool(const nlohmann::json& json, std::string_view key) {
    const auto it = json.find(key);
    return it != json.end() && it->is_boolean() && it->get<bool>();
  }

  std::optional<WindowMinimizeState> parseMinimizeState(const nlohmann::json& entry) {
    const auto minimized = entry.find("minimized");
    const auto minimizable = entry.find("minimizable");
    if (minimized == entry.end()
        || !minimized->is_boolean()
        || minimizable == entry.end()
        || !minimizable->is_boolean()) {
      kLog.warn("windows snapshot requires boolean minimized and minimizable fields");
      return std::nullopt;
    }
    return WindowMinimizeState{
        .minimized = minimized->get<bool>(),
        .minimizable = minimizable->get<bool>(),
    };
  }

  std::optional<std::int32_t> parseHeight(const nlohmann::json& value) {
    if (value.is_number() && value.get<double>() >= 0) {
      return static_cast<std::int32_t>(std::lround(std::min(value.get<double>(), 400.0)));
    }
    return std::nullopt;
  }

  std::optional<std::int32_t> configuredTitleBarHeight(const std::string& socket) {
    constexpr auto request = R"({"cmd":"config-get","args":["appearance.title_bar.height"]})"
                             "\n";
    const auto reply = compositors::umbriel::exchange(socket, request, compositors::kIpcRequestTimeout);
    if (reply.json && !reply.json->contains("err") && reply.json->contains("ok")) {
      const auto& ok = reply.json->at("ok");
      if (ok.contains("value")) {
        if (auto height = parseHeight(ok.at("value"))) {
          return height;
        }
      }
    }
    // Older compositors may only expose the value in their configuration.
    auto path = std::filesystem::path(g_get_user_config_dir()) / "umbriel/config.toml";
    std::error_code ec;
    for (const auto* dirs = g_get_system_config_dirs(); !std::filesystem::is_regular_file(path, ec); ++dirs) {
      if (*dirs == nullptr) {
        return std::nullopt;
      }
      path = std::filesystem::path(*dirs) / "umbriel/config.toml";
    }
    try {
      const auto config = toml::parse_file(path.string());
      const auto height = config["appearance"]["title_bar"]["height"].value<std::int64_t>();
      if (height && *height >= 0) {
        return static_cast<std::int32_t>(std::min<std::int64_t>(*height, 400));
      }
    } catch (const toml::parse_error&) {
      return std::nullopt;
    }
    return std::nullopt;
  }

} // namespace

UmbrielWorkspaceBackend::UmbrielWorkspaceBackend(compositors::umbriel::UmbrielRuntime& runtime)
    : compositors::umbriel::UmbrielEventHandler(runtime) {}

UmbrielWorkspaceBackend::~UmbrielWorkspaceBackend() { cleanup(); }

void UmbrielWorkspaceBackend::setChangeCallback(ChangeCallback callback) { m_changeCallback = std::move(callback); }

void UmbrielWorkspaceBackend::setWindowChangeCallback(ChangeCallback callback) {
  m_windowChangeCallback = std::move(callback);
}

void UmbrielWorkspaceBackend::setWindowGeometryChangeCallback(ChangeCallback callback) {
  m_windowGeometryChangeCallback = std::move(callback);
}

void UmbrielWorkspaceBackend::setOverviewChangeCallback(ChangeCallback callback) {
  m_overviewChangeCallback = std::move(callback);
}

bool UmbrielWorkspaceBackend::canTrackOverviewState() const noexcept { return m_runtime.available(); }

int UmbrielWorkspaceBackend::pollFd() const noexcept { return m_runtime.pollFd(); }

short UmbrielWorkspaceBackend::pollEvents() const noexcept { return m_runtime.pollEvents(); }

int UmbrielWorkspaceBackend::pollTimeoutMs() const noexcept { return m_runtime.pollTimeoutMs(); }

void UmbrielWorkspaceBackend::dispatchPoll(short revents) { m_runtime.dispatchPoll(revents); }

std::string UmbrielWorkspaceBackend::workspaceKey(const std::string& id, const std::string& name) {
  return name.empty() ? id : name;
}

const UmbrielWorkspaceBackend::WorkspaceList*
UmbrielWorkspaceBackend::cachedWorkspaces(const std::string& outputName) const {
  for (const auto& [cachedOutput, workspaces] : m_workspacesByOutput) {
    if (cachedOutput == outputName) {
      return &workspaces;
    }
  }
  return nullptr;
}

std::string UmbrielWorkspaceBackend::workspaceKeyForId(const std::string& workspaceId) const {
  for (const auto& [cachedOutput, workspaces] : m_workspacesByOutput) {
    (void)cachedOutput;
    for (const auto& [id, name] : workspaces) {
      if (id == workspaceId) {
        return workspaceKey(id, name);
      }
    }
  }
  return workspaceId;
}

void UmbrielWorkspaceBackend::apply(std::vector<Workspace>& workspaces, const std::string& outputName) const {
  for (auto& workspace : workspaces) {
    workspace.occupied = m_occupiedWorkspaceIds.contains(workspace.id);
  }

  WorkspaceList refreshed;
  refreshed.reserve(workspaces.size());
  for (const auto& workspace : workspaces) {
    refreshed.emplace_back(workspace.id, workspace.name);
  }

  for (auto& [cachedOutput, cached] : m_workspacesByOutput) {
    if (cachedOutput != outputName) {
      continue;
    }
    cached = std::move(refreshed);
    return;
  }
  m_workspacesByOutput.emplace_back(outputName, std::move(refreshed));
}

bool UmbrielWorkspaceBackend::hasOnScreenOverlay(const std::string& outputName) const {
  return std::ranges::any_of(m_windows, [&outputName](const auto& entry) {
    const Window& window = entry.second;
    // `visible` is Umbriel's own answer for "the user can see this", which excludes hidden tabs,
    // minimised windows and members of a hidden pad.
    return !window.scratchpad.empty()
        && window.visible.value_or(false)
        && (outputName.empty() || window.output == outputName);
  });
}

std::vector<std::string> UmbrielWorkspaceBackend::workspaceKeys(const std::string& outputName) const {
  std::vector<std::string> result;
  if (!outputName.empty()) {
    if (const auto* workspaces = cachedWorkspaces(outputName)) {
      result.reserve(workspaces->size());
      for (const auto& [id, name] : *workspaces) {
        result.push_back(workspaceKey(id, name));
      }
    }
    return result;
  }

  // Concatenation over all cached outputs in insertion order. Both this and
  // workspaces(output) derive from the same ext list, so the per-output keys
  // stay positionally aligned with the workspaces the taskbar renders.
  for (const auto& [cachedOutput, workspaces] : m_workspacesByOutput) {
    (void)cachedOutput;
    for (const auto& [id, name] : workspaces) {
      result.push_back(workspaceKey(id, name));
    }
  }
  return result;
}

std::unordered_map<std::string, std::vector<std::string>>
UmbrielWorkspaceBackend::appIdsByWorkspace(const std::string& outputName) const {
  std::unordered_map<std::string, std::vector<std::string>> result;
  std::unordered_map<std::string, std::unordered_set<std::string>> seen;
  for (const auto& window : workspaceWindows(outputName)) {
    if (window.appId.empty()) {
      continue;
    }
    auto& workspaceSeen = seen[window.workspaceKey];
    if (workspaceSeen.insert(window.appId).second) {
      result[window.workspaceKey].push_back(window.appId);
    }
  }
  return result;
}

std::int32_t UmbrielWorkspaceBackend::titleBarHeight() const {
  if (m_titleBarHeightResolved || m_titleBarWorker.joinable() || !m_runtime.available()) {
    return m_titleBarHeight;
  }
  // Keep IPC and file I/O off the event loop. Use the last known height until the reply arrives.
  const auto alive = std::weak_ptr(m_themeRevision);
  m_titleBarWorker = std::jthread([this, alive, revision = *m_themeRevision, socket = m_runtime.socketPath()] {
    const auto height = configuredTitleBarHeight(socket).value_or(kDefaultTitleBarHeight);
    DeferredCall::callLater([this, alive, revision, height] {
      const auto current = alive.lock();
      if (!current) {
        return;
      }
      m_titleBarWorker.join();
      if (*current == revision) {
        m_titleBarHeightResolved = true;
        if (std::exchange(m_titleBarHeight, height) == height) {
          return;
        }
      }
      notifyWindowGeometryChanged();
    });
  });
  return m_titleBarHeight;
}

std::vector<WorkspaceWindow> UmbrielWorkspaceBackend::workspaceWindows(const std::string& outputName) const {
  std::vector<WorkspaceWindow> result;
  result.reserve(m_windows.size());
  for (const auto& [windowId, window] : m_windows) {
    if (window.workspaceId.empty()) {
      // Scratchpad windows carry no workspace and are intentionally hidden in
      // Umbriel's UX.
      continue;
    }
    if (!outputName.empty() && window.output != outputName) {
      continue;
    }
    // Tabs share a box. Break ties only in the taskbar's sort coordinate.
    const auto y =
        window.y <= std::numeric_limits<std::int32_t>::max() - window.tabIndex ? window.y + window.tabIndex : window.y;
    result.push_back(
        WorkspaceWindow{
            .windowId = windowId,
            .workspaceKey = workspaceKeyForId(window.workspaceId),
            .appId = window.appId,
            .title = window.title,
            .x = window.x,
            .y = y,
            .outputName = window.output,
            .minimizeState = window.minimizeState,
        }
    );
  }
  return result;
}

std::vector<WorkspaceWindow> UmbrielWorkspaceBackend::collisionWindows(const std::string& outputName) const {
  std::vector<WorkspaceWindow> result;
  result.reserve(m_windows.size());
  for (const auto& [id, window] : m_windows) {
    if ((!outputName.empty() && window.output != outputName)
        || (window.workspaceId.empty() && window.visible != true && !window.pinned)) {
      continue;
    }
    auto& row = result.emplace_back();
    row.windowId = id;
    row.x = window.x;
    row.y = window.y;
    row.visibleOnScreen = window.visible;
    row.pinned = window.pinned;
    row.minimizeState = window.minimizeState;
    if (!window.visible.has_value() && !window.pinned) {
      row.workspaceKey = workspaceKeyForId(window.workspaceId);
    }
    if (window.width > 0
        && window.height > 0
        && window.visible != false
        && !(window.minimizeState && window.minimizeState->minimized)) {
      const auto bar = window.titleBarHeight ? *window.titleBarHeight : titleBarHeight();
      if (window.y >= std::numeric_limits<std::int32_t>::min() + bar
          && window.height <= std::numeric_limits<std::int32_t>::max() - bar) {
        row.geometry = WindowGeometry{window.x, window.y - bar, window.width, window.height + bar};
      }
    }
  }
  return result;
}

bool UmbrielWorkspaceBackend::focusWindowById(const std::string& windowId, bool warpPointer) {
  return m_runtime.requestAction(warpPointer ? "window-focus-warp" : "window-focus", {{"window", windowId}});
}

std::optional<std::string> UmbrielWorkspaceBackend::focusedWindowId() const { return m_focusedWindowId; }

bool UmbrielWorkspaceBackend::closeWindowById(const std::string& windowId) {
  return m_runtime.requestAction("window-close", {{"window", windowId}});
}

std::optional<WindowMinimizeState> UmbrielWorkspaceBackend::windowMinimizeState(std::string_view windowId) const {
  if (!m_runtime.available()) {
    return std::nullopt;
  }
  const auto it = std::ranges::find_if(m_windows, [&](const auto& window) { return window.first == windowId; });
  return it != m_windows.end() ? it->second.minimizeState : std::nullopt;
}

bool UmbrielWorkspaceBackend::minimizeWindowById(const std::string& windowId) {
  const auto state = windowMinimizeState(windowId);
  if (!state.has_value() || !state->minimizable || state->minimized) {
    return false;
  }
  return m_runtime.requestAction("window-minimize", {{"window", windowId}});
}

void UmbrielWorkspaceBackend::cleanup() { m_runtime.cleanup(); }

void UmbrielWorkspaceBackend::handleStreamReset() {
  const bool overviewWasOpen = m_overviewKnown && m_overviewOpen;
  m_windows.clear();
  m_workspacesByOutput.clear();
  m_occupiedWorkspaceIds.clear();
  ++*m_themeRevision;
  m_titleBarHeight = kDefaultTitleBarHeight;
  m_titleBarHeightResolved = false;
  m_focusedWindowId.reset();
  m_overviewKnown = false;
  m_overviewOpen = false;
  notifyChanged();
  notifyWindowsChanged();
  if (overviewWasOpen) {
    notifyOverviewChanged();
  }
}

void UmbrielWorkspaceBackend::handleEvent(std::string_view event, const nlohmann::json& data) {
  if (event == "theme") {
    ++*m_themeRevision;
    if (std::exchange(m_titleBarHeightResolved, false)) {
      notifyWindowGeometryChanged();
    }
    return;
  }

  if (event == "workspaces") {
    if (!data.is_array()) {
      kLog.warn("workspaces snapshot must be an array");
      return;
    }
    std::unordered_set<std::string> occupied;
    for (const auto& entry : data) {
      const std::string id = jsonString(entry, "id");
      const auto occupiedIt = entry.find("occupied");
      if (id.empty() || occupiedIt == entry.end() || !occupiedIt->is_boolean()) {
        kLog.warn("workspaces snapshot requires an ID and boolean occupied field");
        return;
      }
      if (occupiedIt->get<bool>()) {
        occupied.insert(id);
      }
    }
    if (occupied != m_occupiedWorkspaceIds) {
      m_occupiedWorkspaceIds = std::move(occupied);
      notifyChanged();
    }
    return;
  }

  if (event == "windows") {
    if (!data.is_array()) {
      kLog.warn("windows snapshot must be an array");
      bool changed = false;
      for (auto& [windowId, window] : m_windows) {
        (void)windowId;
        changed |= window.minimizeState.has_value();
        window.minimizeState.reset();
      }
      if (changed) {
        notifyWindowsChanged();
      }
      return;
    }

    std::vector<std::pair<std::string, Window>> next;
    next.reserve(data.size());
    std::optional<std::string> focused;
    for (const auto& entry : data) {
      if (!entry.is_object()) {
        continue;
      }
      const std::string id = jsonString(entry, "id");
      if (id.empty()) {
        continue;
      }
      Window window;
      window.workspaceId = jsonString(entry, "workspace");
      window.appId = jsonString(entry, "app_id");
      window.title = jsonString(entry, "title");
      window.scratchpad = jsonString(entry, "scratchpad");
      window.output = jsonString(entry, "output");
      window.active = jsonBool(entry, "active");
      window.pinned = jsonBool(entry, "pinned");
      if (const auto visIt = entry.find("visible"); visIt != entry.end() && visIt->is_boolean()) {
        window.visible = visIt->get<bool>();
      }
      window.x = jsonInt32(entry, "x");
      window.y = jsonInt32(entry, "y");
      window.width = jsonInt32(entry, "w");
      window.height = jsonInt32(entry, "h");
      window.tabIndex = std::max(jsonInt32(entry, "tab_index"), 0);
      if (!jsonBool(entry, "fullscreen")) {
        const auto height = entry.find("title_bar_height");
        const auto explicitHeight = height == entry.end() ? std::nullopt : parseHeight(*height);
        if (explicitHeight || jsonBool(entry, "title_bar")) {
          window.titleBarHeight = explicitHeight;
        }
      }
      window.minimizeState = parseMinimizeState(entry);
      if (window.active && !focused.has_value()) {
        focused = id;
      }
      next.emplace_back(id, std::move(window));
    }

    if (next == m_windows) {
      return;
    }
    bool stateChanged = false;
    const bool workspaceChanged =
        focused != m_focusedWindowId || !std::ranges::equal(next, m_windows, [&](const auto& a, const auto& b) {
          stateChanged |= a.second.active != b.second.active
              || a.second.tabIndex != b.second.tabIndex
              || a.second.minimizeState != b.second.minimizeState;
          return a.first == b.first
              && a.second.workspaceId == b.second.workspaceId
              && a.second.output == b.second.output
              && a.second.appId == b.second.appId
              && a.second.title == b.second.title;
        });
    m_focusedWindowId = std::move(focused);
    m_windows = std::move(next);
    if (workspaceChanged) {
      notifyChanged();
    }
    if (!workspaceChanged && !stateChanged && m_windowGeometryChangeCallback) {
      notifyWindowGeometryChanged();
    } else {
      notifyWindowsChanged();
    }
    return;
  }

  if (event == "overview") {
    const bool open = data.value("open", false);
    const bool changed = !m_overviewKnown || m_overviewOpen != open;
    m_overviewKnown = true;
    m_overviewOpen = open;
    if (changed) {
      notifyOverviewChanged();
    }
    return;
  }

  // "keyboard_layout" belongs to the keyboard backend.
}

void UmbrielWorkspaceBackend::notifyChanged() const {
  if (m_changeCallback) {
    m_changeCallback();
  }
}

void UmbrielWorkspaceBackend::notifyWindowsChanged() const {
  if (m_windowChangeCallback) {
    m_windowChangeCallback();
  }
}

void UmbrielWorkspaceBackend::notifyWindowGeometryChanged() const {
  if (m_windowGeometryChangeCallback) {
    m_windowGeometryChangeCallback();
  }
}

void UmbrielWorkspaceBackend::notifyOverviewChanged() const {
  if (m_overviewChangeCallback) {
    m_overviewChangeCallback();
  }
}
