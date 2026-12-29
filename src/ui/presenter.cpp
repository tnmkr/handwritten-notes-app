#include "ui/presenter.h"

#include <algorithm>

namespace {

DpRect ClampFloatToArea(DpRect frame, const DpRect& area, int margin) {
  const int min_x = area.x + margin;
  const int max_x = area.x + area.w - margin - frame.w;
  const int min_y = area.y + margin;
  const int max_y = area.y + area.h - margin - frame.h;
  frame.x = max_x >= min_x ? std::clamp(frame.x, min_x, max_x) : min_x;
  frame.y = max_y >= min_y ? std::clamp(frame.y, min_y, max_y) : min_y;
  return frame;
}

DpRect PlaceFromAnchor(Anchor anchor, int dx, int dy, int w, int h,
                       const DpRect& area) {
  dx = std::max(0, dx);
  dy = std::max(0, dy);
  const bool right =
      anchor == Anchor::kTopRight || anchor == Anchor::kBottomRight;
  const bool bottom =
      anchor == Anchor::kBottomLeft || anchor == Anchor::kBottomRight;
  DpRect frame;
  frame.w = w;
  frame.h = h;
  frame.x = right ? area.x + area.w - dx - w : area.x + dx;
  frame.y = bottom ? area.y + area.h - dy - h : area.y + dy;
  return ClampFloatToArea(frame, area, kFloatingMarginDp);
}

DpRect ClientForFrame(const DpRect& frame, int chrome_top) {
  DpRect client;
  client.x = frame.x;
  client.y = frame.y + chrome_top;
  client.w = frame.w;
  client.h = std::max(0, frame.h - chrome_top);
  return client;
}

}  // namespace

PresentResult Present(const std::vector<PanelRequest>& panels, DpRect usable,
                      int reserved_top_dp) {
  PresentResult result;
  result.placements.resize(panels.size());

  usable.w = std::max(0, usable.w);
  usable.h = std::max(0, usable.h);

  // Area below the screen header: the region docks/floats/stage share.
  DpRect area = usable;
  const int header = std::clamp(reserved_top_dp, 0, area.h);
  area.y += header;
  area.h -= header;
  DpRect stage = area;

  for (size_t i = 0; i < panels.size(); ++i) {
    const PanelRequest& request = panels[i];
    Placement& out = result.placements[i];
    const PanelIntent& intent = request.intent;

    if (intent.mode == PanelIntent::Mode::kHidden) continue;

    PanelHints hints = request.hints;
    hints.min_width_dp = std::max(0, hints.min_width_dp);
    hints.min_height_dp = std::max(0, hints.min_height_dp);
    hints.preferred_width_dp = std::max(0, hints.preferred_width_dp);

    if (intent.mode == PanelIntent::Mode::kDocked) {
      if (intent.dock_edge == DockEdge::kLeft ||
          intent.dock_edge == DockEdge::kRight) {
        const int auto_max = std::max(kAutoSideMaxWDp, hints.min_width_dp);
        const int auto_min = std::min(hints.min_width_dp, auto_max);
        const int auto_width =
            std::clamp(hints.preferred_width_dp, auto_min, auto_max);
        int width = intent.dock_size_dp > 0 ? intent.dock_size_dp : auto_width;
        width = std::clamp(width, hints.min_width_dp,
                           std::max(stage.w, hints.min_width_dp));

        if (width > 0 && width >= hints.min_width_dp &&
            stage.w - width >= kMainMinWDp) {
          out.kind = PresentationKind::kDocked;
          out.edge = intent.dock_edge;
          const int x = intent.dock_edge == DockEdge::kLeft
                            ? stage.x
                            : stage.x + stage.w - width;
          out.frame = {x, stage.y, width, stage.h};
          out.client = ClientForFrame(out.frame, kDockStripDp);
          if (intent.dock_edge == DockEdge::kLeft) {
            stage.x += width;
          }
          stage.w -= width;
        } else {
          out.kind = PresentationKind::kChip;
        }
        continue;
      }

      // Bottom dock: width fills the stage, height is explicit or measured.
      const int min_total_h = hints.min_height_dp + kDockStripDp;
      int total_h = 0;
      bool height_known = false;
      if (intent.dock_size_dp > 0) {
        total_h = std::clamp(intent.dock_size_dp, min_total_h,
                             std::max(stage.h, min_total_h));
        height_known = true;
      } else if (request.auto_height_dp > 0) {
        total_h = std::max(request.auto_height_dp, hints.min_height_dp) +
                  kDockStripDp;
        height_known = true;
      } else if (stage.w > 0) {
        out.needs_measure = true;
        out.measure_width_dp = stage.w;
      }

      if (height_known && total_h > 0 && total_h <= stage.h &&
          stage.h - total_h >= kMainMinHDp && total_h >= min_total_h) {
        out.kind = PresentationKind::kDocked;
        out.edge = DockEdge::kBottom;
        out.frame = {stage.x, stage.y + stage.h - total_h, stage.w, total_h};
        out.client = ClientForFrame(out.frame, kDockStripDp);
        stage.h -= total_h;
      } else {
        out.kind = PresentationKind::kChip;
      }
      continue;
    }

    // Floating.
    const int max_w = area.w - 2 * kFloatingMarginDp;
    const int max_h = area.h - 2 * kFloatingMarginDp;
    const int min_w = std::max(hints.min_width_dp, kMinFloatWDp);
    const int min_frame_h = hints.min_height_dp + kFloatHeaderDp;

    if (max_w < min_w || max_h < min_frame_h || max_w <= 0 || max_h <= 0) {
      out.kind = PresentationKind::kChip;
      continue;
    }

    const int w = std::clamp(intent.width_dp, min_w, max_w);
    if (intent.height_dp > 0) {
      const int h = std::clamp(intent.height_dp, min_frame_h, max_h);
      out.frame = PlaceFromAnchor(intent.anchor, intent.dx_dp, intent.dy_dp, w,
                                  h, area);
      out.client = ClientForFrame(out.frame, kFloatHeaderDp);
      out.kind = PresentationKind::kFloating;
    } else if (request.auto_height_dp > 0) {
      const int content_h =
          std::max(request.auto_height_dp, hints.min_height_dp);
      const int h = content_h + kFloatHeaderDp;
      if (h <= max_h) {
        out.frame = PlaceFromAnchor(intent.anchor, intent.dx_dp, intent.dy_dp,
                                    w, h, area);
        out.client = ClientForFrame(out.frame, kFloatHeaderDp);
        out.kind = PresentationKind::kFloating;
      } else {
        out.kind = PresentationKind::kChip;
      }
    } else {
      out.kind = PresentationKind::kChip;
      out.needs_measure = true;
      out.measure_width_dp = w;
    }
  }

  result.stage = stage;
  return result;
}
