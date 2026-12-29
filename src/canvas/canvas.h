#pragma once

#include <SDL3/SDL.h>
#include <SDL3/SDL_opengles2.h>

#include <vector>

#include "ink/brush/brush.h"
#include "ink/geometry/affine_transform.h"
#include "ink/rendering/opengl/opengl_renderer.h"
#include "ink/strokes/in_progress_stroke.h"
#include "ink/strokes/input/stroke_input_batch.h"
#include "ink/strokes/stroke.h"
#include "ui/rect.h"

// Extracted stroke state + Ink rendering. Coordinates are stage-relative: SDL
// window logical coordinates are converted to framebuffer pixels and the stage
// origin (computed by the workbench) is subtracted.
class Canvas {
 public:
  Canvas(SDL_Window* window, ink::rendering::opengl::OpenGlRenderer& renderer);

  bool IsDrawing() const { return active_input_ != ActiveInput::kNone; }
  std::size_t finished_count() const { return finished_strokes_.size(); }

  // Stage rect in framebuffer pixels; pointer/canvas coords are relative to it.
  void SetStageRect(const Recti& stage_px) { stage_px_ = stage_px; }
  const Recti& stage_rect() const { return stage_px_; }

  void BeginMouseStroke(const ink::Brush& brush, float window_x, float window_y,
                        Uint64 timestamp_ns);
  void AddMousePoint(float window_x, float window_y, Uint64 timestamp_ns);
  void EndMouseStroke(float window_x, float window_y, Uint64 timestamp_ns);

  void BeginPenStroke(const ink::Brush& brush, float window_x, float window_y,
                      Uint64 timestamp_ns, float pressure);
  void AddPenPoint(float window_x, float window_y, Uint64 timestamp_ns,
                   float pressure);
  void EndPenStroke(float window_x, float window_y, Uint64 timestamp_ns,
                    float pressure);

  // True while the active stroke still wants UpdateShape() calls (queued
  // inputs, a pending finish, or time-dependent brush behavior), so the
  // application should produce another frame even without new input events.
  bool WantsAnimation() const;

  // Opt-in stroke-end prediction: while drawing, extrapolates the newest real
  // input forward by a short horizon (a fraction of a frame to ~1.5 frames)
  // and passes it to Ink as predicted inputs, so the rendered tip sits closer
  // to the physical pen under display latency. Predictions are replaced by
  // real samples on the next frame and discarded when the stroke ends.
  void SetPredictionEnabled(bool enabled) { prediction_enabled_ = enabled; }
  bool prediction_enabled() const { return prediction_enabled_; }

  // Android front-buffered wet-pad ownership: while true the pad draws the
  // active stroke preview. Update() defers Ink shape updates (inputs simply
  // accumulate) until the stroke finishes, and Draw() skips the active stroke.
  // At pen-up Update() enqueues all accumulated inputs and finishes the stroke
  // so the committed geometry is drawn in the main window instead.
  void SetPadOwned(bool owned) { pad_owned_ = owned; }
  bool pad_owned() const { return pad_owned_; }

  // Draws a tiny throwaway stroke so Ink's GL pipeline resources are created
  // before the first real stroke (caller clears the frame afterwards).
  void Prewarm(const ink::Brush& brush);

  // Feeds queued inputs to Ink, advances the active stroke and finishes it
  // when its end sample has arrived.
  void Update(Uint64 now_ns);
  // Draws finished strokes and the active stroke. Returns false on a renderer
  // error (caller stops the loop).
  bool Draw(const ink::AffineTransform& canvas_to_ndc);
  void Clear();

 private:
  enum class ActiveInput { kNone, kMouse, kPen };

  ink::Point WindowToCanvas(float window_x, float window_y) const;
  ink::StrokeInput MakeMouseInput(float window_x, float window_y,
                                  ink::Duration32 elapsed_time) const;
  ink::StrokeInput MakePenInput(float window_x, float window_y,
                                ink::Duration32 elapsed_time,
                                float pressure) const;
  void AppendInput(ink::StrokeInputBatch& batch,
                   const ink::StrokeInput& input);
  void BeginStroke(ActiveInput input, const ink::Brush& brush, float x, float y,
                   Uint64 timestamp_ns, float pressure);
  void AddPoint(ActiveInput input, float x, float y, Uint64 timestamp_ns,
                float pressure);
  void EndStrokeInput(ActiveInput input, float x, float y, Uint64 timestamp_ns,
                      float pressure);
  void RecordRealSample(float x, float y, Uint64 timestamp_ns, float pressure);
  void AppendPrediction(ink::StrokeInputBatch& predicted) const;

  SDL_Window* window_ = nullptr;
  ink::rendering::opengl::OpenGlRenderer& renderer_;
  Recti stage_px_;

  std::vector<ink::Stroke> finished_strokes_;
  ink::InProgressStroke active_stroke_;
  ink::StrokeInputBatch pending_inputs_;
  Uint64 stroke_start_ns_ = 0;
  ActiveInput active_input_ = ActiveInput::kNone;
  bool finish_requested_ = false;
  bool pad_owned_ = false;

  // Predictor state (stage-relative pixels, seconds since stroke start).
  bool prediction_enabled_ = false;
  ink::Point last_sample_pos_{};
  float last_sample_time_s_ = 0.0f;
  float last_sample_pressure_ = 0.5f;
  float velocity_x_ = 0.0f;  // px/s, smoothed
  float velocity_y_ = 0.0f;
};
