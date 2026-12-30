#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <SDL3/SDL_opengles2.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "app/pen_service.h"
#include "canvas/canvas.h"
#include "ink/geometry/affine_transform.h"
#include "ink/rendering/opengl/opengl_renderer.h"
#include "plugin/plugin_host.h"
#include "ui/ui_host.h"
#include "ui/workbench.h"

#ifdef __ANDROID__
#include "platform/android_pen_input.h"
#include "platform/android_wet_pad.h"
#endif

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
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Could not load GL function: %s",
                 name);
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

struct GlContext {
  SDL_Window* window = nullptr;
  SDL_GLContext context = nullptr;
  const char* kind = "";
};

// Desktop targets OpenGL 4.3 core only; Android targets GLES 3.2 (RmlUi's GL3
// renderer compiles its shaders as `#version 320 es` on Android).
GlContext CreateGlContext() {
  constexpr SDL_WindowFlags kWindowFlags =
      SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
  SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
  SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

#ifdef __ANDROID__
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
  constexpr const char* kKind = "OpenGL ES 3.2";
#else
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
  constexpr const char* kKind = "Desktop OpenGL 4.3 core";
#endif

  SDL_Window* window =
      SDL_CreateWindow("Handwritten Notes", 1280, 720, kWindowFlags);
  if (window == nullptr) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_CreateWindow failed: %s",
                 SDL_GetError());
    return {};
  }
  SDL_GLContext context = SDL_GL_CreateContext(window);
  if (context == nullptr) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "%s context failed: %s", kKind,
                 SDL_GetError());
    SDL_DestroyWindow(window);
    return {};
  }
  return {window, context, kKind};
}

// Maps canvas pixel coordinates (top-left origin, Y down) to OpenGL NDC
// ([-1, 1] on both axes, (-1, 1) at top-left, Y up):
//   x_ndc = (2 / width) * x - 1
//   y_ndc = 1 - (2 / height) * y
ink::AffineTransform CanvasToNdc(int width, int height) {
  const float sx = width > 0 ? 2.0f / static_cast<float>(width) : 0.0f;
  const float sy = height > 0 ? -2.0f / static_cast<float>(height) : 0.0f;
  return ink::AffineTransform(sx, 0.0f, -1.0f, 0.0f, sy, 1.0f);
}

// Clamps pen pressure to Ink's valid [0, 1] range (and maps NaN to 0).
float ClampPressure(float pressure) {
  if (!(pressure >= 0.0f)) return 0.0f;
  if (pressure > 1.0f) return 1.0f;
  return pressure;
}

struct Options {
  std::vector<std::filesystem::path> plugin_dirs;
  std::vector<std::pair<std::string, std::string>> providers;
  bool reset_layout = false;
  bool perf_log = false;
  // 1 = vsync-locked present (default), 0 = present as soon as drawn. Exposed
  // for on-device latency A/B measurements.
  int swap_interval = 1;
  // 0 = Ink shader-based anti-aliasing (default), or an MSAA sample count
  // (1 disables anti-aliasing, 2/4 enable hardware MSAA).
  int msaa = 0;
  // Opt-in stroke-end prediction (off until tuned on physical stylus hardware).
  bool predict = false;
#ifdef __ANDROID__
  // Front-buffered wet-ink overlay for Android stylus strokes (default on
  // when the device/driver supports EGL_KHR_mutable_render_buffer).
  bool wet_pad = true;
#else
  bool wet_pad = false;
#endif
  // A/B option: request unbuffered stylus dispatch for every canvas stylus
  // stroke even when the wet pad is not active. The pad enables it itself
  // while it owns a stroke.
  bool unbuffered_pen = false;
};

bool ParseArgs(int argc, char** argv, Options& out) {
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--plugin" && i + 1 < argc) {
      out.plugin_dirs.emplace_back(argv[++i]);
    } else if (arg == "--provider" && i + 1 < argc) {
      const std::string spec = argv[++i];
      const size_t eq = spec.find('=');
      if (eq == std::string::npos || eq == 0 || eq + 1 >= spec.size()) {
        std::fprintf(stderr,
                     "--provider expects <panel_id>=<plugin_id>, got '%s'\n",
                     spec.c_str());
        return false;
      }
      out.providers.emplace_back(spec.substr(0, eq), spec.substr(eq + 1));
    } else if (arg == "--reset-layout") {
      out.reset_layout = true;
    } else if (arg == "--perf-log") {
      out.perf_log = true;
    } else if (arg == "--swap-interval" && i + 1 < argc) {
      const std::string value = argv[++i];
      if (value != "0" && value != "1") {
        std::fprintf(stderr, "--swap-interval expects 0 or 1, got '%s'\n",
                     value.c_str());
        return false;
      }
      out.swap_interval = value == "1" ? 1 : 0;
    } else if (arg == "--msaa" && i + 1 < argc) {
      const int value = std::atoi(argv[++i]);
      if (value < 0 || value > 8) {
        std::fprintf(stderr, "--msaa expects 0..8, got '%s'\n", argv[i]);
        return false;
      }
      out.msaa = value;
    } else if (arg == "--predict") {
      out.predict = true;
    } else if (arg == "--wet-pad") {
      out.wet_pad = true;
    } else if (arg == "--no-wet-pad") {
      out.wet_pad = false;
    } else if (arg == "--unbuffered-pen") {
      out.unbuffered_pen = true;
    } else {
      std::fprintf(stderr, "Unknown argument: %s\n", arg.c_str());
    }
  }
  return true;
}

// --- latency instrumentation (--perf-log) ---------------------------------
//
// All timestamps come from SDL_GetTicksNS(), the same clock SDL stamps input
// events with (event.common.timestamp), so the gaps below are directly
// comparable:
//   pen_wait       event timestamp -> our loop consumes it (queueing / how
//                  long the loop was blocked in swap or draw work)
//   present        poll done -> SDL_GL_SwapWindow returned (app-side present)
//   input_latency  oldest pointer/pen event of the frame -> swap returned

double NsToMs(Uint64 ns) { return static_cast<double>(ns) / 1e6; }

double Percentile(std::vector<double> values, double fraction) {
  if (values.empty()) return 0.0;
  const size_t idx =
      static_cast<size_t>(fraction * static_cast<double>(values.size() - 1));
  std::nth_element(values.begin(), values.begin() + idx, values.end());
  return values[idx];
}

struct FramePerf {
  double update_ms = 0.0;
  double render_ms = 0.0;
  double canvas_ms = 0.0;
  double composite_ms = 0.0;
  double swap_ms = 0.0;
  int strokes = 0;
  double poll_ms = 0.0;
  double present_ms = 0.0;         // poll done -> swap returned
  double input_latency_ms = -1.0;  // < 0: no pointer/pen input this frame
  double pen_wait_ms = 0.0;        // max pen wait this frame (0 = no pen event)
  int pen_events = 0;
};

bool IsPenEvent(Uint32 type) {
  return type == SDL_EVENT_PEN_DOWN || type == SDL_EVENT_PEN_UP ||
         type == SDL_EVENT_PEN_MOTION || type == SDL_EVENT_PEN_AXIS;
}

bool IsPointerEvent(Uint32 type) {
  return IsPenEvent(type) || type == SDL_EVENT_MOUSE_MOTION ||
         type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
         type == SDL_EVENT_MOUSE_BUTTON_UP || type == SDL_EVENT_FINGER_DOWN ||
         type == SDL_EVENT_FINGER_MOTION || type == SDL_EVENT_FINGER_UP;
}

// Rolling latency window. Reports every 120 rendered frames, or after 3 s when
// frames are sparse (on-demand rendering while idle), and resets.
class PerfWindow {
 public:
  static constexpr int kReportFrames = 120;
  static constexpr Uint64 kReportIntervalNs = 3'000'000'000ULL;

  void Reset(Uint64 now_ns, const PluginHost& plugins,
             const Workbench& workbench) {
    frames_ = 0;
    idle_waits_ = 0;
    pen_events_ = 0;
    start_ns_ = now_ns;
    sum_update_ = max_update_ = 0.0;
    sum_render_ = max_render_ = 0.0;
    sum_canvas_ = max_canvas_ = 0.0;
    sum_composite_ = max_composite_ = 0.0;
    strokes_ = 0;
    sum_swap_ = max_swap_ = 0.0;
    sum_poll_ = max_poll_ = 0.0;
    sum_present_ = max_present_ = 0.0;
    swap_ms_.clear();
    pen_wait_ms_.clear();
    input_latency_ms_.clear();
    last_lua_calls_ = plugins.lua_calls();
    last_lua_ms_ = plugins.lua_time_ms();
    last_presenter_runs_ = workbench.presenter_runs();
    last_measures_ = workbench.measures();
    last_docs_loaded_ = workbench.documents_loaded();
  }

  int frames() const { return frames_; }
  void AddIdleWait() { ++idle_waits_; }

  void Add(const FramePerf& f) {
    ++frames_;
    sum_update_ += f.update_ms;
    max_update_ = std::max(max_update_, f.update_ms);
    sum_render_ += f.render_ms;
    max_render_ = std::max(max_render_, f.render_ms);
    sum_canvas_ += f.canvas_ms;
    max_canvas_ = std::max(max_canvas_, f.canvas_ms);
    sum_composite_ += f.composite_ms;
    max_composite_ = std::max(max_composite_, f.composite_ms);
    strokes_ = f.strokes;
    sum_swap_ += f.swap_ms;
    max_swap_ = std::max(max_swap_, f.swap_ms);
    sum_poll_ += f.poll_ms;
    max_poll_ = std::max(max_poll_, f.poll_ms);
    sum_present_ += f.present_ms;
    max_present_ = std::max(max_present_, f.present_ms);
    swap_ms_.push_back(f.swap_ms);
    if (f.input_latency_ms >= 0.0) {
      input_latency_ms_.push_back(f.input_latency_ms);
    }
    if (f.pen_events > 0) {
      pen_events_ += f.pen_events;
      pen_wait_ms_.push_back(f.pen_wait_ms);
    }
  }

  // Logs and resets the window when due. Does nothing before the first frame.
  void MaybeReport(Uint64 now_ns, PluginHost& plugins,
                   const Workbench& workbench, const Recti& stage) {
    if (frames_ == 0) return;
    if (frames_ < kReportFrames && now_ns - start_ns_ < kReportIntervalNs) {
      return;
    }
    const double n = static_cast<double>(frames_);
    const std::uint64_t lua = plugins.lua_calls();
    const double lua_ms = plugins.lua_time_ms();
    const std::uint64_t presenter_runs = workbench.presenter_runs();
    const std::uint64_t measures = workbench.measures();
    const std::uint64_t docs = workbench.documents_loaded();
    SDL_Log(
        "perf: frames=%d span=%.2fs idle_waits=%d pen_events=%d | "
        "update=%.2f/%.2fms render=%.2f/%.2fms canvas=%.2f/%.2fms "
        "composite=%.2f/%.2fms poll=%.2f/%.2fms swap=%.2f/%.2fms | "
        "present=%.2f/%.2fms input_latency=%.2f/%.2fms pen_wait=%.2f/%.2fms "
        "(p50/p95) | "
        "lua_calls=+%llu(total %llu, +%.3fms) presenter_runs=+%llu "
        "measures=+%llu documents_loaded=+%llu(total %llu) stage=%dx%d "
        "strokes=%d",
        frames_, NsToMs(now_ns - start_ns_) / 1000.0, idle_waits_, pen_events_,
        sum_update_ / n, max_update_, sum_render_ / n, max_render_,
        sum_canvas_ / n, max_canvas_, sum_composite_ / n, max_composite_,
        sum_poll_ / n, max_poll_, sum_swap_ / n, max_swap_, sum_present_ / n,
        max_present_, Percentile(input_latency_ms_, 0.50),
        Percentile(input_latency_ms_, 0.95), Percentile(pen_wait_ms_, 0.50),
        Percentile(pen_wait_ms_, 0.95),
        static_cast<unsigned long long>(lua - last_lua_calls_),
        static_cast<unsigned long long>(lua), lua_ms - last_lua_ms_,
        static_cast<unsigned long long>(presenter_runs - last_presenter_runs_),
        static_cast<unsigned long long>(measures - last_measures_),
        static_cast<unsigned long long>(docs - last_docs_loaded_),
        static_cast<unsigned long long>(docs), stage.w, stage.h, strokes_);
    Reset(now_ns, plugins, workbench);
  }

 private:
  int frames_ = 0;
  int idle_waits_ = 0;
  int pen_events_ = 0;
  Uint64 start_ns_ = 0;
  double sum_update_ = 0.0, max_update_ = 0.0;
  double sum_render_ = 0.0, max_render_ = 0.0;
  double sum_canvas_ = 0.0, max_canvas_ = 0.0;
  double sum_composite_ = 0.0, max_composite_ = 0.0;
  int strokes_ = 0;
  double sum_swap_ = 0.0, max_swap_ = 0.0;
  double sum_poll_ = 0.0, max_poll_ = 0.0;
  double sum_present_ = 0.0, max_present_ = 0.0;
  std::vector<double> swap_ms_;
  std::vector<double> pen_wait_ms_;
  std::vector<double> input_latency_ms_;
  std::uint64_t last_lua_calls_ = 0;
  double last_lua_ms_ = 0.0;
  std::uint64_t last_presenter_runs_ = 0;
  std::uint64_t last_measures_ = 0;
  std::uint64_t last_docs_loaded_ = 0;
};

}  // namespace

int main(int argc, char* argv[]) {
  Options options;
  if (!ParseArgs(argc, argv, options)) return 2;

  // Pen input is handled natively below (SDL_EVENT_PEN_*), including pressure.
  // Without this, SDL would also synthesize touch/mouse events for the pen,
  // which would draw a second, pressure-less stroke. Finger touch -> mouse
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

  using ink::rendering::opengl::OpenGlRenderer;
  OpenGlRenderer::Options ink_options = OpenGlRenderer::DefaultOptions();
  ink_options.get_proc_address = &LoadGlProc;
  if (options.msaa > 0) ink_options.sample_count = options.msaa;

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

  if (!SDL_GL_SetSwapInterval(options.swap_interval)) {
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "Warning: swap interval %d unavailable: %s",
                options.swap_interval, SDL_GetError());
  } else {
    int actual = -1;
    SDL_GL_GetSwapInterval(&actual);
    SDL_Log("Swap interval: requested %d, actual %d", options.swap_interval,
            actual);
  }

  // Warm paper color for the page background.
  constexpr float kPaperR = 0.96f;
  constexpr float kPaperG = 0.94f;
  constexpr float kPaperB = 0.90f;

  int exit_code = 0;
  {
    // Construction order is load-bearing: PenService outlives the UI stack,
    // Workbench outlives PluginHost and both outlive UiHost.
    PenService pen;

    int pixel_w = 0;
    int pixel_h = 0;
    SDL_GetWindowSizeInPixels(glc.window, &pixel_w, &pixel_h);
    UiHost ui(glc.window, pixel_w, pixel_h);
    if (!ui.ok()) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                   "UI host failed to initialise");
      exit_code = 1;
    } else {
      Workbench workbench(ui, pen);
      workbench.LoadLayout(options.reset_layout);
      for (const auto& [panel_id, plugin_id] : options.providers) {
        workbench.SetProviderOverride(panel_id, plugin_id);
      }
      PluginHost plugins(workbench, ui);
      plugins.LoadBundled("core");
      for (const auto& dir : options.plugin_dirs) {
        plugins.LoadDir(dir);
      }
      workbench.ApplyProviderOverrides();
      workbench.SetScreen("editor");

      Canvas canvas(glc.window, *renderer);
      canvas.SetPredictionEnabled(options.predict);
      if (options.predict) {
        SDL_Log("Stroke-end prediction: on (experimental)");
      }
      // Warm Ink's GL pipeline with a throwaway stroke in a scratch viewport
      // so the first real stroke does not pay first-use setup cost. The first
      // presented frame clears this away.
      gl.Viewport(0, 0, 64, 64);
      canvas.Prewarm(pen.brush());

#ifdef __ANDROID__
      platform::android::WetPadInit();
      if (!options.wet_pad) {
        SDL_Log("Wet pad: off");
      } else if (options.msaa > 0) {
        SDL_Log("Wet pad: off (hardware MSAA uses the main renderer)");
      } else {
        SDL_Log("Wet pad: on (front-buffered overlay when available)");
      }
      if (options.unbuffered_pen) {
        SDL_Log("Unbuffered stylus dispatch: on for all canvas strokes");
      }
#endif

      SDL_Log(
          "Controls: draw with mouse/finger/pen; use panel chrome for "
          "placement; C clears; Esc closes menu/sheet or quits.");

      using Clock = std::chrono::steady_clock;
      auto ms_since = [](Clock::time_point a, Clock::time_point b) {
        return std::chrono::duration<double, std::milli>(b - a).count();
      };
      PerfWindow perf;
      perf.Reset(SDL_GetTicksNS(), plugins, workbench);

      constexpr Uint64 kNoDeadline = ~Uint64{0};
      float pen_pressure = 0.5f;  // Latest SDL_PEN_AXIS_PRESSURE value.
      bool pen_on_ui = false;
      bool running = true;

      // Event-driven scheduling: the loop sleeps in SDL_WaitEventTimeout when
      // nothing changed and only presents a frame on input, an active stroke
      // that still needs shape updates, or RmlUi's next animation deadline.
      bool ui_dirty = true;         // workbench.Update() + RmlUi update/render
      bool frame_dirty = true;      // at least one present is needed
      bool ui_layer_valid = false;  // cached UI layer matches current UI state
      Uint64 ui_deadline_ns = kNoDeadline;

#ifdef __ANDROID__
      // Wet-pad state shared by the event routing and the frame loop.
      enum class PadHandover : std::uint8_t {
        kNone,
        kAwaitingCover,  // pen-up held; pad is freezing and capturing underlay
        kReadyForFrame,  // cover result known; commit/swap the held stroke
      };
      bool pad_owned_stroke = false;  // pad is showing the active stroke
      PadHandover pad_handover = PadHandover::kNone;
      bool pad_handover_covered = false;
      bool pad_have_pending_up = false;
      platform::android::PenSample pad_pending_up{};
      platform::android::CoverOutcome pad_pending_outcome =
          platform::android::CoverOutcome::kNone;
      std::vector<platform::android::PenSample> pad_deferred_samples;
      bool unbuffered_on = false;
      Recti pad_stage{};
      const Uint32 wet_pad_event = platform::android::WetPadEventType();
      const auto set_unbuffered = [&](bool on) {
        if (unbuffered_on == on) return;
        unbuffered_on = on;
        platform::android::SetUnbufferedStylus(on);
      };
      const auto abort_wet_pad = [&]() {
        if (pad_have_pending_up) {
          canvas.EndPenStroke(pad_pending_up.x, pad_pending_up.y,
                              pad_pending_up.timestamp_ns,
                              pad_pending_up.pressure);
          pad_have_pending_up = false;
          frame_dirty = true;
        }
        // Always tell the pad to drop whatever it shows (it may still be
        // holding a just-committed stroke for a refresh after detach).
        platform::android::WetPadAbort();
        if (pad_owned_stroke || pad_handover != PadHandover::kNone) {
          pad_owned_stroke = false;
          pad_handover = PadHandover::kNone;
          pad_handover_covered = false;
          canvas.SetPadOwned(false);
          frame_dirty = true;
        }
        pad_deferred_samples.clear();
        pad_pending_outcome = platform::android::CoverOutcome::kNone;
        set_unbuffered(false);
      };
      const auto apply_cover_outcome =
          [&](platform::android::CoverOutcome outcome) {
            if (outcome == platform::android::CoverOutcome::kNone) return;
            if (pad_handover != PadHandover::kAwaitingCover) {
              if (pad_owned_stroke) pad_pending_outcome = outcome;
              return;
            }
            if (pad_have_pending_up) {
              canvas.EndPenStroke(pad_pending_up.x, pad_pending_up.y,
                                  pad_pending_up.timestamp_ns,
                                  pad_pending_up.pressure);
              pad_have_pending_up = false;
            }
            pad_handover_covered =
                outcome == platform::android::CoverOutcome::kReady;
            pad_handover = PadHandover::kReadyForFrame;
            pad_pending_outcome = platform::android::CoverOutcome::kNone;
            frame_dirty = true;
          };
#endif

      while (running) {
        FramePerf frame;
        Uint64 oldest_input_ts = 0;

#ifdef __ANDROID__
        const auto route_pen_sample =
            [&](const platform::android::PenSample& s) {
              using Phase = platform::android::PenPhase;
              switch (s.phase) {
                case Phase::kHoverEnter:
                case Phase::kHoverExit:
                  break;
                case Phase::kHoverMove:
                  ui.SendSyntheticMouse(s.x, s.y, SDL_EVENT_MOUSE_MOTION);
                  ui_dirty = true;
                  frame_dirty = true;
                  break;
                case Phase::kDown: {
                  pen_pressure = ClampPressure(s.pressure);
                  ui_dirty = true;
                  frame_dirty = true;
                  if (canvas.IsDrawing()) break;
                  ui.SetPointerTheme(false);
                  ui.SendSyntheticMouse(s.x, s.y, SDL_EVENT_MOUSE_MOTION);
                  const bool not_on_ui = ui.SendSyntheticMouse(
                      s.x, s.y, SDL_EVENT_MOUSE_BUTTON_DOWN);
                  if (!not_on_ui) {
                    pen_on_ui = true;
                    break;
                  }
                  pen_on_ui = false;
                  canvas.BeginPenStroke(pen.brush(), s.x, s.y, s.timestamp_ns,
                                        s.pressure);
                  if (options.wet_pad && options.msaa == 0 &&
                      wet_pad_event != 0 &&
                      pen.state().tip != PenTip::kHighlighter &&
                      !workbench.ChromeOverlapsStage()) {
                    int pad_pw = 0;
                    int pad_ph = 0;
                    SDL_GetWindowSizeInPixels(glc.window, &pad_pw, &pad_ph);
                    const Recti pad_rect = workbench.stage_rect_px();
                    if (platform::android::WetPadAttachStroke(
                            s.seq, pen.brush(), pad_rect, pad_pw, pad_ph)) {
                      pad_owned_stroke = true;
                      pad_handover = PadHandover::kNone;
                      pad_handover_covered = false;
                      pad_have_pending_up = false;
                      pad_stage = pad_rect;
                      canvas.SetPadOwned(true);
                    }
                  }
                  if (pad_owned_stroke || options.unbuffered_pen) {
                    set_unbuffered(true);
                  }
                  break;
                }
                case Phase::kMove:
                  pen_pressure = ClampPressure(s.pressure);
                  if (canvas.IsDrawing()) {
                    canvas.AddPenPoint(s.x, s.y, s.timestamp_ns, s.pressure);
                    if (pad_owned_stroke) {
                      if (platform::android::WetPadFailed()) {
                        // The pad could not show the stroke: fall back to
                        // drawing the active stroke in the main window on the
                        // next frame.
                        pad_owned_stroke = false;
                        pad_handover = PadHandover::kNone;
                        pad_handover_covered = false;
                        pad_have_pending_up = false;
                        pad_pending_outcome =
                            platform::android::CoverOutcome::kNone;
                        canvas.SetPadOwned(false);
                        frame_dirty = true;
                      }
                    } else {
                      frame_dirty = true;
                    }
                  } else if (pen_on_ui) {
                    ui.SendSyntheticMouse(s.x, s.y, SDL_EVENT_MOUSE_MOTION);
                    ui_dirty = true;
                    frame_dirty = true;
                  }
                  break;
                case Phase::kUp:
                case Phase::kCancel:
                  pen_pressure = ClampPressure(s.pressure);
                  if (canvas.IsDrawing()) {
                    if (pad_owned_stroke) {
                      if (platform::android::WetPadFailed()) {
                        canvas.EndPenStroke(s.x, s.y, s.timestamp_ns,
                                            s.pressure);
                        pad_owned_stroke = false;
                        pad_handover = PadHandover::kNone;
                        pad_handover_covered = false;
                        pad_have_pending_up = false;
                        pad_pending_outcome =
                            platform::android::CoverOutcome::kNone;
                        canvas.SetPadOwned(false);
                        frame_dirty = true;
                      } else {
                        // Hold the final sample until the pad has put an
                        // opaque canvas snapshot under its frozen ink. Until
                        // then the main loop must not commit or swap this
                        // stroke (Canvas::WantsAnimation() stays false while
                        // the pad owns an unfinished stroke).
                        pad_pending_up = s;
                        pad_have_pending_up = true;
                        pad_handover = PadHandover::kAwaitingCover;
                        pad_handover_covered = false;
                        if (pad_pending_outcome !=
                            platform::android::CoverOutcome::kNone) {
                          apply_cover_outcome(pad_pending_outcome);
                        }
                      }
                    } else {
                      canvas.EndPenStroke(s.x, s.y, s.timestamp_ns, s.pressure);
                      frame_dirty = true;
                    }
                    set_unbuffered(false);
                  } else if (pen_on_ui) {
                    ui.SendSyntheticMouse(s.x, s.y, SDL_EVENT_MOUSE_BUTTON_UP);
                    pen_on_ui = false;
                    ui_dirty = true;
                    frame_dirty = true;
                    set_unbuffered(false);
                  }
                  break;
              }
            };
#endif

        const auto consume = [&](SDL_Event& event) {
          const Uint64 consume_ns = SDL_GetTicksNS();
#ifdef __ANDROID__
          if (event.type == platform::android::PenEventType()) {
            platform::android::PenInputBatch batch;
            if (platform::android::DrainPenInput(&batch)) {
              for (const platform::android::PenSample& s : batch.samples) {
                if (s.timestamp_ns != 0) {
                  if (oldest_input_ts == 0 ||
                      s.timestamp_ns < oldest_input_ts) {
                    oldest_input_ts = s.timestamp_ns;
                  }
                  if (consume_ns >= s.timestamp_ns) {
                    ++frame.pen_events;
                    frame.pen_wait_ms = std::max(
                        frame.pen_wait_ms, NsToMs(consume_ns - s.timestamp_ns));
                  }
                }
                if (pad_handover != PadHandover::kNone) {
                  // A new stroke started while the previous stroke's cover is
                  // being applied / committed. Keep its samples in order and
                  // replay them once the pad is released.
                  pad_deferred_samples.push_back(s);
                } else {
                  route_pen_sample(s);
                }
              }
            }
            return;
          }
          if (wet_pad_event != 0 && event.type == wet_pad_event) {
            const platform::android::CoverOutcome outcome =
                platform::android::WetPadTakeCoverOutcome();
            if (outcome != platform::android::CoverOutcome::kNone) {
              apply_cover_outcome(outcome);
            }
            return;
          }
#endif
          if (IsPointerEvent(event.type)) {
            const Uint64 ts = event.common.timestamp;
            if (ts != 0 && consume_ns >= ts) {
              if (oldest_input_ts == 0 || ts < oldest_input_ts) {
                oldest_input_ts = ts;
              }
              if (IsPenEvent(event.type)) {
                ++frame.pen_events;
                frame.pen_wait_ms =
                    std::max(frame.pen_wait_ms, NsToMs(consume_ns - ts));
              }
            }
          }
          switch (event.type) {
            case SDL_EVENT_QUIT:
              running = false;
              break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
#ifdef __ANDROID__
              abort_wet_pad();
#endif
              ui.OnPixelSizeChanged(event.window.data1, event.window.data2);
              workbench.OnViewportChanged();
              ui_dirty = true;
              frame_dirty = true;
              ui_layer_valid = false;
              break;
            case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
#ifdef __ANDROID__
              abort_wet_pad();
#endif
              ui.ProcessEvent(event);  // RmlSDL updates the dp ratio
              workbench.OnViewportChanged();
              ui_dirty = true;
              frame_dirty = true;
              ui_layer_valid = false;
              break;
            case SDL_EVENT_WINDOW_SAFE_AREA_CHANGED:
#ifdef __ANDROID__
              abort_wet_pad();
#endif
              workbench.OnViewportChanged();
              ui_dirty = true;
              frame_dirty = true;
              break;
#ifdef __ANDROID__
            case SDL_EVENT_WILL_ENTER_BACKGROUND:
              abort_wet_pad();
              break;
#endif
            case SDL_EVENT_SYSTEM_THEME_CHANGED:
              ui.SetDarkTheme(SDL_GetSystemTheme() == SDL_SYSTEM_THEME_DARK);
              workbench.MarkDirty();
              ui_dirty = true;
              frame_dirty = true;
              break;
            case SDL_EVENT_KEY_DOWN:
              ui_dirty = true;
              frame_dirty = true;
              if (!ui.ProcessEvent(event))
                break;  // consumed by RmlUi/workbench
              if (event.key.key == SDLK_ESCAPE) {
                if (!workbench.HandleBack()) running = false;
              } else if (event.key.key == SDLK_C &&
                         !(event.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI))) {
#ifdef __ANDROID__
                abort_wet_pad();
#endif
                canvas.Clear();
              }
              break;
            case SDL_EVENT_KEY_UP:
            case SDL_EVENT_TEXT_INPUT:
            case SDL_EVENT_TEXT_EDITING:
              ui.ProcessEvent(event);
              ui_dirty = true;
              frame_dirty = true;
              break;
            case SDL_EVENT_MOUSE_MOTION:
              if (canvas.IsDrawing()) {
                // Track the drag so mouse/finger strokes follow the pointer.
                canvas.AddMousePoint(event.motion.x, event.motion.y,
                                     event.motion.timestamp);
                frame_dirty = true;
              } else {
                ui.SetPointerTheme(true);
                ui.ProcessEvent(event);
                ui_dirty = true;
                frame_dirty = true;
              }
              break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
              ui_dirty = true;
              frame_dirty = true;
              if (event.button.button != SDL_BUTTON_LEFT) {
                ui.ProcessEvent(event);
                break;
              }
              if (canvas.IsDrawing()) break;
              ui.SetPointerTheme(true);
              ui.SendSyntheticMouse(event.button.x, event.button.y,
                                    SDL_EVENT_MOUSE_MOTION);
              if (!ui.ProcessEvent(event)) break;  // UI/chrome owns the press
              canvas.BeginMouseStroke(pen.brush(), event.button.x,
                                      event.button.y, event.button.timestamp);
              SDL_CaptureMouse(true);
              break;
            case SDL_EVENT_MOUSE_BUTTON_UP:
              if (canvas.IsDrawing()) {
                canvas.EndMouseStroke(event.button.x, event.button.y,
                                      event.button.timestamp);
                SDL_CaptureMouse(false);
                frame_dirty = true;
              } else {
                ui.ProcessEvent(event);
                ui_dirty = true;
                frame_dirty = true;
              }
              break;
            case SDL_EVENT_MOUSE_WHEEL:
              ui.ProcessEvent(event);
              ui_dirty = true;
              frame_dirty = true;
              break;
            case SDL_EVENT_PEN_AXIS:
              if (event.paxis.axis == SDL_PEN_AXIS_PRESSURE) {
                pen_pressure = ClampPressure(event.paxis.value);
              }
              if (canvas.IsDrawing()) frame_dirty = true;
              break;
            case SDL_EVENT_PEN_DOWN: {
              ui_dirty = true;
              frame_dirty = true;
              if (canvas.IsDrawing()) break;
              ui.SetPointerTheme(false);
              ui.SendSyntheticMouse(event.ptouch.x, event.ptouch.y,
                                    SDL_EVENT_MOUSE_MOTION);
              const bool not_on_ui = ui.SendSyntheticMouse(
                  event.ptouch.x, event.ptouch.y, SDL_EVENT_MOUSE_BUTTON_DOWN);
              if (!not_on_ui) {
                pen_on_ui = true;
                break;
              }
              pen_on_ui = false;
              canvas.BeginPenStroke(pen.brush(), event.ptouch.x, event.ptouch.y,
                                    event.ptouch.timestamp, pen_pressure);
              SDL_CaptureMouse(true);
              break;
            }
            case SDL_EVENT_PEN_MOTION:
              if (canvas.IsDrawing()) {
                canvas.AddPenPoint(event.pmotion.x, event.pmotion.y,
                                   event.pmotion.timestamp, pen_pressure);
                frame_dirty = true;
              } else {
                ui.SendSyntheticMouse(event.pmotion.x, event.pmotion.y,
                                      SDL_EVENT_MOUSE_MOTION);
                ui_dirty = true;
                frame_dirty = true;
              }
              break;
            case SDL_EVENT_PEN_UP:
              if (canvas.IsDrawing()) {
                canvas.EndPenStroke(event.ptouch.x, event.ptouch.y,
                                    event.ptouch.timestamp, pen_pressure);
                SDL_CaptureMouse(false);
                frame_dirty = true;
              } else if (pen_on_ui) {
                ui.SendSyntheticMouse(event.ptouch.x, event.ptouch.y,
                                      SDL_EVENT_MOUSE_BUTTON_UP);
                pen_on_ui = false;
                ui_dirty = true;
                frame_dirty = true;
              }
              break;
            case SDL_EVENT_FINGER_DOWN:
              ui.SetPointerTheme(false);
              ui_dirty = true;
              frame_dirty = true;
              break;
            case SDL_EVENT_WINDOW_MOUSE_LEAVE:
              ui.ProcessEvent(event);  // resets hover state
              ui_dirty = true;
              frame_dirty = true;
              break;
            default:
              // Expose/restore/focus changes need a repaint of the window.
              if (event.type >= SDL_EVENT_WINDOW_FIRST &&
                  event.type <= SDL_EVENT_WINDOW_LAST) {
                frame_dirty = true;
#ifdef __ANDROID__
                if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST ||
                    event.type == SDL_EVENT_WINDOW_MINIMIZED ||
                    event.type == SDL_EVENT_WINDOW_HIDDEN) {
                  abort_wet_pad();
                }
#endif
              }
              break;
          }
        };

        // Sleep until an event or the next RmlUi animation deadline when there
        // is nothing to draw. The swap no longer blocks idle input pickup
        // because an idle app is not inside SDL_GL_SwapWindow at all.
        const Uint64 loop_now = SDL_GetTicksNS();
        Uint64 poll_start_ns = loop_now;
        const bool deadline_due =
            ui_deadline_ns != kNoDeadline && loop_now >= ui_deadline_ns;
#ifdef __ANDROID__
        // While the pad is capturing its cover, the held pen-up must not be
        // committed or swapped. Sleep until input or a wet-pad event arrives,
        // ignoring UI deadlines and unrelated pending frames.
        const bool hold_for_cover = pad_handover == PadHandover::kAwaitingCover;
#else
        const bool hold_for_cover = false;
#endif
        if (hold_for_cover ||
            (!frame_dirty && !ui_dirty && !workbench.NeedsUpdate() &&
             !deadline_due && !canvas.WantsAnimation())) {
          int timeout_ms = -1;
          if (!hold_for_cover && ui_deadline_ns != kNoDeadline) {
            const Uint64 remaining =
                ui_deadline_ns > loop_now ? ui_deadline_ns - loop_now : 0;
            const Uint64 rounded_ms = (remaining + 999'999) / 1'000'000;
            timeout_ms = static_cast<int>(std::min<Uint64>(rounded_ms, 1000));
          }
          if (options.perf_log) perf.AddIdleWait();
          SDL_Event first;
          if (SDL_WaitEventTimeout(&first, timeout_ms)) {
            poll_start_ns = SDL_GetTicksNS();
            consume(first);
            SDL_Event extra;
            while (SDL_PollEvent(&extra)) consume(extra);
          } else {
            poll_start_ns = SDL_GetTicksNS();
          }
        } else {
          SDL_Event event;
          while (SDL_PollEvent(&event)) consume(event);
        }
        const Uint64 poll_done_ns = SDL_GetTicksNS();

        if (!running) break;

#ifdef __ANDROID__
        // Pad sanity check between samples: if its assumptions changed (UI
        // chrome moved over the stage, viewport changed, pad failed), drop the
        // pad and fall back to drawing the active stroke in the main window.
        if (pad_owned_stroke && pad_handover != PadHandover::kReadyForFrame) {
          const Recti cur_stage = workbench.stage_rect_px();
          const bool stage_changed =
              cur_stage.x != pad_stage.x || cur_stage.y != pad_stage.y ||
              cur_stage.w != pad_stage.w || cur_stage.h != pad_stage.h;
          if (workbench.ChromeOverlapsStage() || stage_changed ||
              platform::android::WetPadFailed()) {
            abort_wet_pad();
            if (options.unbuffered_pen && canvas.IsDrawing()) {
              // Keep unbuffered dispatch for the rest of the stroke only when
              // explicitly opted in; the pad path is over.
              set_unbuffered(true);
            }
          }
        }
        // Still waiting for the cover event: do not run a frame yet. A stale
        // frame_dirty/UI deadline stays pending and is handled after the event.
        if (pad_handover == PadHandover::kAwaitingCover) continue;
#endif

        const bool deadline_now =
            ui_deadline_ns != kNoDeadline && poll_done_ns >= ui_deadline_ns;
        const bool want_update =
            ui_dirty || workbench.NeedsUpdate() || deadline_now;
        if (!frame_dirty && !want_update && !canvas.WantsAnimation()) {
          continue;
        }

        const auto t_update0 = Clock::now();
        if (want_update) {
          workbench.Update();
          ui_dirty = false;
          const double delay_s = ui.NextUpdateDelay();
          if (std::isfinite(delay_s)) {
            const Uint64 delay_ns =
                static_cast<Uint64>(std::max(0.0, delay_s) * 1e9);
            ui_deadline_ns = poll_done_ns + delay_ns;
          } else {
            ui_deadline_ns = kNoDeadline;
          }
        }
        const auto t_update1 = Clock::now();

        // Re-render RmlUi into the cached UI layer only when UI state changed;
        // canvas-only frames (active stroke) reuse the layer and just blit it.
        double ui_render_ms = 0.0;
        if (want_update || !ui_layer_valid) {
          const auto t_ui0 = Clock::now();
          ui_layer_valid = ui.RenderToLayer();
          ui_render_ms += ms_since(t_ui0, Clock::now());
        }

        const Recti stage = workbench.stage_rect_px();
        canvas.SetStageRect(stage);
        const auto t_canvas0 = Clock::now();
        canvas.Update(SDL_GetTicksNS());

        int width = 0;
        int height = 0;
        SDL_GetWindowSizeInPixels(glc.window, &width, &height);
        gl.Viewport(0, 0, width, height);
        gl.ClearColor(kPaperR, kPaperG, kPaperB, 1.0f);
        gl.Clear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

        bool draw_ok = true;
        if (stage.w > 0 && stage.h > 0) {
          gl.Viewport(stage.x, height - stage.y - stage.h, stage.w, stage.h);
          draw_ok = canvas.Draw(CanvasToNdc(stage.w, stage.h));
        }
        const auto t_canvas1 = Clock::now();
        const auto t_comp0 = Clock::now();
        const bool composited =
            ui_layer_valid && ui.CompositeLayer(0, 0, width, height);
        const auto t_comp1 = Clock::now();
        if (!composited) {
          // No offscreen layer (unsupported/failed): render the UI directly
          // over the freshly drawn canvas, as before.
          const auto t_ui0 = Clock::now();
          workbench.Render();
          ui_render_ms += ms_since(t_ui0, Clock::now());
          ui_layer_valid = false;
        }
        frame_dirty = false;

        if (!draw_ok) {
          running = false;
          break;
        }
        const auto t_swap0 = Clock::now();
        SDL_GL_SwapWindow(glc.window);
        const auto t_swap1 = Clock::now();

#ifdef __ANDROID__
        if (pad_owned_stroke && pad_handover == PadHandover::kReadyForFrame) {
          // The committed frame is now queued beneath the pad. With a cover
          // the pad is opaque and can hide after the frame latches; without
          // one, fall back to the brief timed overlap.
          if (pad_handover_covered) {
            platform::android::WetPadReleaseAfterCover();
          } else {
            platform::android::WetPadDetachAfterPresent();
          }
          pad_owned_stroke = false;
          pad_handover = PadHandover::kNone;
          pad_handover_covered = false;
          pad_pending_outcome = platform::android::CoverOutcome::kNone;
          canvas.SetPadOwned(false);
          set_unbuffered(false);
          // Replay pen samples for any stroke that started during handover.
          // If another stroke finishes during the replay, keep the remainder
          // deferred for the next handover.
          std::vector<platform::android::PenSample> deferred =
              std::move(pad_deferred_samples);
          pad_deferred_samples.clear();
          for (std::size_t i = 0; i < deferred.size(); ++i) {
            if (pad_handover != PadHandover::kNone) {
              pad_deferred_samples.insert(pad_deferred_samples.end(),
                                          deferred.begin() + i, deferred.end());
              break;
            }
            route_pen_sample(deferred[i]);
          }
        }
#endif

        if (options.perf_log) {
          const Uint64 swap_done_ns = SDL_GetTicksNS();
          frame.update_ms = want_update ? ms_since(t_update0, t_update1) : 0.0;
          frame.render_ms = ui_render_ms;
          frame.canvas_ms = ms_since(t_canvas0, t_canvas1);
          frame.composite_ms = ms_since(t_comp0, t_comp1);
          frame.strokes = static_cast<int>(canvas.finished_count());
          frame.swap_ms = ms_since(t_swap0, t_swap1);
          frame.poll_ms = NsToMs(poll_done_ns - poll_start_ns);
          frame.present_ms = NsToMs(swap_done_ns - poll_done_ns);
          if (oldest_input_ts != 0) {
            frame.input_latency_ms = NsToMs(swap_done_ns - oldest_input_ts);
          }
          perf.Add(frame);
          perf.MaybeReport(swap_done_ns, plugins, workbench, stage);
        }
      }
    }
  }

#ifdef __ANDROID__
  platform::android::WetPadShutdown();
#endif
  renderer->Destroy();
  SDL_GL_DestroyContext(glc.context);
  SDL_DestroyWindow(glc.window);
  SDL_Quit();
  return exit_code;
}
