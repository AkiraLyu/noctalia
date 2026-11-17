#include "shell/smart_auto_hide.h"

#include "compositors/compositor_platform.h"
#include "shell/switcher/window_switcher_membership.h"
#include "shell/wayland/layer_surface.h"

#include <cmath>
#include <cstdint>

namespace shell::smart_auto_hide {

  InputRect
  panelRect(const LayerSurface& surface, int outputWidth, int outputHeight, float x, float y, float w, float h) {
    const auto origin = [](bool start, bool end, int before, int after, int extent, int size) {
      if (start) {
        return before;
      }
      if (end) {
        return extent - after - size;
      }
      return before + (std::max(0, extent - before - after) - size) / 2;
    };
    const auto anchor = surface.anchor();
    const int left = origin(
        (anchor & LayerShellAnchor::Left) != 0, (anchor & LayerShellAnchor::Right) != 0, surface.marginLeft(),
        surface.marginRight(), outputWidth, static_cast<int>(surface.width())
    );
    const int top = origin(
        (anchor & LayerShellAnchor::Top) != 0, (anchor & LayerShellAnchor::Bottom) != 0, surface.marginTop(),
        surface.marginBottom(), outputHeight, static_cast<int>(surface.height())
    );
    return {
        left + static_cast<int>(std::lround(x)), top + static_cast<int>(std::lround(y)),
        static_cast<int>(std::lround(w)), static_cast<int>(std::lround(h))
    };
  }

  bool overlaps(const OutputContent& content, const Workspace* active, const InputRect& panel) {
    const auto right = static_cast<std::int64_t>(panel.x) + panel.width;
    const auto bottom = static_cast<std::int64_t>(panel.y) + panel.height;
    return std::ranges::any_of(content.assignments, [&](const auto& window) {
      if ((window.minimizeState && window.minimizeState->minimized) || window.visibleOnScreen == false) {
        return false;
      }
      if (!window.visibleOnScreen.has_value()
          && !window.pinned
          && !(active && switcher_membership::workspaceKeyMatchesAssignment(window.workspaceKey, *active))
          && !std::ranges::contains(content.overlayKeys, window.workspaceKey)) {
        return false;
      }
      // A visible window with no published bounds still counts as content.
      if (!window.geometry || panel.width <= 0 || panel.height <= 0) {
        return true;
      }
      const auto& g = *window.geometry;
      const auto x = static_cast<std::int64_t>(g.x) - (g.globalCoordinates ? content.originX : 0);
      const auto y = static_cast<std::int64_t>(g.y) - (g.globalCoordinates ? content.originY : 0);
      return x < right && x + g.width > panel.x && y < bottom && y + g.height > panel.y;
    });
  }

  bool Query::pinned(const CompositorPlatform& platform, wl_output* output, const InputRect& panel) {
    if (platform.hasOverviewState() && platform.isOverviewOpen()) {
      return true;
    }
    auto [it, inserted] = m_outputs.try_emplace(output);
    auto& content = it->second;
    if (inserted) {
      content.assignments = platform.collisionWindows(output);
      if (content.assignments.empty()) {
        content.workspaces = platform.workspaces(output);
        content.overlayPresented = platform.hasOnScreenOverlay(output);
      } else {
        if (const auto* info = platform.findOutputByWl(output)) {
          content.originX = info->logicalX;
          content.originY = info->logicalY;
        }
        if (std::ranges::any_of(content.assignments, [](const auto& w) {
              return !w.visibleOnScreen.has_value() && !w.pinned;
            })) {
          content.workspaces = platform.workspaces(output);
          content.overlayKeys = platform.openOverlayWorkspaceKeys(output);
        }
      }
    }
    const auto anyUnminimized = [&] {
      if (!content.unminimized.has_value()) {
        content.unminimized = platform.hasUnminimizedToplevels(output).value_or(true);
      }
      return *content.unminimized;
    };
    return wantsPinnedVisible(content, false, anyUnminimized, panel);
  }

} // namespace shell::smart_auto_hide
