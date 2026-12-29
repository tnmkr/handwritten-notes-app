#include "platform/android_wet_pad.h"

#ifdef __ANDROID__

#include <android/api-level.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <android/surface_control.h>
#include <dlfcn.h>
#include <egl/egl.h>
#include <egl/eglext.h>
#include <jni.h>
#include <time.h>

#include <GLES3/gl3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include <SDL3/SDL_log.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_timer.h>

#include "ink/brush/stock_brushes.h"
#include "ink/color/color.h"
#include "ink/geometry/affine_transform.h"
#include "ink/rendering/opengl/opengl_renderer.h"
#include "ink/strokes/in_progress_stroke.h"
#include "ink/strokes/input/stroke_input_batch.h"
#include "platform/android_pen_input.h"

#ifndef EGL_OPENGL_ES3_BIT_KHR
#define EGL_OPENGL_ES3_BIT_KHR 0x0040
#endif

namespace platform::android {
namespace {

// EGL constants not declared by the EGL 1.4 Android headers.
constexpr EGLint kEglRenderBuffer = 0x3086;
constexpr EGLint kEglSingleBuffer = 0x3085;

// Pad thread state exposed to other threads. Everything here is guarded by `mu`
// (except the atomics).
struct Shared {
  std::mutex mu;
  std::condition_variable cv;
  std::uint64_t version = 0;
  bool quit = false;

  // Surface callback (Java UI thread) -> pad thread.
  std::uint64_t pending_surface_gen = 0;
  ANativeWindow* pending_window = nullptr;
  ASurfaceControl* pending_control = nullptr;
  int pending_w = 0;
  int pending_h = 0;

  std::uint64_t abort_gen = 0;

  struct BeginCmd {
    std::uint64_t start_seq = 0;
    ink::Brush brush;
    Recti stage;
    int window_w = 0;
    int window_h = 0;
  };
  std::deque<BeginCmd> begins;
  bool detach_requested = false;
};

Shared& S() {
  static Shared* shared = new Shared();
  return *shared;
}

std::atomic<bool> g_ready{false};
std::atomic<bool> g_failed{false};
std::atomic<bool> g_surface_ready{false};
std::atomic<int> g_surface_w{0};
std::atomic<int> g_surface_h{0};
std::atomic<std::uint64_t> g_presents{0};
std::atomic<bool> g_shutdown{false};

std::mutex g_thread_mutex;
std::thread g_thread;
bool g_thread_started = false;

struct PadWorker;
void EnsureThread();

// --- Android SurfaceControl NDK API, loaded dynamically ---------------------
// ASurfaceControl_fromJava is API 34+ and all ASurfaceControl* symbols are
// API 29+, while minSdk is 26. Resolving them lazily keeps libmain loadable on
// older releases where the overlay/pad is not used at all.

struct SurfaceApi {
  using FromJavaFn = ASurfaceControl* (*)(JNIEnv*, jobject);
  using TxCreateFn = ASurfaceTransaction* (*)();
  using TxSetVisibilityFn = void (*)(ASurfaceTransaction*, ASurfaceControl*,
                                     ASurfaceTransactionVisibility);
  using TxApplyFn = void (*)(ASurfaceTransaction*);
  using TxDeleteFn = void (*)(ASurfaceTransaction*);
  using ControlReleaseFn = void (*)(ASurfaceControl*);

  FromJavaFn from_java = nullptr;
  TxCreateFn tx_create = nullptr;
  TxSetVisibilityFn tx_set_visibility = nullptr;
  TxApplyFn tx_apply = nullptr;
  TxDeleteFn tx_delete = nullptr;
  ControlReleaseFn control_release = nullptr;
  bool ok = false;

  SurfaceApi() {
    void* lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    if (lib == nullptr) return;
    from_java = reinterpret_cast<FromJavaFn>(
        dlsym(lib, "ASurfaceControl_fromJava"));
    tx_create =
        reinterpret_cast<TxCreateFn>(dlsym(lib, "ASurfaceTransaction_create"));
    tx_set_visibility = reinterpret_cast<TxSetVisibilityFn>(
        dlsym(lib, "ASurfaceTransaction_setVisibility"));
    tx_apply =
        reinterpret_cast<TxApplyFn>(dlsym(lib, "ASurfaceTransaction_apply"));
    tx_delete =
        reinterpret_cast<TxDeleteFn>(dlsym(lib, "ASurfaceTransaction_delete"));
    control_release = reinterpret_cast<ControlReleaseFn>(
        dlsym(lib, "ASurfaceControl_release"));
    ok = from_java != nullptr && tx_create != nullptr &&
         tx_set_visibility != nullptr && tx_apply != nullptr &&
         tx_delete != nullptr && control_release != nullptr;
  }
};

SurfaceApi& Api() {
  static SurfaceApi* api = new SurfaceApi();
  return *api;
}

// --- pad thread worker ------------------------------------------------------

constexpr std::chrono::milliseconds kHideDelay{20};
constexpr std::chrono::milliseconds kAnimStep{8};

ink::Duration32 DurationFromNs(std::uint64_t ns) {
  return ink::Duration32::Seconds(static_cast<float>(
      static_cast<double>(ns) / 1'000'000'000.0));
}

float ClampPressure(float p) {
  if (!(p >= 0.0f)) return 0.0f;
  if (p > 1.0f) return 1.0f;
  return p;
}

struct PadWorker {
  // EGL / renderer owned by the pad thread.
  EGLDisplay dpy = EGL_NO_DISPLAY;
  EGLContext ctx = EGL_NO_CONTEXT;
  EGLSurface surf = EGL_NO_SURFACE;
  EGLConfig config = nullptr;
  ANativeWindow* window = nullptr;
  ASurfaceControl* control = nullptr;
  std::uint64_t surface_gen = 0;
  std::uint64_t handled_surface_gen = 0;
  int width = 0;
  int height = 0;
  bool single = false;
  bool layer_visible = false;
  std::optional<ink::rendering::opengl::OpenGlRenderer> renderer;

  // Session state.
  bool active = false;
  bool finished = false;
  bool want_hide = false;
  bool hide_due = false;
  std::chrono::steady_clock::time_point hide_deadline;
  std::uint64_t abort_gen = 0;
  std::uint64_t cursor = 0;
  std::uint64_t start_ts_ns = 0;
  bool have_input = false;
  std::uint64_t last_elapsed_ns = 0;
  std::uint64_t last_shape_ns = 0;
  ink::Brush brush;
  ink::InProgressStroke stroke;
  Recti stage{};
  std::chrono::steady_clock::time_point next_anim;
  std::uint64_t strokes = 0;
  int stroke_samples = 0;
  int stroke_presents = 0;
  double stroke_draw_max_ms = 0.0;
  double stroke_draw_sum_ms = 0.0;

  std::vector<PenSample> sample_buf;

  ~PadWorker() { Cleanup(); }

  void Cleanup() {
    DestroyEgl();
    if (window != nullptr) {
      ANativeWindow_release(window);
      window = nullptr;
    }
    if (control != nullptr && Api().control_release != nullptr) {
      Api().control_release(control);
      control = nullptr;
    }
    g_surface_ready.store(false);
    g_ready.store(false);
  }

  void OnSurface(ANativeWindow* new_window, ASurfaceControl* new_control,
                 int w, int h, std::uint64_t gen) {
    DestroyEgl();
    if (window != nullptr) {
      ANativeWindow_release(window);
      window = nullptr;
    }
    if (control != nullptr && Api().control_release != nullptr) {
      Api().control_release(control);
      control = nullptr;
    }
    window = new_window;
    control = new_control;
    surface_gen = gen;
    layer_visible = false;
    active = false;
    finished = false;
    want_hide = false;
    hide_due = false;
    g_failed.store(false);
    g_ready.store(false);
    g_surface_ready.store(false);

    if (control != nullptr) SetLayerVisible(false);
    if (window == nullptr) return;
    if (!InitEgl()) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                   "[wetpad] EGL front-buffer init failed; using main canvas");
      DestroyEgl();
      return;
    }
    g_surface_ready.store(true);
    g_ready.store(single);
    SDL_Log("[wetpad] surface ready %dx%d single=%d", width, height,
            single ? 1 : 0);
  }

  bool InitEgl() {
    dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY) return false;
    if (!eglInitialize(dpy, nullptr, nullptr)) return false;
    const char* extensions = eglQueryString(dpy, EGL_EXTENSIONS);
    if (extensions == nullptr ||
        strstr(extensions, "EGL_KHR_mutable_render_buffer") == nullptr ||
        strstr(extensions, "EGL_ANDROID_front_buffer_auto_refresh") ==
            nullptr) {
      SDL_Log("[wetpad] missing front-buffer EGL extensions");
      return false;
    }

    const EGLint config_attrs[] = {
        EGL_RENDERABLE_TYPE,
        EGL_OPENGL_ES3_BIT_KHR,
        EGL_SURFACE_TYPE,
        EGL_WINDOW_BIT | EGL_MUTABLE_RENDER_BUFFER_BIT_KHR,
        EGL_RED_SIZE,
        8,
        EGL_GREEN_SIZE,
        8,
        EGL_BLUE_SIZE,
        8,
        EGL_ALPHA_SIZE,
        8,
        EGL_STENCIL_SIZE,
        8,
        EGL_NONE,
    };
    EGLint num_configs = 0;
    if (!eglChooseConfig(dpy, config_attrs, &config, 1, &num_configs) ||
        num_configs < 1) {
      SDL_Log("[wetpad] no mutable-render-buffer config");
      config = nullptr;
      return false;
    }
    const EGLint context_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, context_attrs);
    if (ctx == EGL_NO_CONTEXT) return false;
    surf = eglCreateWindowSurface(dpy, config, window, nullptr);
    if (surf == EGL_NO_SURFACE) return false;
    if (!eglMakeCurrent(dpy, surf, surf, ctx)) return false;

    using ink::rendering::opengl::OpenGlRenderer;
    OpenGlRenderer::Options options = OpenGlRenderer::DefaultOptions();
    options.sample_count = std::nullopt;  // shader AA (front buffer is not MSAA)
    options.has_stencil_buffer = true;
    options.get_proc_address = nullptr;  // Ink's default dlsym/eglGetProcAddress
    absl::StatusOr<OpenGlRenderer> created =
        OpenGlRenderer::Create(/*texture_store=*/nullptr, options);
    if (!created.ok()) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                   "[wetpad] Ink OpenGlRenderer::Create failed: %s",
                   created.status().ToString().c_str());
      return false;
    }
    renderer = std::move(*created);

    // Switch to the front buffer. The mode change takes effect on the next
    // swap; read it back instead of assuming.
    if (!eglSurfaceAttrib(dpy, surf, kEglRenderBuffer, kEglSingleBuffer)) {
      SDL_Log("[wetpad] eglSurfaceAttrib single buffer failed: 0x%x",
              eglGetError());
      return false;
    }
    eglSurfaceAttrib(dpy, surf, EGL_FRONT_BUFFER_AUTO_REFRESH_ANDROID, 1);
    glViewport(0, 0, 1, 1);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    eglSwapBuffers(dpy, surf);
    EGLint mode = 0;
    eglQuerySurface(dpy, surf, kEglRenderBuffer, &mode);
    single = mode == kEglSingleBuffer;
    EGLint sw = 0, sh = 0;
    eglQuerySurface(dpy, surf, EGL_WIDTH, &sw);
    eglQuerySurface(dpy, surf, EGL_HEIGHT, &sh);
    width = static_cast<int>(sw);
    height = static_cast<int>(sh);
    g_surface_w.store(width);
    g_surface_h.store(height);
    if (!single) {
      SDL_Log("[wetpad] driver kept back buffer (mode=0x%x)", mode);
      return false;
    }

    // Warm Ink's GL pipeline on this context while the layer is hidden.
    Prewarm();
    ClearWholeSurface();
    eglSurfaceAttrib(dpy, surf, EGL_FRONT_BUFFER_AUTO_REFRESH_ANDROID, 0);
    return true;
  }

  void Prewarm() {
    if (!renderer.has_value() || width <= 0 || height <= 0) return;
    auto brush_status = ink::Brush::Create(ink::stock_brushes::PressurePen(),
                                           ink::Color::FromUint8(30, 30, 30, 255),
                                           8.0f, 0.25f);
    if (!brush_status.ok()) return;
    ink::InProgressStroke warm;
    warm.Start(*brush_status);
    ink::StrokeInputBatch inputs;
    for (int i = 0; i < 3; ++i) {
      ink::StrokeInput input;
      input.tool_type = ink::StrokeInput::ToolType::kStylus;
      input.position = {2.0f + 2.0f * static_cast<float>(i), 2.0f};
      input.elapsed_time = ink::Duration32::Millis(8.0f * static_cast<float>(i));
      input.pressure = 0.5f;
      if (!inputs.Append(input).ok()) return;
    }
    if (!warm.EnqueueInputs(inputs, {}).ok()) return;
    warm.FinishInputs();
    for (int i = 0; i < 8 && warm.NeedsUpdate(); ++i) {
      if (!warm.UpdateShape(ink::Duration32::Seconds(0.05f)).ok()) return;
    }
    glViewport(0, 0, 64, 64);
    ink::AffineTransform to_ndc(2.0f / 64.0f, 0.0f, -1.0f, 0.0f, -2.0f / 64.0f,
                                1.0f);
    renderer->Draw(warm, ink::AffineTransform::Identity(), to_ndc);
    glViewport(0, 0, width, height);
  }

  void DestroyEgl() {
    if (dpy != EGL_NO_DISPLAY) {
      if (renderer.has_value()) {
        renderer->Destroy();
        renderer.reset();
      }
      eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
      if (surf != EGL_NO_SURFACE) eglDestroySurface(dpy, surf);
      if (ctx != EGL_NO_CONTEXT) eglDestroyContext(dpy, ctx);
      eglTerminate(dpy);
    } else if (renderer.has_value()) {
      renderer->Destroy();
      renderer.reset();
    }
    dpy = EGL_NO_DISPLAY;
    ctx = EGL_NO_CONTEXT;
    surf = EGL_NO_SURFACE;
    config = nullptr;
    single = false;
    layer_visible = false;
    width = 0;
    height = 0;
    g_surface_w.store(0);
    g_surface_h.store(0);
    g_surface_ready.store(false);
    g_ready.store(false);
    active = false;
    finished = false;
    want_hide = false;
    hide_due = false;
  }

  void SetLayerVisible(bool visible) {
    if (control == nullptr) {
      layer_visible = visible;
      return;
    }
    SurfaceApi& api = Api();
    if (!api.ok) return;
    ASurfaceTransaction* tx = api.tx_create();
    if (tx == nullptr) return;
    api.tx_set_visibility(tx, control,
                          visible ? ASURFACE_TRANSACTION_VISIBILITY_SHOW
                                  : ASURFACE_TRANSACTION_VISIBILITY_HIDE);
    api.tx_apply(tx);
    api.tx_delete(tx);
    layer_visible = visible;
  }

  void ClearWholeSurface() {
    if (dpy == EGL_NO_DISPLAY || surf == EGL_NO_SURFACE) return;
    glViewport(0, 0, width, height);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glStencilMask(0xFF);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glFlush();
  }

  void HideNow(bool clear_after) {
    if (dpy != EGL_NO_DISPLAY && surf != EGL_NO_SURFACE) {
      eglSurfaceAttrib(dpy, surf, EGL_FRONT_BUFFER_AUTO_REFRESH_ANDROID, 0);
    }
    SetLayerVisible(false);
    if (clear_after) {
      // Hidden, so clearing cannot be seen; it removes stale ink before the
      // layer is ever shown again.
      ClearWholeSurface();
    }
  }

  void LogStroke(const char* reason) {
    ++strokes;
    if (strokes <= 8 || strokes % 50 == 0) {
      const double avg =
          stroke_presents > 0 ? stroke_draw_sum_ms / stroke_presents : 0.0;
      SDL_Log("[wetpad] %s stroke=%llu samples=%d presents=%d draw=%.2f/%.2fms",
              reason, static_cast<unsigned long long>(strokes), stroke_samples,
              stroke_presents, avg, stroke_draw_max_ms);
    }
  }

  void AbortSession(bool clear_after) {
    if (layer_visible || (dpy != EGL_NO_DISPLAY && surf != EGL_NO_SURFACE)) {
      HideNow(clear_after);
    }
    active = false;
    finished = false;
    want_hide = false;
    hide_due = false;
    stroke.Clear();
  }

  void FailSession() {
    g_failed.store(true);
    AbortSession(/*clear_after=*/true);
  }

  void Begin(const Shared::BeginCmd& cmd) {
    if (!single || window == nullptr || !renderer.has_value()) {
      g_failed.store(true);
      return;
    }
    if (cmd.window_w != width || cmd.window_h != height) {
      SDL_Log("[wetpad] surface %dx%d != window %dx%d; falling back", width,
              height, cmd.window_w, cmd.window_h);
      g_failed.store(true);
      return;
    }
    // A visible layer still holds the previous stroke's pixels (main loop has
    // already committed it); keep them and draw the new stroke on top until
    // the new stroke's own handover. A hidden layer is cleared first.
    if (!layer_visible) {
      ClearWholeSurface();
      eglSurfaceAttrib(dpy, surf, EGL_FRONT_BUFFER_AUTO_REFRESH_ANDROID, 1);
      SetLayerVisible(true);
    } else {
      eglSurfaceAttrib(dpy, surf, EGL_FRONT_BUFFER_AUTO_REFRESH_ANDROID, 1);
    }
    active = true;
    finished = false;
    want_hide = false;
    hide_due = false;
    cursor = cmd.start_seq;
    stage = cmd.stage;
    brush = cmd.brush;
    start_ts_ns = 0;
    have_input = false;
    last_elapsed_ns = 0;
    last_shape_ns = 0;
    stroke_samples = 0;
    stroke_presents = 0;
    stroke_draw_sum_ms = 0.0;
    stroke_draw_max_ms = 0.0;
    stroke.Clear();
    stroke.Start(brush);
    next_anim = std::chrono::steady_clock::now();
    g_failed.store(false);
  }

  void Detach() {
    if (active || finished) {
      want_hide = true;
      if (finished) ScheduleHide();
    } else if (layer_visible) {
      ScheduleHide();
    }
  }

  void ScheduleHide() {
    if (!hide_due) {
      hide_due = true;
      hide_deadline = std::chrono::steady_clock::now() + kHideDelay;
    }
  }

  void ProcessSamples(const std::vector<PenSample>& samples) {
    ink::StrokeInputBatch batch;
    bool finish = false;
    for (const PenSample& s : samples) {
      if (s.phase != PenPhase::kDown && s.phase != PenPhase::kMove &&
          s.phase != PenPhase::kUp && s.phase != PenPhase::kCancel) {
        continue;
      }
      if (!have_input) {
        start_ts_ns = s.timestamp_ns;
        have_input = true;
      }
      std::uint64_t elapsed_ns =
          s.timestamp_ns >= start_ts_ns ? s.timestamp_ns - start_ts_ns : 0;
      if (elapsed_ns < last_elapsed_ns) elapsed_ns = last_elapsed_ns;
      ink::StrokeInput input;
      input.tool_type = ink::StrokeInput::ToolType::kStylus;
      input.position = {s.x - static_cast<float>(stage.x),
                        s.y - static_cast<float>(stage.y)};
      input.elapsed_time = DurationFromNs(elapsed_ns);
      input.pressure = ClampPressure(s.pressure);
      bool duplicate = false;
      if (!batch.IsEmpty()) {
        const ink::StrokeInput prev = batch.Last();
        duplicate = prev.position == input.position &&
                    prev.elapsed_time == input.elapsed_time;
      }
      if (!duplicate) {
        const absl::Status st = batch.Append(input);
        if (!st.ok()) {
          SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                      "[wetpad] ignored invalid input: %s",
                      st.ToString().c_str());
        } else {
          last_elapsed_ns = elapsed_ns;
          ++stroke_samples;
        }
      }
      if (s.phase == PenPhase::kUp || s.phase == PenPhase::kCancel) {
        finish = true;
      }
    }
    if (!batch.IsEmpty()) {
      const absl::Status st = stroke.EnqueueInputs(batch, {});
      if (!st.ok()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[wetpad] EnqueueInputs failed: %s",
                     st.ToString().c_str());
        FailSession();
        return;
      }
    }
    if (finish) stroke.FinishInputs();
    if (batch.IsEmpty() && !finish) return;

    const auto t0 = std::chrono::steady_clock::now();
    std::uint64_t now_ns = SDL_GetTicksNS();
    std::uint64_t elapsed_now =
        have_input && now_ns >= start_ts_ns ? now_ns - start_ts_ns : 0;
    if (elapsed_now < last_elapsed_ns) elapsed_now = last_elapsed_ns;
    if (elapsed_now < last_shape_ns) elapsed_now = last_shape_ns;
    last_shape_ns = elapsed_now;
    const ink::Duration32 shape_time = DurationFromNs(elapsed_now);
    if (finish) {
      for (int i = 0; i < 8 && stroke.NeedsUpdate(); ++i) {
        const absl::Status st = stroke.UpdateShape(shape_time);
        if (!st.ok()) {
          SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                       "[wetpad] UpdateShape failed: %s",
                       st.ToString().c_str());
          FailSession();
          return;
        }
      }
    } else if (stroke.NeedsUpdate()) {
      const absl::Status st = stroke.UpdateShape(shape_time);
      if (!st.ok()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[wetpad] UpdateShape failed: %s",
                     st.ToString().c_str());
        FailSession();
        return;
      }
    }
    DrawDirty(t0);
    if (finish) {
      active = false;
      finished = true;
      if (want_hide) ScheduleHide();
      LogStroke("end");
    } else if (stroke.ChangesWithTime()) {
      next_anim = std::chrono::steady_clock::now() + kAnimStep;
    }
  }

  void AnimateIfDue() {
    if (!active || finished || !renderer.has_value()) return;
    if (!stroke.ChangesWithTime() || !stroke.NeedsUpdate()) return;
    const auto now = std::chrono::steady_clock::now();
    if (now < next_anim) return;
    const auto t0 = now;
    std::uint64_t now_ns = SDL_GetTicksNS();
    std::uint64_t elapsed_now =
        have_input && now_ns >= start_ts_ns ? now_ns - start_ts_ns : 0;
    if (elapsed_now < last_shape_ns) elapsed_now = last_shape_ns;
    last_shape_ns = elapsed_now;
    const absl::Status st = stroke.UpdateShape(DurationFromNs(elapsed_now));
    if (!st.ok()) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                   "[wetpad] UpdateShape(anim) failed: %s",
                   st.ToString().c_str());
      FailSession();
      return;
    }
    DrawDirty(t0);
    next_anim = std::chrono::steady_clock::now() + kAnimStep;
  }

  void DrawDirty(std::chrono::steady_clock::time_point t0) {
    if (!renderer.has_value()) return;
    const std::optional<ink::Rect>& region = stroke.GetUpdatedRegion().AsRect();
    const bool has_region = region.has_value();
    ink::Rect r{};
    if (has_region) r = *region;
    stroke.ResetUpdatedRegion();
    if (!has_region) return;

    const float left = r.XMin() + static_cast<float>(stage.x);
    const float top = r.YMin() + static_cast<float>(stage.y);
    const float right = r.XMax() + static_cast<float>(stage.x);
    const float bottom = r.YMax() + static_cast<float>(stage.y);
    int x0 = std::max(stage.x, static_cast<int>(std::floor(left)) - 2);
    int y0 = std::max(stage.y, static_cast<int>(std::floor(top)) - 2);
    int x1 = std::min(stage.x + stage.w, static_cast<int>(std::ceil(right)) + 2);
    int y1 = std::min(stage.y + stage.h, static_cast<int>(std::ceil(bottom)) + 2);
    x0 = std::max(x0, 0);
    y0 = std::max(y0, 0);
    x1 = std::min(x1, width);
    y1 = std::min(y1, height);
    if (x1 <= x0 || y1 <= y0) return;

    glViewport(0, 0, width, height);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glStencilMask(0xFF);
    glEnable(GL_SCISSOR_TEST);
    // GL scissor origin is bottom-left; dirty rects are top-left pixel coords.
    glScissor(x0, height - y1, x1 - x0, y1 - y0);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

    const ink::AffineTransform object_to_canvas(
        1.0f, 0.0f, static_cast<float>(stage.x), 0.0f, 1.0f,
        static_cast<float>(stage.y));
    const ink::AffineTransform canvas_to_ndc(
        2.0f / static_cast<float>(width), 0.0f, -1.0f, 0.0f,
        -2.0f / static_cast<float>(height), 1.0f);
    const absl::Status st =
        renderer->Draw(stroke, object_to_canvas, canvas_to_ndc);
    glDisable(GL_SCISSOR_TEST);
    glFlush();
    if (!st.ok()) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[wetpad] Draw failed: %s",
                   st.ToString().c_str());
      FailSession();
      return;
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double ms =
        std::chrono::duration<double, std::milli>(t1 - t0).count();
    stroke_draw_sum_ms += ms;
    stroke_draw_max_ms = std::max(stroke_draw_max_ms, ms);
    ++stroke_presents;
    g_presents.fetch_add(1, std::memory_order_relaxed);
  }

  void Run();  // defined after PadWorker is complete
};

void EnsureThread() {
  std::lock_guard<std::mutex> lock(g_thread_mutex);
  if (g_thread_started || g_shutdown.load()) return;
  g_thread_started = true;
  g_thread = std::thread([] {
    PadWorker worker;
    worker.Run();
  });
}

void PadWorker::Run() {
    for (;;) {
      std::uint64_t version_at_top = 0;
      bool quit = false;
      bool do_surface = false;
      ANativeWindow* new_window = nullptr;
      ASurfaceControl* new_control = nullptr;
      int new_w = 0, new_h = 0;
      std::uint64_t new_gen = 0;
      bool do_abort = false;
      std::deque<Shared::BeginCmd> begins;
      bool do_detach = false;
      {
        std::unique_lock<std::mutex> lock(S().mu);
        version_at_top = S().version;
        quit = S().quit;
        if (!quit) {
          if (S().pending_surface_gen != 0 &&
              S().pending_surface_gen != handled_surface_gen) {
            do_surface = true;
            new_gen = S().pending_surface_gen;
            new_window = S().pending_window;
            new_control = S().pending_control;
            new_w = S().pending_w;
            new_h = S().pending_h;
            S().pending_surface_gen = 0;
            S().pending_window = nullptr;
            S().pending_control = nullptr;
          }
          if (S().abort_gen != abort_gen) {
            abort_gen = S().abort_gen;
            S().begins.clear();
            S().detach_requested = false;
            do_abort = true;
          } else {
            if (!S().begins.empty()) begins.swap(S().begins);
            do_detach = S().detach_requested;
            S().detach_requested = false;
          }
        }
      }
      if (quit) break;

      if (do_surface) {
        handled_surface_gen = new_gen;
        OnSurface(new_window, new_control, new_w, new_h, new_gen);
        continue;
      }
      if (do_abort) {
        g_failed.store(false);
        AbortSession(/*clear_after=*/true);
        continue;
      }
      for (const Shared::BeginCmd& cmd : begins) Begin(cmd);
      if (do_detach) Detach();

      // Process queued samples while a stroke is active.
      if (active) {
        sample_buf.clear();
        bool lost = false;
        if (ReadPenSamplesFrom(&cursor, 256, &sample_buf, &lost)) {
          ProcessSamples(sample_buf);
        } else if (lost) {
          SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                       "[wetpad] sample log overrun; falling back");
          FailSession();
        } else {
          AnimateIfDue();
        }
      }

      const auto now = std::chrono::steady_clock::now();
      if (finished && hide_due && now >= hide_deadline) {
        HideNow(/*clear_after=*/true);
        finished = false;
        hide_due = false;
        want_hide = false;
        active = false;
      }

      // Wait until the shared state changes or the next local deadline.
      bool has_deadline = false;
      std::chrono::steady_clock::time_point deadline;
      if (finished && hide_due) {
        has_deadline = true;
        deadline = hide_deadline;
      } else if (active && !finished && stroke.ChangesWithTime() &&
                 stroke.NeedsUpdate()) {
        has_deadline = true;
        deadline = next_anim;
      }
      std::unique_lock<std::mutex> lock(S().mu);
      if (S().version != version_at_top) continue;
      auto changed = [&] { return S().version != version_at_top; };
      if (has_deadline) {
        if (deadline <= std::chrono::steady_clock::now()) continue;
        S().cv.wait_until(lock, deadline, changed);
      } else {
        S().cv.wait(lock, changed);
      }
    }
    Cleanup();
}

}  // namespace

void WetPadInit() { EnsureThread(); }

void WetPadShutdown() {
  g_shutdown.store(true);
  {
    std::lock_guard<std::mutex> lock(S().mu);
    S().quit = true;
    ++S().version;
    S().cv.notify_all();
  }
  std::lock_guard<std::mutex> lock(g_thread_mutex);
  if (g_thread_started) {
    if (g_thread.joinable()) g_thread.join();
    g_thread_started = false;
  }
  // Release anything a late surface callback posted but the thread never took.
  ANativeWindow* pending_window = nullptr;
  ASurfaceControl* pending_control = nullptr;
  {
    std::lock_guard<std::mutex> lock(S().mu);
    pending_window = S().pending_window;
    pending_control = S().pending_control;
    S().pending_window = nullptr;
    S().pending_control = nullptr;
    S().pending_surface_gen = 0;
  }
  if (pending_window != nullptr) ANativeWindow_release(pending_window);
  if (pending_control != nullptr && Api().control_release != nullptr) {
    Api().control_release(pending_control);
  }
  g_ready.store(false);
  g_surface_ready.store(false);
  g_failed.store(false);
}

bool WetPadReady() { return g_ready.load() && !g_shutdown.load(); }

bool WetPadAttachStroke(std::uint64_t start_seq, const ink::Brush& brush,
                        const Recti& stage, int window_w, int window_h) {
  if (!WetPadReady()) return false;
  if (window_w <= 0 || window_h <= 0 || stage.w <= 0 || stage.h <= 0) {
    return false;
  }
  if (g_surface_w.load() != window_w || g_surface_h.load() != window_h) {
    return false;
  }
  EnsureThread();
  {
    std::lock_guard<std::mutex> lock(S().mu);
    if (S().quit) return false;
    Shared::BeginCmd cmd;
    cmd.start_seq = start_seq;
    cmd.brush = brush;
    cmd.stage = stage;
    cmd.window_w = window_w;
    cmd.window_h = window_h;
    S().begins.push_back(std::move(cmd));
    ++S().version;
    S().cv.notify_all();
  }
  g_failed.store(false);
  return true;
}

void WetPadDetachAfterPresent() {
  std::lock_guard<std::mutex> lock(S().mu);
  if (S().quit) return;
  S().detach_requested = true;
  ++S().version;
  S().cv.notify_all();
}

void WetPadAbort() {
  std::lock_guard<std::mutex> lock(S().mu);
  if (S().quit) return;
  ++S().abort_gen;
  S().begins.clear();
  S().detach_requested = false;
  ++S().version;
  S().cv.notify_all();
}

bool WetPadFailed() { return g_failed.load(); }

std::uint64_t WetPadPresents() { return g_presents.load(); }

void WetPadNotifySamples() {
  std::lock_guard<std::mutex> lock(S().mu);
  if (S().quit) return;
  ++S().version;
  S().cv.notify_all();
}

}  // namespace platform::android

// NotesActivity.nativeWetPadSurface(Surface, SurfaceControl, int, int): the
// whole Java side of the pad is this one callback from the overlay SurfaceView.
extern "C" JNIEXPORT void JNICALL
Java_com_example_handwrittennotes_NotesActivity_nativeWetPadSurface(
    JNIEnv* env, jclass, jobject surface, jobject control, jint width,
    jint height) {
  using namespace platform::android;
  if (env == nullptr) return;
  if (g_shutdown.load()) return;

  SurfaceApi& api = Api();
  ANativeWindow* window = nullptr;
  ASurfaceControl* ctrl = nullptr;
  if (surface != nullptr && control != nullptr) {
    if (!api.ok) {
      static bool logged = false;
      if (!logged) {
        logged = true;
        SDL_Log("[wetpad] SurfaceControl NDK API unavailable; wet pad disabled");
      }
      return;
    }
    window = ANativeWindow_fromSurface(env, surface);
    if (window == nullptr) return;
    ctrl = api.from_java(env, control);
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      ctrl = nullptr;
    }
    if (ctrl == nullptr) {
      ANativeWindow_release(window);
      return;
    }
  }
  EnsureThread();
  ANativeWindow* old_window = nullptr;
  ASurfaceControl* old_control = nullptr;
  {
    std::lock_guard<std::mutex> lock(S().mu);
    old_window = S().pending_window;
    old_control = S().pending_control;
    S().pending_window = window;
    S().pending_control = ctrl;
    S().pending_w = surface != nullptr ? static_cast<int>(width) : 0;
    S().pending_h = surface != nullptr ? static_cast<int>(height) : 0;
    ++S().pending_surface_gen;
    ++S().version;
    S().cv.notify_all();
  }
  if (old_window != nullptr) ANativeWindow_release(old_window);
  if (old_control != nullptr && api.control_release != nullptr) {
    api.control_release(old_control);
  }
}

#endif  // __ANDROID__
