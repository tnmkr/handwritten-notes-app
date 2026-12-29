#include "app/pen_service.h"

#include <SDL3/SDL_log.h>

#include <algorithm>

#include "ink/brush/stock_brushes.h"

namespace {
constexpr float kEpsilon = 0.25f;

ink::BrushFamily FamilyFor(const PenService::State& state) {
  switch (state.tip) {
    case PenTip::kMarker:
      return ink::stock_brushes::Marker();
    case PenTip::kHighlighter:
      return ink::stock_brushes::Highlighter();
    case PenTip::kPressurePen:
      break;
  }
  // Pressure off: fixed-width round stroke, no pressure/speed behaviors.
  return state.pressure_enabled ? ink::stock_brushes::PressurePen()
                                : ink::stock_brushes::Marker();
}

ink::Color ColorFor(int index, PenTip tip) {
  const Rgba& c = kPalette[std::clamp(index, 0, int(kPalette.size()) - 1)];
  ink::Color color = ink::Color::FromUint8(c.r, c.g, c.b, c.a);
  if (tip == PenTip::kHighlighter) color = color.WithAlphaFloat(0.4f);
  return color;
}
}  // namespace

PenService::PenService() { RebuildBrush(); }

void PenService::SetSize(int px) {
  State next = state_;
  next.size = std::clamp(px, kMinPenSize, kMaxPenSize);
  Update(next);
}

void PenService::SetColorIndex(int index) {
  State next = state_;
  next.color_index = std::clamp(index, 0, int(kPalette.size()) - 1);
  Update(next);
}

void PenService::SetTip(PenTip tip) {
  if (static_cast<int>(tip) < 0 ||
      static_cast<int>(tip) > static_cast<int>(PenTip::kHighlighter)) {
    return;
  }
  State next = state_;
  next.tip = tip;
  Update(next);
}

void PenService::SetPressureEnabled(bool enabled) {
  State next = state_;
  next.pressure_enabled = enabled;
  Update(next);
}

void PenService::Reset() { Update(State{}); }

void PenService::Update(State next) {
  if (next == state_) return;
  const State before = state_;
  state_ = next;
  RebuildBrush();
  // Snapshot so listeners may subscribe/unsubscribe during dispatch.
  std::vector<Listener> snapshot;
  snapshot.reserve(listeners_.size());
  for (auto& [id, listener] : listeners_) snapshot.push_back(listener);
  for (auto& listener : snapshot) listener(before, state_);
}

PenService::Subscription PenService::Subscribe(Listener listener) {
  const Subscription id = next_subscription_++;
  listeners_.emplace_back(id, std::move(listener));
  return id;
}

void PenService::Unsubscribe(Subscription id) {
  std::erase_if(listeners_, [id](const auto& e) { return e.first == id; });
}

void PenService::RebuildBrush() {
  absl::StatusOr<ink::Brush> next = ink::Brush::Create(
      FamilyFor(state_), ColorFor(state_.color_index, state_.tip),
      static_cast<float>(state_.size), kEpsilon);
  if (!next.ok()) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Brush::Create failed: %s",
                 next.status().ToString().c_str());
    return;  // keep the previous brush
  }
  brush_ = *next;
}
