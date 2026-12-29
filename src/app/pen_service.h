#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

#include "ink/brush/brush.h"

enum class PenTip : int { kPressurePen = 0, kMarker = 1, kHighlighter = 2 };

inline constexpr int kMinPenSize = 2;
inline constexpr int kMaxPenSize = 48;
inline constexpr int kDefaultPenSize = 28;

struct Rgba {
  std::uint8_t r, g, b, a;
};

// color_index -> palette entry. Keep in sync with .swatch-N in the core panel.
inline constexpr std::array<Rgba, 8> kPalette = {{
    {0x1e, 0x1e, 0x1e, 0xff},
    {0x64, 0x74, 0x8b, 0xff},
    {0xd9, 0x2b, 0x2b, 0xff},
    {0xf0, 0x7c, 0x1a, 0xff},
    {0xf2, 0xc2, 0x30, 0xff},
    {0x1f, 0x9d, 0x55, 0xff},
    {0x25, 0x63, 0xeb, 0xff},
    {0x7c, 0x3a, 0xed, 0xff},
}};

// Source of truth for pen settings. UI (core or third-party, bound or scripted)
// talks to this only through the `pen` model or host.pen.
class PenService {
 public:
  struct State {
    int size = kDefaultPenSize;
    int color_index = 0;
    PenTip tip = PenTip::kPressurePen;
    // When false the Pen tip draws with Ink's fixed-width round Marker brush
    // instead of the pressure-sensitive PressurePen. Marker and Highlighter
    // never respond to pressure, so the flag only affects `kPressurePen`.
    bool pressure_enabled = true;
    bool operator==(const State&) const = default;
  };
  using Listener = std::function<void(const State& before, const State& after)>;
  using Subscription = std::uint64_t;

  PenService();

  const State& state() const { return state_; }
  const ink::Brush& brush() const { return brush_; }

  void SetSize(int px);
  void SetColorIndex(int index);
  void SetTip(PenTip tip);
  void SetPressureEnabled(bool enabled);
  void Reset();

  Subscription Subscribe(Listener listener);
  void Unsubscribe(Subscription id);

 private:
  void Update(State next);
  void RebuildBrush();

  State state_;
  ink::Brush brush_;
  Subscription next_subscription_ = 1;
  std::vector<std::pair<Subscription, Listener>> listeners_;
};
