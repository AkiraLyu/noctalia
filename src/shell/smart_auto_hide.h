#pragma once

#include "compositors/workspace_backend.h"
#include "wayland/surface.h"

#include <algorithm>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

class CompositorPlatform;
class LayerSurface;

namespace shell::smart_auto_hide {

  // The panel's fully revealed body, excluding shadows and the sliding translation.
  InputRect
  panelRect(const LayerSurface& surface, int outputWidth, int outputHeight, float x, float y, float w, float h);

  struct OutputContent {
    std::vector<Workspace> workspaces;
    std::vector<WorkspaceWindowAssignment> assignments;
    bool overlayPresented = false;
    std::vector<std::string> overlayKeys;
    int originX = 0;
    int originY = 0;
    std::optional<bool> unminimized;
  };

  bool overlaps(const OutputContent& content, const Workspace* active, const InputRect& panel);

  template <typename AnyUnminimizedToplevel>
  bool outputHasContent(
      const OutputContent& content, AnyUnminimizedToplevel&& anyUnminimizedToplevel, const InputRect& panel = {}
  ) {
    const auto active = std::ranges::find(content.workspaces, true, &Workspace::active);
    const bool hasActive = active != content.workspaces.end();
    if (!content.assignments.empty()) {
      return overlaps(content, hasActive ? &*active : nullptr, panel);
    }
    // Only walk applications when the compositor has no window list and occupancy is ambiguous.
    return hasActive && (content.overlayPresented || (active->occupied && anyUnminimizedToplevel() != false));
  }

  template <typename AnyUnminimizedToplevel>
  bool wantsPinnedVisible(
      const OutputContent& content, bool overviewOpen, AnyUnminimizedToplevel&& anyUnminimizedToplevel,
      const InputRect& panel = {}
  ) {
    return overviewOpen || !outputHasContent(content, anyUnminimizedToplevel, panel);
  }

  // Share a snapshot between surfaces on the same output for one evaluation only.
  class Query {
  public:
    bool pinned(const CompositorPlatform& platform, wl_output* output, const InputRect& panel);

  private:
    std::unordered_map<wl_output*, OutputContent> m_outputs;
  };

} // namespace shell::smart_auto_hide
