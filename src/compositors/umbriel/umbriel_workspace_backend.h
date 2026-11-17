#pragma once

#include "compositors/umbriel/umbriel_event_handler.h"
#include "compositors/workspace_backend.h"

#include <cstdint>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace compositors::umbriel {
  class UmbrielRuntime;
} // namespace compositors::umbriel

// Joins Umbriel IPC occupancy and window snapshots to ext-workspace identities.
// Workspace order and names come from the protocol list; apply refreshes the
// per-output cache. Both surfaces use stable workspace IDs independent of output.
class UmbrielWorkspaceBackend final : public compositors::WorkspaceMetadataBackend,
                                      public compositors::umbriel::UmbrielEventHandler {
public:
  explicit UmbrielWorkspaceBackend(compositors::umbriel::UmbrielRuntime& runtime);
  ~UmbrielWorkspaceBackend() override;

  UmbrielWorkspaceBackend(const UmbrielWorkspaceBackend&) = delete;
  UmbrielWorkspaceBackend& operator=(const UmbrielWorkspaceBackend&) = delete;

  void setChangeCallback(ChangeCallback callback) override;
  void setWindowChangeCallback(ChangeCallback callback) override;
  void setWindowGeometryChangeCallback(ChangeCallback callback) override;
  void setOverviewChangeCallback(ChangeCallback callback) override;
  bool canTrackOverviewState() const noexcept override;
  bool hasOverviewState() const noexcept override { return m_overviewKnown; }
  bool isOverviewOpen() const noexcept override { return m_overviewOpen; }
  int pollFd() const noexcept override;
  short pollEvents() const noexcept override;
  int pollTimeoutMs() const noexcept override;
  void dispatchPoll(short revents) override;
  void handleEvent(std::string_view event, const nlohmann::json& data) override;
  void handleStreamReset() override;
  void apply(std::vector<Workspace>& workspaces, const std::string& outputName = {}) const override;
  std::vector<std::string> workspaceKeys(const std::string& outputName = {}) const override;
  bool hasOnScreenOverlay(const std::string& outputName = {}) const override;
  std::unordered_map<std::string, std::vector<std::string>>
  appIdsByWorkspace(const std::string& outputName = {}) const override;
  std::vector<WorkspaceWindow> workspaceWindows(const std::string& outputName = {}) const override;
  std::vector<WorkspaceWindow> collisionWindows(const std::string& outputName = {}) const override;
  bool hasExactWindowIdentity() const noexcept override { return true; }
  std::optional<std::string> focusedWindowId() const override;
  bool focusWindowById(const std::string& windowId, bool warpPointer = false) override;
  bool closeWindowById(const std::string& windowId) override;
  std::optional<WindowMinimizeState> windowMinimizeState(std::string_view windowId) const override;
  bool minimizeWindowById(const std::string& windowId) override;
  void cleanup() override;

private:
  struct Window {
    std::string workspaceId;
    std::string appId;
    std::string title;
    // Empty unless the window belongs to a scratchpad; members carry no workspace id.
    std::string scratchpad;
    std::string output;
    bool active = false;
    bool pinned = false;
    // On screen: pinned, on the active workspace, or presented by a visible scratchpad.
    std::optional<bool> visible;
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::int32_t tabIndex = 0;
    // Missing only when the compositor draws a title bar without publishing its height.
    std::optional<std::int32_t> titleBarHeight = 0;
    std::optional<WindowMinimizeState> minimizeState;

    bool operator==(const Window&) const = default;
  };

  // Workspaces as observed through the ext-workspace list, cached per output in
  // list order as (id, name). The ""-key entry holds the unqualified list from
  // the all-outputs apply path. Mutable: apply() is const on the interface but
  // refreshes this cache.
  using WorkspaceList = std::vector<std::pair<std::string, std::string>>;
  mutable std::vector<std::pair<std::string, WorkspaceList>> m_workspacesByOutput;
  std::unordered_set<std::string> m_occupiedWorkspaceIds;
  // IPC window snapshot in wire order: (window id, window).
  std::vector<std::pair<std::string, Window>> m_windows;
  static constexpr std::int32_t kDefaultTitleBarHeight = 28;
  mutable std::int32_t m_titleBarHeight = kDefaultTitleBarHeight;
  mutable bool m_titleBarHeightResolved = false;
  mutable std::jthread m_titleBarWorker;
  std::shared_ptr<unsigned> m_themeRevision = std::make_shared<unsigned>(0);
  std::optional<std::string> m_focusedWindowId;
  bool m_overviewKnown = false;
  bool m_overviewOpen = false;
  ChangeCallback m_changeCallback;
  ChangeCallback m_windowChangeCallback;
  ChangeCallback m_windowGeometryChangeCallback;
  ChangeCallback m_overviewChangeCallback;

  const WorkspaceList* cachedWorkspaces(const std::string& outputName) const;
  std::string workspaceKeyForId(const std::string& workspaceId) const;
  static std::string workspaceKey(const std::string& id, const std::string& name);
  std::int32_t titleBarHeight() const;
  void notifyChanged() const;
  void notifyWindowsChanged() const;
  void notifyWindowGeometryChanged() const;
  void notifyOverviewChanged() const;
};
