#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <SDL3/SDL_opengles2.h>

#include <optional>
#include <vector>

#include "ink/brush/brush.h"
#include "ink/brush/stock_brushes.h"
#include "ink/color/color.h"
#include "ink/geometry/affine_transform.h"
#include "ink/rendering/opengl/opengl_renderer.h"
#include "ink/strokes/in_progress_stroke.h"
#include "ink/strokes/input/stroke_input.h"
#include "ink/strokes/input/stroke_input_batch.h"
#include "ink/strokes/stroke.h"
#include "ink/types/duration.h"

namespace {

// The handful of GL functions we call ourselves. Each one is resolved at
// runtime through SDL_GL_GetProcAddress, so we never link against a GL library.
struct GlApi {
  PFNGLGETSTRINGPROC GetString = nullptr;
  PFNGLCLEARCOLORPROC ClearColor = nullptr;
  PFNGLCLEARPROC Clear = nullptr;
  PFNGLVIEWPORTPROC Viewport = nullptr;
  PFNGLGETERRORPROC GetError = nullptr;
};

// Ink's renderer asks for GL entry points through a callback shaped like this:
//   void* (*)(const char* name)
void* LoadGlProc(const char* name) {
  return reinterpret_cast<void*>(SDL_GL_GetProcAddress(name));
}

template <typename Fn>
bool LoadGlFn(const char* name, Fn* out) {
  *out = reinterpret_cast<Fn>(LoadGlProc(name));
  if (*out == nullptr) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Could not load GL function: %s", name);
    return false;
  }
  return true;
}

bool LoadGlApi(GlApi& gl) {
  return LoadGlFn("glGetString", &gl.GetString) &&
         LoadGlFn("glClearColor", &gl.ClearColor) &&
         LoadGlFn("glClear", &gl.Clear) &&
         LoadGlFn("glViewport", &gl.Viewport) &&
         LoadGlFn("glGetError", &gl.GetError);
}

const char* GlString(const GlApi& gl, GLenum name) {
  const GLubyte* value = gl.GetString(name);
  return value != nullptr ? reinterpret_cast<const char*>(value) : "(null)";
}

void RequestCommonAttributes() {
  SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
  SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
}

void RequestEs30Attributes() {
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
}

void RequestDesktopGl43Attributes() {
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
}

struct GlContext {
  SDL_Window* window = nullptr;
  SDL_GLContext context = nullptr;
  const char* kind = "";
};

// Creates a window with an OpenGL context. OpenGL ES 3.0 is tried first;
// on desktop, if the driver cannot provide it, we fall back to desktop GL 4.3.
GlContext CreateGlContext() {
  constexpr SDL_WindowFlags kWindowFlags = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE;
  RequestCommonAttributes();

  RequestEs30Attributes();
  SDL_Window* window = SDL_CreateWindow("Handwritten Notes", 1280, 720, kWindowFlags);
  if (window != nullptr) {
    SDL_GLContext context = SDL_GL_CreateContext(window);
    if (context != nullptr) {
      return {window, context, "OpenGL ES 3.0"};
    }
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "OpenGL ES 3.0 context failed: %s", SDL_GetError());
    SDL_DestroyWindow(window);
  } else {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, 
      "Window creation (ES attributes) failed: %s", SDL_GetError());
  }

  RequestDesktopGl43Attributes();
  window = SDL_CreateWindow("Handwritten Notes", 1280, 720, kWindowFlags);
  if (window == nullptr) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_CreateWindow failed: %s",
                 SDL_GetError());
    return {};
  }
  SDL_GLContext context = SDL_GL_CreateContext(window);
  if (context == nullptr) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "Desktop OpenGL 4.3 context failed: %s", SDL_GetError());
    SDL_DestroyWindow(window);
    return {};
  }
  return {window, context, "Desktop OpenGL 4.3 core (fallback)"};
}

// Maps canvas pixel coordinates (top-left origin, Y down) to OpenGL NDC
// ([-1, 1] on both axes, (-1, 1) at top-left, Y up):
//   x_ndc = (2/ width)*x - 1
//   y_ndc = 1 - (2/ height)*y
ink::AffineTransform CanvasToNdc(int width, int height) {
  const float sx = width > 0 ? 2.0f / static_cast<float>(width) : 0.0f;
  const float sy = height > 0 ? -2.0f / static_cast<float>(height) : 0.0f;
  // AffineTransform(m00, m10, m20, m01, m11, m21):
  //   x' = m00 * x + m01 * y + m20
  //   y' = m10 * x + m11 * y + m21
  return ink::AffineTransform(sx, 0.0f, -1.0f, 0.0f, sy, 1.0f);
}

// Converts SDL window coordinates (logical points) to framebuffer pixels,
// which are our canvas coordinates.
ink::Point WindowToCanvas(SDL_Window* window, float window_x, float window_y) {
  int window_width = 0;
  int window_height = 0;
  int pixel_width = 0;
  int pixel_height = 0;
  SDL_GetWindowSize(window, &window_width, &window_height);
  SDL_GetWindowSizeInPixels(window, &pixel_width, &pixel_height);
  const float sx =
      window_width > 0 ? static_cast<float>(pixel_width) / window_width : 1.0f;
  const float sy = window_height > 0
                       ? static_cast<float>(pixel_height) / window_height
                       : 1.0f;
  return {window_x * sx, window_y * sy};
}

// Nanoseconds on SDL's monotonic clock -> Ink's stroke-relative duration.
ink::Duration32 NanosToDuration(Uint64 nanoseconds) {
  return ink::Duration32::Seconds(
      static_cast<float>(static_cast<double>(nanoseconds) / 1e9));
}

// One mouse/touch sample. A mouse has no real pressure, so we report a constant
// 0.5 so the pressure-sensitive pen has a sensible width. Every input of a
// stroke must agree on tool type and on which optional attributes exist.
ink::StrokeInput MakeMouseInput(SDL_Window* window, float window_x,
                                float window_y,
                                ink::Duration32 elapsed_time) {
  ink::StrokeInput input;
  input.tool_type = ink::StrokeInput::ToolType::kMouse;
  input.position = WindowToCanvas(window, window_x, window_y);
  input.elapsed_time = elapsed_time;
  input.pressure = 0.5f;
  return input;
}

// Which input device owns the stroke currently being drawn.
enum class ActiveInput { kNone, kMouse, kPen };

// Clamps pen pressure to Ink's valid [0, 1] range (and maps NaN to 0).
float ClampPressure(float pressure) {
  if (!(pressure >= 0.0f)) {
    return 0.0f;  // Also catches NaN.
  }
  if (pressure > 1.0f) {
    return 1.0f;
  }
  return pressure;
}

// One stylus sample: stylus tool type with real pen pressure, which Ink's
// pressure-sensitive brush turns into variable stroke width.
ink::StrokeInput MakePenInput(SDL_Window* window, float window_x,
                              float window_y, ink::Duration32 elapsed_time,
                              float pressure) {
  ink::StrokeInput input;
  input.tool_type = ink::StrokeInput::ToolType::kStylus;
  input.position = WindowToCanvas(window, window_x, window_y);
  input.elapsed_time = elapsed_time;
  input.pressure = ClampPressure(pressure);
  return input;
}

// Appends `input` to `batch`, skipping it when it repeats the previous queued
// sample's position and time. SDL commonly delivers a mouse-move and the
// button release with identical coordinates and timestamps, and Ink rejects
// duplicate position+time pairs, so we filter them before validation.
void AppendInput(ink::StrokeInputBatch& batch, const ink::StrokeInput& input) {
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

}  // namespace

int main(int argc, char* argv[]) {
  (void)argc;
  (void)argv;

  // Pen input is handled natively below (SDL_EVENT_PEN_*), including pressure.
  // Without this, SDL would also synthesize touch/mouse events for the pen,
  // which would draw a second, pressure-less stroke. Finger touch → mouse
  // synthesis (SDL_HINT_TOUCH_MOUSE_EVENTS) stays enabled by default.
  SDL_SetHint(SDL_HINT_PEN_MOUSE_EVENTS, "0");
  SDL_SetHint(SDL_HINT_PEN_TOUCH_EVENTS, "0");


  if (!SDL_Init(SDL_INIT_VIDEO)) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_Init failed: %s",
                 SDL_GetError());
    return 1;
  }

  GlContext glc = CreateGlContext();
  if (glc.context == nullptr) {
    SDL_Quit();
    return 1;
  }
  SDL_Log("Context: %s", glc.kind);

  GlApi gl;
  if (!LoadGlApi(gl)) {
    SDL_GL_DestroyContext(glc.context);
    SDL_DestroyWindow(glc.window);
    SDL_Quit();
    return 1;
  }

  SDL_Log("GL_VENDOR:                   %s", GlString(gl, GL_VENDOR));
  SDL_Log("GL_RENDERER:                 %s", GlString(gl, GL_RENDERER));
  SDL_Log("GL_VERSION:                  %s", GlString(gl, GL_VERSION));
  SDL_Log("GL_SHADING_LANGUAGE_VERSION: %s",
          GlString(gl, GL_SHADING_LANGUAGE_VERSION));

  int stencil_bits = 0;
  SDL_GL_GetAttribute(SDL_GL_STENCIL_SIZE, &stencil_bits);
  SDL_Log("Stencil bits: %d", stencil_bits);

  using ink::rendering::opengl::OpenGlRenderer;
  OpenGlRenderer::Options ink_options = OpenGlRenderer::DefaultOptions();
  ink_options.get_proc_address = &LoadGlProc;

  absl::StatusOr<OpenGlRenderer> renderer =
      OpenGlRenderer::Create(/*texture_store=*/nullptr, ink_options);
  if (!renderer.ok()) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "OpenGlRenderer::Create failed: %s",
                 renderer.status().ToString().c_str());
    SDL_GL_DestroyContext(glc.context);
    SDL_DestroyWindow(glc.window);
    SDL_Quit();
    return 1;
  }

  const std::optional<int> samples = renderer->GetSampleCount();
  if (samples.has_value()) {
    SDL_Log("Ink renderer created (MSAA samples: %d)", *samples);
  } else {
    SDL_Log("Ink renderer created (shader-based anti-aliasing)");
  }

  // One brush is reused for every stroke drawn with the mouse.
  absl::StatusOr<ink::Brush> brush_or = ink::Brush::Create(
      ink::stock_brushes::PressurePen(), ink::Color::Black(),
      /*size=*/28.0f, /*epsilon=*/0.25f);
  if (!brush_or.ok()) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Brush::Create failed: %s",
                 brush_or.status().ToString().c_str());
    renderer->Destroy();
    SDL_GL_DestroyContext(glc.context);
    SDL_DestroyWindow(glc.window);
    SDL_Quit();
    return 1;
  }
  const ink::Brush brush = *brush_or;
  SDL_Log("Controls: drag with mouse, finger, or pen to draw; C clears; Esc quits.");

  if (!SDL_GL_SetSwapInterval(1)) {
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "Warning: vsync unavailable: %s", SDL_GetError());
  }

  // Warm paper color for the page background.
  constexpr float kPaperR = 0.96f;
  constexpr float kPaperG = 0.94f;
  constexpr float kPaperB = 0.90f;

  std::vector<ink::Stroke> finished_strokes;  // Canvas pixel coordinates.
  ink::InProgressStroke active_stroke;        // Stroke currently being drawn.
  ink::StrokeInputBatch pending_inputs;       // Not yet handed to Ink.
  Uint64 stroke_start_ns = 0;
  ActiveInput active_input = ActiveInput::kNone;
  bool finish_requested = false;
  float pen_pressure = 0.5f;  // Latest SDL_PEN_AXIS_PRESSURE value.

  bool running = true;
  while (running) {
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
      if (event.type == SDL_EVENT_QUIT) {
        running = false;
      } else if (event.type == SDL_EVENT_KEY_DOWN &&
                 event.key.key == SDLK_ESCAPE) {
        running = false;
      } else if (event.type == SDL_EVENT_KEY_DOWN &&
                 event.key.key == SDLK_C) {
        finished_strokes.clear();
        if (active_input != ActiveInput::kNone) {
          active_stroke.Clear();
          pending_inputs.Clear();
          active_input = ActiveInput::kNone;
          finish_requested = false;
        }
      } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                 event.button.button == SDL_BUTTON_LEFT &&
                 active_input == ActiveInput::kNone) {
        // Desktop mouse, and SDL's synthetic mouse events from single-finger
        // touch on Android: pressure-less input at a fixed medium pressure.
        stroke_start_ns = event.button.timestamp;
        active_stroke.Start(brush);
        pending_inputs.Clear();
        active_input = ActiveInput::kMouse;
        finish_requested = false;
        AppendInput(pending_inputs,
                    MakeMouseInput(glc.window, event.button.x, event.button.y,
                                   ink::Duration32::Zero()));
      } else if (event.type == SDL_EVENT_MOUSE_MOTION &&
                 active_input == ActiveInput::kMouse) {
        const Uint64 delta_ns = event.motion.timestamp - stroke_start_ns;
        AppendInput(pending_inputs,
                    MakeMouseInput(glc.window, event.motion.x, event.motion.y,
                                   NanosToDuration(delta_ns)));
      } else if (event.type == SDL_EVENT_MOUSE_BUTTON_UP &&
                 event.button.button == SDL_BUTTON_LEFT &&
                 active_input == ActiveInput::kMouse) {
        const Uint64 delta_ns = event.button.timestamp - stroke_start_ns;
        AppendInput(pending_inputs,
                    MakeMouseInput(glc.window, event.button.x,
                                   event.button.y, NanosToDuration(delta_ns)));
        finish_requested = true;
      } else if (event.type == SDL_EVENT_PEN_AXIS &&
                 event.paxis.axis == SDL_PEN_AXIS_PRESSURE) {
        // Pressure arrives as its own axis event, separate from position.
        pen_pressure = ClampPressure(event.paxis.value);
      } else if (event.type == SDL_EVENT_PEN_DOWN &&
                 active_input == ActiveInput::kNone) {
        stroke_start_ns = event.ptouch.timestamp;
        active_stroke.Start(brush);
        pending_inputs.Clear();
        active_input = ActiveInput::kPen;
        finish_requested = false;
        AppendInput(pending_inputs,
                    MakePenInput(glc.window, event.ptouch.x, event.ptouch.y,
                                 ink::Duration32::Zero(), pen_pressure));
      } else if (event.type == SDL_EVENT_PEN_MOTION &&
                 active_input == ActiveInput::kPen) {
        const Uint64 delta_ns = event.pmotion.timestamp - stroke_start_ns;
        AppendInput(pending_inputs,
                    MakePenInput(glc.window, event.pmotion.x, event.pmotion.y,
                                 NanosToDuration(delta_ns), pen_pressure));
      } else if (event.type == SDL_EVENT_PEN_UP &&
                 active_input == ActiveInput::kPen) {
        const Uint64 delta_ns = event.ptouch.timestamp - stroke_start_ns;
        AppendInput(pending_inputs,
                    MakePenInput(glc.window, event.ptouch.x, event.ptouch.y,
                                 NanosToDuration(delta_ns), pen_pressure));
        finish_requested = true;
      }
    }

    // Feed new inputs to Ink and update the active stroke's geometry.
    if (active_input != ActiveInput::kNone) {
      if (!pending_inputs.IsEmpty()) {
        const absl::Status status = active_stroke.EnqueueInputs(pending_inputs, {});
        pending_inputs.Clear();
        if (!status.ok()) {
          SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                       "EnqueueInputs failed: %s", status.ToString().c_str());
        }
      }

      const ink::Duration32 now_time = NanosToDuration(SDL_GetTicksNS() - stroke_start_ns);
      if (finish_requested) {
        active_stroke.FinishInputs();
        for (int i = 0; i < 8 && active_stroke.NeedsUpdate(); ++i) {
          const absl::Status status = active_stroke.UpdateShape(now_time);
          if (!status.ok()) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "UpdateShape failed: %s",
                         status.ToString().c_str());
            break;
          }
        }
        finished_strokes.push_back(active_stroke.CopyToStroke());
        active_input = ActiveInput::kNone;
        finish_requested = false;
      } else if (active_stroke.NeedsUpdate()) {
        const absl::Status status = active_stroke.UpdateShape(now_time);
        if (!status.ok()) {
          SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                       "UpdateShape failed: %s", status.ToString().c_str());
        }
      }
    }

    int width = 0;
    int height = 0;
    SDL_GetWindowSizeInPixels(glc.window, &width, &height);
    gl.Viewport(0, 0, width, height);
    gl.ClearColor(kPaperR, kPaperG, kPaperB, 1.0f);
    gl.Clear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

    // Stroke inputs are already in canvas pixel coordinates, so
    // stroke -> canvas is the identity; canvas -> NDC depends on the viewport.
    const ink::AffineTransform canvas_to_ndc = CanvasToNdc(width, height);
    bool draw_ok = true;
    for (const ink::Stroke& stroke : finished_strokes) {
      const absl::Status status = renderer->Draw(stroke, ink::AffineTransform::Identity(), canvas_to_ndc);
      if (!status.ok()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Draw(finished stroke) failed: %s",
                     status.ToString().c_str());
        draw_ok = false;
        break;
      }
    }
    if (draw_ok && active_input != ActiveInput::kNone) {
      const absl::Status status = renderer->Draw(
          active_stroke, ink::AffineTransform::Identity(), canvas_to_ndc);
      if (!status.ok()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Draw(active stroke) failed: %s",
                     status.ToString().c_str());
        draw_ok = false;
      }
    }

    GLenum error = gl.GetError();
    if (error != GL_NO_ERROR) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "OpenGL error: 0x%04X",
                   error);
    }

    if (!draw_ok) {
      running = false;
    }
    SDL_GL_SwapWindow(glc.window);
  }

  SDL_Log("Exiting cleanly.");
  renderer->Destroy();
  SDL_GL_DestroyContext(glc.context);
  SDL_DestroyWindow(glc.window);
  SDL_Quit();
  return 0;
}