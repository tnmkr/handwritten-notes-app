#pragma once

#include <string>
#include <vector>

// Layout math is done in density-independent pixels (dp) with a top-left
// window origin. Workbench converts to framebuffer pixels for RmlUi/Ink.
struct DpRect {
  int x = 0, y = 0, w = 0, h = 0;
  bool operator==(const DpRect&) const = default;
};

enum class DockEdge { kLeft, kRight, kBottom };
enum class Anchor { kTopLeft, kTopRight, kBottomLeft, kBottomRight };
enum class PresentationKind { kHidden, kDocked, kFloating, kChip };

struct PanelIntent {
  enum class Mode { kHidden, kDocked, kFloating } mode = Mode::kHidden;
  DockEdge dock_edge = DockEdge::kBottom;
  int dock_size_dp = 0;  // 0 = auto
  Anchor anchor = Anchor::kBottomRight;
  int dx_dp = 12, dy_dp = 12;
  int width_dp = 320;
  int height_dp = 0;  // 0 = auto
  bool operator==(const PanelIntent&) const = default;
};

// Presentation hints from register_panel. Widths are container widths; heights
// are minimum content (panel body) heights, i.e. excluding host chrome.
struct PanelHints {
  int min_width_dp = 200;
  int min_height_dp = 80;
  int preferred_width_dp = 320;
};

struct PanelRequest {
  std::string panel_id;
  PanelIntent intent;
  PanelHints hints;
  int auto_height_dp = 0;  // measured content height at this width; 0 = unknown
};

struct Placement {
  PresentationKind kind = PresentationKind::kHidden;
  DockEdge edge = DockEdge::kBottom;  // valid when kind == kDocked
  DpRect frame;                       // container frame incl. chrome (window dp)
  DpRect client;                      // panel document box inside frame
  bool needs_measure = false;         // auto height still unknown/stale
  int measure_width_dp = 0;           // container width to lay out for measuring
};

struct PresentResult {
  std::vector<Placement> placements;  // same order as requests
  DpRect stage;                       // canvas stage after real docks (window dp)
};

// Chrome/layout constants (dp), workbench-owned.
inline constexpr int kDockStripDp = 28;
inline constexpr int kFloatHeaderDp = 36;
inline constexpr int kFloatingMarginDp = 8;
inline constexpr int kChipDp = 44;
inline constexpr int kMainMinWDp = 320;
inline constexpr int kMainMinHDp = 240;
inline constexpr int kAutoSideMaxWDp = 320;
inline constexpr int kMinFloatWDp = 180;
inline constexpr int kMinFloatHDp = 80;

// `usable` is the window minus safe-area insets. `reserved_top_dp` is the
// screen header height at the top of `usable`; docks, floats and the stage all
// live below it. Docks carve the stage; floats overlay the stage and are
// clamped inside the usable area below the header; chips are laid out by the
// workbench rail.
PresentResult Present(const std::vector<PanelRequest>& panels, DpRect usable,
                      int reserved_top_dp);
