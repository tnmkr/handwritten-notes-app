#include "ui/presenter.h"

#include <initializer_list>

#include "test_harness.h"

namespace {

constexpr DpRect kPortrait{0, 0, 360, 780};
constexpr DpRect kLandscape{0, 0, 780, 360};
constexpr DpRect kTablet{0, 0, 1280, 800};

PanelRequest DockBottom(const char* id, int size_dp = 0, int auto_height_dp = 0,
                        PanelHints hints = {}) {
  PanelRequest r;
  r.panel_id = id;
  r.intent.mode = PanelIntent::Mode::kDocked;
  r.intent.dock_edge = DockEdge::kBottom;
  r.intent.dock_size_dp = size_dp;
  r.hints = hints;
  r.auto_height_dp = auto_height_dp;
  return r;
}

PanelRequest DockSide(const char* id, DockEdge edge, int size_dp = 0,
                      PanelHints hints = {}) {
  PanelRequest r;
  r.panel_id = id;
  r.intent.mode = PanelIntent::Mode::kDocked;
  r.intent.dock_edge = edge;
  r.intent.dock_size_dp = size_dp;
  r.hints = hints;
  return r;
}

PanelRequest Float(const char* id, int w = 320, int h = 0, int auto_h = 0,
                   Anchor anchor = Anchor::kBottomRight, int dx = 12,
                   int dy = 12, PanelHints hints = {}) {
  PanelRequest r;
  r.panel_id = id;
  r.intent.mode = PanelIntent::Mode::kFloating;
  r.intent.anchor = anchor;
  r.intent.dx_dp = dx;
  r.intent.dy_dp = dy;
  r.intent.width_dp = w;
  r.intent.height_dp = h;
  r.hints = hints;
  r.auto_height_dp = auto_h;
  return r;
}

bool Same(const DpRect& a, const DpRect& b) { return a == b; }

}  // namespace

TEST(PresenterBottomDockAutoMeasured) {
  const auto res = Present({DockBottom("pen", 0, 150)}, kPortrait, 44);
  CHECK(res.placements.size() == 1);
  const Placement& p = res.placements[0];
  CHECK(p.kind == PresentationKind::kDocked);
  CHECK(p.edge == DockEdge::kBottom);
  CHECK(!p.needs_measure);
  CHECK(Same(p.frame, {0, 602, 360, 178}));
  CHECK(Same(p.client, {0, 630, 360, 150}));
  CHECK(Same(res.stage, {0, 44, 360, 558}));
}

TEST(PresenterBottomDockNeedsMeasureWhenAutoUnknown) {
  const auto res = Present({DockBottom("pen", 0, 0)}, kPortrait, 44);
  const Placement& p = res.placements[0];
  CHECK(p.kind == PresentationKind::kChip);
  CHECK(p.needs_measure);
  CHECK(p.measure_width_dp == 360);
  CHECK(Same(res.stage, {0, 44, 360, 736}));
}

TEST(PresenterBottomDockAutoHeightAtLeastMinContentHeight) {
  PanelHints hints;
  hints.min_height_dp = 88;
  const auto res = Present({DockBottom("pen", 0, 40, hints)}, kPortrait, 44);
  const Placement& p = res.placements[0];
  CHECK(p.kind == PresentationKind::kDocked);
  CHECK(p.frame.h == 88 + kDockStripDp);
  CHECK(p.client.h == 88);
}

TEST(PresenterBottomDockExplicitAndBoundary) {
  // 780 - 44 header = 736 area. 500 + 240 exactly fits.
  auto res = Present({DockBottom("pen", 500)}, {0, 0, 360, 784}, 44);
  CHECK(res.placements[0].kind == PresentationKind::kDocked);
  CHECK(Same(res.placements[0].frame, {0, 284, 360, 500}));
  CHECK(Same(res.stage, {0, 44, 360, 240}));

  // One dp less leaves 239 < 240 -> chip, stored intent untouched by presenter.
  res = Present({DockBottom("pen", 500)}, kPortrait, 44);
  CHECK(res.placements[0].kind == PresentationKind::kChip);
  CHECK(Same(res.stage, {0, 44, 360, 736}));
}

TEST(PresenterBottomDockTooSmallClampedToMinAndTooBigBecomesChip) {
  auto res = Present({DockBottom("pen", 10)}, kPortrait, 44);
  CHECK(res.placements[0].kind == PresentationKind::kDocked);
  CHECK(res.placements[0].frame.h == 80 + kDockStripDp);

  res = Present({DockBottom("pen", 1000)}, kPortrait, 44);
  CHECK(res.placements[0].kind == PresentationKind::kChip);
}

TEST(PresenterSideDockRightTablet) {
  const auto res = Present({DockSide("pen", DockEdge::kRight)}, kTablet, 44);
  const Placement& p = res.placements[0];
  CHECK(p.kind == PresentationKind::kDocked);
  CHECK(p.edge == DockEdge::kRight);
  CHECK(Same(p.frame, {960, 44, 320, 756}));
  CHECK(Same(p.client, {960, 72, 320, 728}));
  CHECK(Same(res.stage, {0, 44, 960, 756}));
}

TEST(PresenterSideDockCollapsesWhenCanvasWouldBeNarrowerThanMainMin) {
  // 640 wide: 640 - 320 = 320 >= 320 -> still docked.
  auto res = Present({DockSide("pen", DockEdge::kRight)}, {0, 0, 640, 800}, 44);
  CHECK(res.placements[0].kind == PresentationKind::kDocked);
  CHECK(res.placements[0].frame.x == 320);
  CHECK(res.stage.w == 320);

  // 639 wide: 319 remaining -> chip.
  res = Present({DockSide("pen", DockEdge::kRight)}, {0, 0, 639, 800}, 44);
  CHECK(res.placements[0].kind == PresentationKind::kChip);
  CHECK(res.stage.w == 639);
  CHECK(!res.placements[0].needs_measure);
}

TEST(PresenterSideDockPreferredClampedToHintsAndAutoMax) {
  PanelHints wide_pref;
  wide_pref.preferred_width_dp = 500;
  auto res = Present({DockSide("pen", DockEdge::kLeft, 0, wide_pref)},
                     kTablet, 44);
  CHECK(res.placements[0].frame.w == 320);  // auto max

  PanelHints tiny_pref;
  tiny_pref.min_width_dp = 200;
  tiny_pref.preferred_width_dp = 120;
  res = Present({DockSide("pen", DockEdge::kLeft, 0, tiny_pref)}, kTablet, 44);
  CHECK(res.placements[0].frame.w == 200);
}

TEST(PresenterSideDockExplicitTooLargeBecomesChipUntilWindowGrows) {
  auto res = Present({DockSide("pen", DockEdge::kRight, 999)}, kTablet, 44);
  CHECK(res.placements[0].kind == PresentationKind::kChip);
  res = Present({DockSide("pen", DockEdge::kRight, 999)}, {0, 0, 1319, 800}, 44);
  CHECK(res.placements[0].kind == PresentationKind::kDocked);
  CHECK(res.placements[0].frame.w == 999);
  CHECK(res.stage.w == 320);
  CHECK(res.placements[0].frame.x == 320);
}

TEST(PresenterUsesUsableInsets) {
  const DpRect usable{10, 20, 340, 760};
  const auto res = Present({DockBottom("pen", 0, 150)}, usable, 44);
  const Placement& p = res.placements[0];
  CHECK(p.kind == PresentationKind::kDocked);
  CHECK(Same(p.frame, {10, 602, 340, 178}));
  CHECK(Same(p.client, {10, 630, 340, 150}));
  CHECK(Same(res.stage, {10, 64, 340, 538}));
}

TEST(PresenterMultipleDocksOrderAndStage) {
  const auto res = Present(
      {DockSide("a", DockEdge::kRight, 260), DockSide("b", DockEdge::kLeft, 240),
       DockBottom("c", 0, 150)},
      kTablet, 44);
  CHECK(Same(res.placements[0].frame, {1020, 44, 260, 756}));
  CHECK(Same(res.placements[1].frame, {0, 44, 240, 756}));
  CHECK(Same(res.placements[2].frame, {240, 622, 780, 178}));
  CHECK(Same(res.placements[2].client, {240, 650, 780, 150}));
  CHECK(Same(res.stage, {240, 44, 780, 578}));
}

TEST(PresenterFloatAutoHeightAnchoredBottomRight) {
  const auto res = Present({Float("pen", 320, 0, 150)}, kPortrait, 44);
  const Placement& p = res.placements[0];
  CHECK(p.kind == PresentationKind::kFloating);
  CHECK(Same(p.frame, {28, 582, 320, 186}));
  CHECK(Same(p.client, {28, 618, 320, 150}));
  CHECK(Same(res.stage, {0, 44, 360, 736}));
}

TEST(PresenterFloatAutoNeedsMeasureThenFloats) {
  const auto res = Present({Float("pen", 320, 0, 0)}, kPortrait, 44);
  const Placement& p = res.placements[0];
  CHECK(p.kind == PresentationKind::kChip);
  CHECK(p.needs_measure);
  CHECK(p.measure_width_dp == 320);
}

TEST(PresenterFloatAutoTooTallBecomesChip) {
  const auto res = Present({Float("pen", 320, 0, 700)}, kPortrait, 44);
  CHECK(res.placements[0].kind == PresentationKind::kChip);
  CHECK(!res.placements[0].needs_measure);
}

TEST(PresenterFloatMarginsAndClamp) {
  const auto res = Present({Float("pen", 320, 200, 0, Anchor::kTopLeft, 0, 0)},
                           kPortrait, 44);
  CHECK(res.placements[0].kind == PresentationKind::kFloating);
  CHECK(Same(res.placements[0].frame, {8, 52, 320, 200}));
  CHECK(Same(res.placements[0].client, {8, 88, 320, 164}));
}

TEST(PresenterFloatHugeIsClampedInsideUsableArea) {
  const auto res = Present({Float("pen", 5000, 5000)}, kPortrait, 44);
  const Placement& p = res.placements[0];
  CHECK(p.kind == PresentationKind::kFloating);
  CHECK(Same(p.frame, {8, 52, 344, 720}));
  CHECK(Same(p.client, {8, 88, 344, 684}));
}

TEST(PresenterFloatClampsToMinSizes) {
  PanelHints hints;
  hints.min_width_dp = 100;
  hints.min_height_dp = 60;
  const auto res = Present({Float("pen", 50, 20, 0, Anchor::kTopRight, 12, 12, hints)},
                           kPortrait, 44);
  const Placement& p = res.placements[0];
  CHECK(p.kind == PresentationKind::kFloating);
  CHECK(p.frame.w == kMinFloatWDp);
  CHECK(p.frame.h == hints.min_height_dp + kFloatHeaderDp);
  CHECK(p.frame.x == 360 - 12 - kMinFloatWDp);
  CHECK(p.frame.y == 44 + 12);
}

TEST(PresenterFloatBottomLeftAnchorAutoHeight) {
  const auto res = Present(
      {Float("pen", 300, 0, 120, Anchor::kBottomLeft, 16, 20)}, kPortrait, 44);
  const Placement& p = res.placements[0];
  CHECK(p.kind == PresentationKind::kFloating);
  CHECK(Same(p.frame, {16, 780 - 20 - (120 + 36), 300, 156}));
}

TEST(PresenterTinyWindowAllPanelsChip) {
  PanelRequest bottom = DockBottom("b", 0, 150);
  PanelRequest right = DockSide("r", DockEdge::kRight);
  PanelRequest flt = Float("f", 320, 300, 0);
  const auto res = Present({bottom, right, flt}, {0, 0, 200, 150}, 44);
  for (const Placement& p : res.placements) {
    CHECK(p.kind == PresentationKind::kChip);
  }
  CHECK(!res.placements[0].needs_measure);  // width 200, auto 150 > min area
  CHECK(Same(res.stage, {0, 44, 200, 106}));

  // Zero-sized window stays safe.
  const auto zero = Present({bottom, right, flt}, {0, 0, 0, 0}, 44);
  for (const Placement& p : zero.placements) {
    CHECK(p.kind == PresentationKind::kChip);
  }
  CHECK(Same(zero.stage, {0, 0, 0, 0}));
}

TEST(PresenterLandscapeAndNarrowWindowsCollapseDocksToChips) {
  // 780x360 with header: area is only 316 tall, so a 178 tall auto bottom dock
  // would leave 138 < MAIN_MIN_H -> chip. The 320dp right dock still fits
  // (780 - 320 = 460 >= 320) and takes a full-height column.
  auto res = Present({DockSide("r", DockEdge::kRight), DockBottom("b", 0, 150)},
                     kLandscape, 44);
  CHECK(res.placements[0].kind == PresentationKind::kDocked);
  CHECK(Same(res.placements[0].frame, {460, 44, 320, 316}));
  CHECK(Same(res.placements[0].client, {460, 72, 320, 288}));
  CHECK(res.placements[1].kind == PresentationKind::kChip);
  CHECK(Same(res.stage, {0, 44, 460, 316}));

  // 630x500: the right dock collapses (630-320=310 < 320) while the bottom
  // dock fits (456-178=278 >= 240).
  res = Present({DockSide("r", DockEdge::kRight), DockBottom("b", 0, 150)},
                {0, 0, 630, 500}, 44);
  CHECK(res.placements[0].kind == PresentationKind::kChip);
  CHECK(res.placements[1].kind == PresentationKind::kDocked);
  CHECK(Same(res.placements[1].frame, {0, 322, 630, 178}));
  CHECK(Same(res.placements[1].client, {0, 350, 630, 150}));
  CHECK(Same(res.stage, {0, 44, 630, 278}));
}

TEST(PresenterHiddenAndFloatOverlayDoNotChangeStage) {
  PanelRequest hidden;
  hidden.panel_id = "h";
  hidden.intent.mode = PanelIntent::Mode::kHidden;
  const auto res = Present({Float("f", 320, 0, 100), hidden}, kTablet, 44);
  CHECK(res.placements[0].kind == PresentationKind::kFloating);
  CHECK(res.placements[1].kind == PresentationKind::kHidden);
  CHECK(Same(res.placements[1].frame, {0, 0, 0, 0}));
  CHECK(Same(res.stage, {0, 44, 1280, 756}));
}

TEST(PresenterBottomDockAutoMinimumReservesMainArea) {
  // Landscape 780x360 with header 44 -> area 316. MAIN_MIN_H 240 leaves 76 for
  // a dock; min content 80 + strip 28 = 108 does not fit -> chip.
  const auto res = Present({DockBottom("b", 0, 10)}, kLandscape, 44);
  CHECK(res.placements[0].kind == PresentationKind::kChip);
  CHECK(Same(res.stage, {0, 44, 780, 316}));

  // A 700dp-tall landscape-ish window has room for the dock.
  const auto tall = Present({DockBottom("b", 0, 150)}, {0, 0, 780, 700}, 44);
  CHECK(tall.placements[0].kind == PresentationKind::kDocked);
  CHECK(tall.stage.h == 700 - 44 - 178);
}
