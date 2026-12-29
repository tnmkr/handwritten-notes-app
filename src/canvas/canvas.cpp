#include "canvas/canvas.h"

#include <SDL3/SDL_log.h>

namespace {

// Nanoseconds on SDL's monotonic clock -> Ink's stroke-relative duration.
ink::Duration32 NanosToDuration(Uint64 nanoseconds) {
  return ink::Duration32::Seconds(
      static_cast<float>(static_cast<double>(nanoseconds) / 1e9));
}

// Clamps pen pressure to Ink's valid [0, 1] range (and maps NaN to 0).
float ClampPressure(float pressure) {
  if (!(pressure >= 0.0f)) return 0.0f;  // Also catches NaN.
  if (pressure > 1.0f) return 1.0f;
  return pressure;
}

}  // namespace

Canvas::Canvas(SDL_Window* window,
               ink::rendering::opengl::OpenGlRenderer& renderer)
    : window_(window), renderer_(renderer) {}

ink::Point Canvas::WindowToCanvas(float window_x, float window_y) const {
  int window_width = 0;
  int window_height = 0;
  int pixel_width = 0;
  int pixel_height = 0;
  SDL_GetWindowSize(window_, &window_width, &window_height);
  SDL_GetWindowSizeInPixels(window_, &pixel_width, &pixel_height);
  const float sx =
      window_width > 0 ? static_cast<float>(pixel_width) / window_width : 1.0f;
  const float sy =
      window_height > 0 ? static_cast<float>(pixel_height) / window_height : 1.0f;
  return {window_x * sx - static_cast<float>(stage_px_.x),
          window_y * sy - static_cast<float>(stage_px_.y)};
}

ink::StrokeInput Canvas::MakeMouseInput(float window_x, float window_y,
                                        ink::Duration32 elapsed_time) const {
  ink::StrokeInput input;
  input.tool_type = ink::StrokeInput::ToolType::kMouse;
  input.position = WindowToCanvas(window_x, window_y);
  input.elapsed_time = elapsed_time;
  input.pressure = 0.5f;
  return input;
}

ink::StrokeInput Canvas::MakePenInput(float window_x, float window_y,
                                      ink::Duration32 elapsed_time,
                                      float pressure) const {
  ink::StrokeInput input;
  input.tool_type = ink::StrokeInput::ToolType::kStylus;
  input.position = WindowToCanvas(window_x, window_y);
  input.elapsed_time = elapsed_time;
  input.pressure = ClampPressure(pressure);
  return input;
}

void Canvas::AppendInput(ink::StrokeInputBatch& batch,
                         const ink::StrokeInput& input) {
  if (!batch.IsEmpty()) {
    const ink::StrokeInput previous = batch.Last();
    if (previous.position == input.position &&
        previous.elapsed_time == input.elapsed_time) {
      return;
    }
  }
  const absl::Status status = batch.Append(input);
  if (!status.ok()) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Ignored invalid input: %s",
                 status.ToString().c_str());
  }
}

void Canvas::BeginStroke(ActiveInput input, const ink::Brush& brush, float x,
                         float y, Uint64 timestamp_ns, float pressure) {
  if (active_input_ != ActiveInput::kNone) return;
  stroke_start_ns_ = timestamp_ns;
  active_stroke_.Start(brush);
  pending_inputs_.Clear();
  active_input_ = input;
  finish_requested_ = false;
  const ink::StrokeInput sample =
      input == ActiveInput::kPen
          ? MakePenInput(x, y, ink::Duration32::Zero(), pressure)
          : MakeMouseInput(x, y, ink::Duration32::Zero());
  AppendInput(pending_inputs_, sample);
}

void Canvas::AddPoint(ActiveInput input, float x, float y, Uint64 timestamp_ns,
                      float pressure) {
  if (active_input_ != input) return;
  const Uint64 delta_ns =
      timestamp_ns >= stroke_start_ns_ ? timestamp_ns - stroke_start_ns_ : 0;
  const ink::StrokeInput sample =
      input == ActiveInput::kPen
          ? MakePenInput(x, y, NanosToDuration(delta_ns), pressure)
          : MakeMouseInput(x, y, NanosToDuration(delta_ns));
  AppendInput(pending_inputs_, sample);
}

void Canvas::EndStrokeInput(ActiveInput input, float x, float y,
                            Uint64 timestamp_ns, float pressure) {
  if (active_input_ != input) return;
  AddPoint(input, x, y, timestamp_ns, pressure);
  finish_requested_ = true;
}

void Canvas::BeginMouseStroke(const ink::Brush& brush, float window_x,
                              float window_y, Uint64 timestamp_ns) {
  BeginStroke(ActiveInput::kMouse, brush, window_x, window_y, timestamp_ns, 0.5f);
}

void Canvas::AddMousePoint(float window_x, float window_y,
                           Uint64 timestamp_ns) {
  AddPoint(ActiveInput::kMouse, window_x, window_y, timestamp_ns, 0.5f);
}

void Canvas::EndMouseStroke(float window_x, float window_y,
                            Uint64 timestamp_ns) {
  EndStrokeInput(ActiveInput::kMouse, window_x, window_y, timestamp_ns, 0.5f);
}

void Canvas::BeginPenStroke(const ink::Brush& brush, float window_x,
                            float window_y, Uint64 timestamp_ns,
                            float pressure) {
  BeginStroke(ActiveInput::kPen, brush, window_x, window_y, timestamp_ns,
              pressure);
}

void Canvas::AddPenPoint(float window_x, float window_y, Uint64 timestamp_ns,
                         float pressure) {
  AddPoint(ActiveInput::kPen, window_x, window_y, timestamp_ns, pressure);
}

void Canvas::EndPenStroke(float window_x, float window_y, Uint64 timestamp_ns,
                          float pressure) {
  EndStrokeInput(ActiveInput::kPen, window_x, window_y, timestamp_ns, pressure);
}

bool Canvas::WantsAnimation() const {
  if (active_input_ == ActiveInput::kNone) return false;
  if (!pending_inputs_.IsEmpty() || finish_requested_) return true;
  return active_stroke_.NeedsUpdate();
}

void Canvas::Update(Uint64 now_ns) {
  if (active_input_ == ActiveInput::kNone) return;

  if (!pending_inputs_.IsEmpty()) {
    const absl::Status status = active_stroke_.EnqueueInputs(pending_inputs_, {});
    pending_inputs_.Clear();
    if (!status.ok()) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                   "EnqueueInputs failed: %s", status.ToString().c_str());
    }
  }

  const Uint64 delta_ns =
      now_ns >= stroke_start_ns_ ? now_ns - stroke_start_ns_ : 0;
  const ink::Duration32 now_time = NanosToDuration(delta_ns);
  if (finish_requested_) {
    active_stroke_.FinishInputs();
    for (int i = 0; i < 8 && active_stroke_.NeedsUpdate(); ++i) {
      const absl::Status status = active_stroke_.UpdateShape(now_time);
      if (!status.ok()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "UpdateShape failed: %s", status.ToString().c_str());
        break;
      }
    }
    finished_strokes_.push_back(active_stroke_.CopyToStroke());
    active_input_ = ActiveInput::kNone;
    finish_requested_ = false;
  } else if (active_stroke_.NeedsUpdate()) {
    const absl::Status status = active_stroke_.UpdateShape(now_time);
    if (!status.ok()) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "UpdateShape failed: %s",
                   status.ToString().c_str());
    }
  }
}

bool Canvas::Draw(const ink::AffineTransform& canvas_to_ndc) {
  for (const ink::Stroke& stroke : finished_strokes_) {
    const absl::Status status =
        renderer_.Draw(stroke, ink::AffineTransform::Identity(), canvas_to_ndc);
    if (!status.ok()) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                   "Draw(finished stroke) failed: %s", status.ToString().c_str());
      return false;
    }
  }
  if (active_input_ != ActiveInput::kNone) {
    const absl::Status status = renderer_.Draw(
        active_stroke_, ink::AffineTransform::Identity(), canvas_to_ndc);
    if (!status.ok()) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                   "Draw(active stroke) failed: %s", status.ToString().c_str());
      return false;
    }
  }
  return true;
}

void Canvas::Clear() {
  finished_strokes_.clear();
  if (active_input_ != ActiveInput::kNone) {
    active_stroke_.Clear();
    pending_inputs_.Clear();
    active_input_ = ActiveInput::kNone;
    finish_requested_ = false;
  }
}
