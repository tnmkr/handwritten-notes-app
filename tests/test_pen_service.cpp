#include "app/pen_service.h"

#include <cmath>
#include <vector>

#include "ink/brush/stock_brushes.h"
#include "ink/color/color.h"
#include "test_harness.h"

namespace {

bool Near(float a, float b, float eps = 0.02f) {
  return std::fabs(a - b) <= eps;
}

std::uint32_t PackRgba(const Rgba& c) {
  return (std::uint32_t(c.r) << 24) | (std::uint32_t(c.g) << 16) |
         (std::uint32_t(c.b) << 8) | std::uint32_t(c.a);
}

}  // namespace

TEST(PenServiceDefaults) {
  PenService pen;
  CHECK(pen.state().size == kDefaultPenSize);
  CHECK(pen.state().color_index == 0);
  CHECK(pen.state().tip == PenTip::kPressurePen);
  CHECK(Near(pen.brush().GetSize(), float(kDefaultPenSize)));
  CHECK(Near(pen.brush().GetColor().GetAlphaFloat(), 1.0f));
}

TEST(PenServiceClampsSizeAndColor) {
  PenService pen;
  pen.SetSize(-100);
  CHECK(pen.state().size == kMinPenSize);
  CHECK(Near(pen.brush().GetSize(), float(kMinPenSize)));

  pen.SetSize(999);
  CHECK(pen.state().size == kMaxPenSize);
  CHECK(Near(pen.brush().GetSize(), float(kMaxPenSize)));

  pen.SetColorIndex(-5);
  CHECK(pen.state().color_index == 0);
  pen.SetColorIndex(100);
  CHECK(pen.state().color_index == int(kPalette.size()) - 1);
}

TEST(PenServiceInvalidTipIgnored) {
  PenService pen;
  pen.SetTip(PenTip::kMarker);
  CHECK(pen.state().tip == PenTip::kMarker);
  pen.SetTip(static_cast<PenTip>(-1));
  CHECK(pen.state().tip == PenTip::kMarker);
  pen.SetTip(static_cast<PenTip>(99));
  CHECK(pen.state().tip == PenTip::kMarker);
}

TEST(PenServiceBrushRebuildsAndHighlighterAlpha) {
  PenService pen;
  pen.SetColorIndex(2);
  const ink::Color marker_color = pen.brush().GetColor();
  CHECK(marker_color.AsUint8(ink::Color::Format::kGammaEncoded).r ==
        kPalette[2].r);
  CHECK(Near(marker_color.GetAlphaFloat(), 1.0f));

  pen.SetSize(12);
  CHECK(Near(pen.brush().GetSize(), 12.0f));

  pen.SetTip(PenTip::kHighlighter);
  CHECK(pen.state().tip == PenTip::kHighlighter);
  CHECK(Near(pen.brush().GetColor().GetAlphaFloat(), 0.4f));
  CHECK(Near(pen.brush().GetSize(), 12.0f));

  pen.SetTip(PenTip::kMarker);
  CHECK(Near(pen.brush().GetColor().GetAlphaFloat(), 1.0f));
}

TEST(PenServiceSubscriptionsAndReset) {
  PenService pen;
  struct Event {
    PenService::State before;
    PenService::State after;
  };
  std::vector<Event> events;
  const auto sub = pen.Subscribe(
      [&](const PenService::State& b, const PenService::State& a) {
        events.push_back({b, a});
      });
  const auto second = pen.Subscribe(
      [&](const PenService::State& b, const PenService::State& a) {
        events.push_back({b, a});
      });
  (void)second;

  pen.SetSize(28);  // unchanged -> no notification
  CHECK(events.empty());

  pen.SetSize(40);
  CHECK(events.size() == 2);
  CHECK(events[0].before.size == 28);
  CHECK(events[0].after.size == 40);

  pen.Unsubscribe(sub);
  events.clear();
  pen.SetColorIndex(3);
  CHECK(events.size() == 1);  // only the second subscription remains
  CHECK(events[0].after.color_index == 3);

  pen.Reset();
  CHECK(pen.state() == PenService::State{});
  CHECK(Near(pen.brush().GetSize(), float(kDefaultPenSize)));
  CHECK(Near(pen.brush().GetColor().GetAlphaFloat(), 1.0f));
}

TEST(PenServicePressureToggle) {
  PenService pen;
  CHECK(pen.state().pressure_enabled);
  CHECK(pen.brush().GetFamily() == ink::stock_brushes::PressurePen());

  int events = 0;
  bool saw_before = false;
  bool saw_after = false;
  const auto sub = pen.Subscribe(
      [&](const PenService::State& before, const PenService::State& after) {
        ++events;
        saw_before = before.pressure_enabled;
        saw_after = after.pressure_enabled;
      });
  pen.SetPressureEnabled(false);
  CHECK(!pen.state().pressure_enabled);
  CHECK(pen.brush().GetFamily() == ink::stock_brushes::Marker());
  CHECK(events == 1);
  CHECK(saw_before);
  CHECK(!saw_after);
  pen.SetPressureEnabled(false);  // unchanged -> no notification
  CHECK(events == 1);
  pen.Unsubscribe(sub);

  // Pen tip stays fixed-width across other changes; Marker/Highlighter keep
  // their own families.
  pen.SetSize(14);
  CHECK(pen.brush().GetFamily() == ink::stock_brushes::Marker());
  CHECK(Near(pen.brush().GetSize(), 14.0f));
  pen.SetTip(PenTip::kHighlighter);
  CHECK(pen.brush().GetFamily() == ink::stock_brushes::Highlighter());
  pen.SetTip(PenTip::kMarker);
  CHECK(pen.brush().GetFamily() == ink::stock_brushes::Marker());
  pen.SetTip(PenTip::kPressurePen);
  CHECK(pen.brush().GetFamily() == ink::stock_brushes::Marker());

  // Reset restores pressure sensitivity and the PressurePen family.
  pen.Reset();
  CHECK(pen.state() == PenService::State{});
  CHECK(pen.brush().GetFamily() == ink::stock_brushes::PressurePen());
}

TEST(PenServicePaletteMatchesSwatchConstants) {
  for (const Rgba& c : kPalette) {
    CHECK(c.a == 0xff);
    CHECK(PackRgba(c) != 0);
  }
  CHECK(kPalette.size() == 8);
}

int main() { return test_harness::RunAll(); }
