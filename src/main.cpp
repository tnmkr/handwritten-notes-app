#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <SDL3/SDL_opengles2.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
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
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "Could not load GL function: %s", name);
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
  constexpr SDL_WindowFlags kWindowFlags = SDL_WINDOW_OPENGL |
                                           SDL_WINDOW_RESIZABLE |
                                           SDL_WINDOW_HIGH_PIXEL_DENSITY;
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
    } else {
      std::fprintf(stderr, "Unknown argument: %s\n", arg.c_str());
    }
  }
  return true;
}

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

  if (!SDL_GL_SetSwapInterval(1)) {
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "Warning: vsync unavailable: %s", SDL_GetError());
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
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "UI host failed to initialise");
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

      SDL_Log("Controls: draw with mouse/finger/pen; use panel chrome for "
              "placement; C clears; Esc closes menu/sheet or quits.");

      using Clock = std::chrono::steady_clock;
      constexpr int kPerfEveryFrames = 120;
      int perf_frames = 0;
      double sum_canvas = 0.0, max_canvas = 0.0;
      double sum_update = 0.0, max_update = 0.0;
      double sum_render = 0.0, max_render = 0.0;
      std::uint64_t last_lua_calls = plugins.lua_calls();
      double last_lua_ms = plugins.lua_time_ms();
      std::uint64_t last_presenter_runs = workbench.presenter_runs();
      std::uint64_t last_measures = workbench.measures();
      std::uint64_t last_docs_loaded = workbench.documents_loaded();
      auto ms_since = [](Clock::time_point a, Clock::time_point b) {
        return std::chrono::duration<double, std::milli>(b - a).count();
      };

      float pen_pressure = 0.5f;  // Latest SDL_PEN_AXIS_PRESSURE value.
      bool pen_on_ui = false;
      bool running = true;

      while (running) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
          switch (event.type) {
            case SDL_EVENT_QUIT:
              running = false;
              break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
              ui.OnPixelSizeChanged(event.window.data1, event.window.data2);
              workbench.OnViewportChanged();
              break;
            case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
              ui.ProcessEvent(event);  // RmlSDL updates the dp ratio
              workbench.OnViewportChanged();
              break;
            case SDL_EVENT_WINDOW_SAFE_AREA_CHANGED:
              workbench.OnViewportChanged();
              break;
            case SDL_EVENT_SYSTEM_THEME_CHANGED:
              ui.SetDarkTheme(SDL_GetSystemTheme() == SDL_SYSTEM_THEME_DARK);
              workbench.MarkDirty();
              break;
            case SDL_EVENT_KEY_DOWN:
              if (!ui.ProcessEvent(event)) break;  // consumed by RmlUi/workbench
              if (event.key.key == SDLK_ESCAPE) {
                if (!workbench.HandleBack()) running = false;
              } else if (event.key.key == SDLK_C &&
                         !(event.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI))) {
                canvas.Clear();
              }
              break;
            case SDL_EVENT_KEY_UP:
            case SDL_EVENT_TEXT_INPUT:
            case SDL_EVENT_TEXT_EDITING:
              ui.ProcessEvent(event);
              break;
            case SDL_EVENT_MOUSE_MOTION:
              if (!canvas.IsDrawing()) {
                ui.SetPointerTheme(true);
                ui.ProcessEvent(event);
              }
              break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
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
              } else {
                ui.ProcessEvent(event);
              }
              break;
            case SDL_EVENT_MOUSE_WHEEL:
              ui.ProcessEvent(event);
              break;
            case SDL_EVENT_PEN_AXIS:
              if (event.paxis.axis == SDL_PEN_AXIS_PRESSURE) {
                pen_pressure = ClampPressure(event.paxis.value);
              }
              break;
            case SDL_EVENT_PEN_DOWN: {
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
              } else {
                ui.SendSyntheticMouse(event.pmotion.x, event.pmotion.y,
                                      SDL_EVENT_MOUSE_MOTION);
              }
              break;
            case SDL_EVENT_PEN_UP:
              if (canvas.IsDrawing()) {
                canvas.EndPenStroke(event.ptouch.x, event.ptouch.y,
                                    event.ptouch.timestamp, pen_pressure);
                SDL_CaptureMouse(false);
              } else if (pen_on_ui) {
                ui.SendSyntheticMouse(event.ptouch.x, event.ptouch.y,
                                      SDL_EVENT_MOUSE_BUTTON_UP);
                pen_on_ui = false;
              }
              break;
            case SDL_EVENT_FINGER_DOWN:
              ui.SetPointerTheme(false);
              break;
            case SDL_EVENT_WINDOW_MOUSE_LEAVE:
              ui.ProcessEvent(event);  // resets hover state
              break;
            default:
              break;
          }
        }

        const auto t_canvas0 = Clock::now();
        canvas.Update(SDL_GetTicksNS());
        const auto t_update0 = Clock::now();
        workbench.Update();
        const auto t_update1 = Clock::now();
        const Recti stage = workbench.stage_rect_px();
        canvas.SetStageRect(stage);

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
        workbench.Render();
        const auto t_render1 = Clock::now();

        if (options.perf_log) {
          ++perf_frames;
          sum_canvas += ms_since(t_canvas0, t_canvas1);
          max_canvas = std::max(max_canvas, ms_since(t_canvas0, t_canvas1));
          sum_update += ms_since(t_update0, t_update1);
          max_update = std::max(max_update, ms_since(t_update0, t_update1));
          sum_render += ms_since(t_canvas1, t_render1);
          max_render = std::max(max_render, ms_since(t_canvas1, t_render1));
          if (perf_frames >= kPerfEveryFrames) {
            const std::uint64_t lua = plugins.lua_calls();
            const double lua_ms = plugins.lua_time_ms();
            const std::uint64_t presenter_runs = workbench.presenter_runs();
            const std::uint64_t measures = workbench.measures();
            const std::uint64_t docs = workbench.documents_loaded();
            SDL_Log(
                "perf: frames=%d update=%.2fms(max %.2f) render=%.2fms(max "
                "%.2f) canvas=%.2fms(max %.2f) | lua_calls=+%llu(total %llu, "
                "+%.3fms) presenter_runs=+%llu measures=+%llu "
                "documents_loaded=+%llu(total %llu) stage=%dx%d",
                perf_frames, sum_update / perf_frames, max_update,
                sum_render / perf_frames, max_render, sum_canvas / perf_frames,
                max_canvas,
                static_cast<unsigned long long>(lua - last_lua_calls),
                static_cast<unsigned long long>(lua), lua_ms - last_lua_ms,
                static_cast<unsigned long long>(presenter_runs -
                                                last_presenter_runs),
                static_cast<unsigned long long>(measures - last_measures),
                static_cast<unsigned long long>(docs - last_docs_loaded),
                static_cast<unsigned long long>(docs), stage.w, stage.h);
            perf_frames = 0;
            sum_canvas = max_canvas = 0.0;
            sum_update = max_update = 0.0;
            sum_render = max_render = 0.0;
            last_lua_calls = lua;
            last_lua_ms = lua_ms;
            last_presenter_runs = presenter_runs;
            last_measures = measures;
            last_docs_loaded = docs;
          }
        }

        if (!draw_ok) running = false;
        SDL_GL_SwapWindow(glc.window);
      }
    }
  }

  renderer->Destroy();
  SDL_GL_DestroyContext(glc.context);
  SDL_DestroyWindow(glc.window);
  SDL_Quit();
  return exit_code;
}
