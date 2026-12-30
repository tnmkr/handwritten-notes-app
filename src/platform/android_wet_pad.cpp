#include "platform/android_wet_pad.h"

#ifdef __ANDROID__

#include <GLES3/gl3.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_log.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_timer.h>
#include <android/api-level.h>
#include <android/bitmap.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <android/surface_control.h>
#include <dlfcn.h>
#include <egl/egl.h>
#include <egl/eglext.h>
#include <jni.h>
#include <time.h>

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
  bool release_covered_requested = false;

  // PixelCopy callback (Java UI thread) -> pad thread.
  struct CoverPixels {
    std::uint64_t gen = 0;
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    bool ok = false;
    std::vector<std::uint32_t> pixels;
  };
  std::deque<CoverPixels> cover_results;
  std::uint64_t cover_gen_inflight = 0;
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
std::atomic<std::uint8_t> g_cover_outcome{0};
std::atomic<std::uint32_t> g_wetpad_event{0};
std::once_flag g_wetpad_event_once;
std::atomic<JavaVM*> g_java_vm{nullptr};
std::mutex g_notes_class_mutex;
jobject g_notes_activity_class = nullptr;

// Cache the NotesActivity jclass from a JNI callback (which carries the app's
// class loader). FindClass from an attached native thread cannot see app
// classes on Android.
void CacheNotesActivityClass(JNIEnv* env, jclass clazz) {
  if (env == nullptr || clazz == nullptr) return;
  std::lock_guard<std::mutex> lock(g_notes_class_mutex);
  if (g_notes_activity_class == nullptr) {
    g_notes_activity_class = env->NewGlobalRef(clazz);
  }
}

jclass GetNotesActivityClass(JNIEnv* env) {
  std::lock_guard<std::mutex> lock(g_notes_class_mutex);
  if (g_notes_activity_class == nullptr) return nullptr;
  return static_cast<jclass>(env->NewLocalRef(g_notes_activity_class));
}

std::mutex g_thread_mutex;
std::thread g_thread;
bool g_thread_started = false;

struct PadWorker;
void EnsureThread();

void PushWetPadEvent() {
  const std::uint32_t type = WetPadEventType();
  if (type == 0) return;
  SDL_Event event;
  SDL_zero(event);
  event.type = type;
  SDL_PushEvent(&event);
}

void PublishCoverOutcome(CoverOutcome outcome) {
  g_cover_outcome.store(static_cast<std::uint8_t>(outcome),
                        std::memory_order_release);
  PushWetPadEvent();
}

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
    from_java =
        reinterpret_cast<FromJavaFn>(dlsym(lib, "ASurfaceControl_fromJava"));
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
constexpr std::chrono::milliseconds kCoveredHideDelay{60};
constexpr std::chrono::milliseconds kCaptureTimeout{120};
constexpr std::chrono::milliseconds kAnimStep{8};

constexpr char kCoverVertexShader[] = R"(#version 300 es
out vec2 vUv;
void main() {
  float x = (gl_VertexID == 0 || gl_VertexID == 2) ? -1.0 : 1.0;
  float y = (gl_VertexID == 0 || gl_VertexID == 1) ? -1.0 : 1.0;
  vUv = vec2((x + 1.0) * 0.5, (1.0 - y) * 0.5);
  gl_Position = vec4(x, y, 0.0, 1.0);
}
)";

constexpr char kCoverFragmentShader[] = R"(#version 300 es
precision mediump float;
uniform sampler2D uTex;
in vec2 vUv;
out vec4 fragColor;
void main() { fragColor = vec4(texture(uTex, vUv).rgb, 1.0); }
)";

GLuint CompileShader(GLenum type, const char* source, const char* name) {
  GLuint shader = glCreateShader(type);
  if (shader == 0) return 0;
  glShaderSource(shader, 1, &source, nullptr);
  glCompileShader(shader);
  GLint ok = GL_FALSE;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
  if (ok != GL_TRUE) {
    char log[512] = {};
    GLsizei length = 0;
    glGetShaderInfoLog(shader, sizeof(log) - 1, &length, log);
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[wetpad] %s shader compile failed: %s", name, log);
    glDeleteShader(shader);
    return 0;
  }
  return shader;
}

ink::Duration32 DurationFromNs(std::uint64_t ns) {
  return ink::Duration32::Seconds(
      static_cast<float>(static_cast<double>(ns) / 1'000'000'000.0));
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

  // Cover resources: draw the captured SDL pixels behind the frozen ink.
  GLuint cover_program = 0;
  GLuint cover_texture = 0;
  GLint cover_tex_uniform = -1;
  bool cover_available = false;

  // Session state.
  bool active = false;
  bool finished = false;
  bool has_cover = false;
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

  // Union of every scissored rect drawn for the current stroke, in window
  // pixels, clipped to the pad surface. The cover captures exactly this box.
  bool has_dirty = false;
  int dirty_x0 = 0;
  int dirty_y0 = 0;
  int dirty_x1 = 0;
  int dirty_y1 = 0;
  std::uint64_t next_cover_gen = 0;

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

  void OnSurface(ANativeWindow* new_window, ASurfaceControl* new_control, int w,
                 int h, std::uint64_t gen) {
    const bool interrupted_stroke = active || finished;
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
    has_cover = false;
    has_dirty = false;
    want_hide = false;
    hide_due = false;
    g_failed.store(false);
    g_ready.store(false);
    g_surface_ready.store(false);

    if (interrupted_stroke) {
      g_failed.store(true);
      PublishCoverOutcome(CoverOutcome::kFailed);
    }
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
    g_failed.store(false);
    SDL_Log("[wetpad] surface ready %dx%d single=%d", width, height,
            single ? 1 : 0);
  }

  void InitCover() {
    cover_available = false;
    cover_program = 0;
    cover_texture = 0;
    cover_tex_uniform = -1;
    GLuint vs =
        CompileShader(GL_VERTEX_SHADER, kCoverVertexShader, "cover vertex");
    GLuint fs = CompileShader(GL_FRAGMENT_SHADER, kCoverFragmentShader,
                              "cover fragment");
    if (vs == 0 || fs == 0) {
      if (vs != 0) glDeleteShader(vs);
      if (fs != 0) glDeleteShader(fs);
      return;
    }
    GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glLinkProgram(program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
      char log[512] = {};
      GLsizei length = 0;
      glGetProgramInfoLog(program, sizeof(log) - 1, &length, log);
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                   "[wetpad] cover program link failed: %s", log);
      glDeleteProgram(program);
      return;
    }
    cover_program = program;
    cover_tex_uniform = glGetUniformLocation(cover_program, "uTex");
    glGenTextures(1, &cover_texture);
    if (cover_texture == 0 || cover_tex_uniform < 0) {
      if (cover_texture != 0) glDeleteTextures(1, &cover_texture);
      glDeleteProgram(cover_program);
      cover_program = 0;
      cover_texture = 0;
      return;
    }
    cover_available = true;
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
    options.sample_count =
        std::nullopt;  // shader AA (front buffer is not MSAA)
    options.has_stencil_buffer = true;
    options.get_proc_address =
        nullptr;  // Ink's default dlsym/eglGetProcAddress
    absl::StatusOr<OpenGlRenderer> created =
        OpenGlRenderer::Create(/*texture_store=*/nullptr, options);
    if (!created.ok()) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                   "[wetpad] Ink OpenGlRenderer::Create failed: %s",
                   created.status().ToString().c_str());
      return false;
    }
    renderer = std::move(*created);
    InitCover();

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
    auto brush_status =
        ink::Brush::Create(ink::stock_brushes::PressurePen(),
                           ink::Color::FromUint8(30, 30, 30, 255), 8.0f, 0.25f);
    if (!brush_status.ok()) return;
    ink::InProgressStroke warm;
    warm.Start(*brush_status);
    ink::StrokeInputBatch inputs;
    for (int i = 0; i < 3; ++i) {
      ink::StrokeInput input;
      input.tool_type = ink::StrokeInput::ToolType::kStylus;
      input.position = {2.0f + 2.0f * static_cast<float>(i), 2.0f};
      input.elapsed_time =
          ink::Duration32::Millis(8.0f * static_cast<float>(i));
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
      if (cover_texture != 0) {
        glDeleteTextures(1, &cover_texture);
        cover_texture = 0;
      }
      if (cover_program != 0) {
        glDeleteProgram(cover_program);
        cover_program = 0;
      }
      cover_tex_uniform = -1;
      cover_available = false;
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
    has_cover = false;
    has_dirty = false;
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

  // Ask Java to PixelCopy the SDL surface rectangle into a bitmap. Returns
  // false if the bridge itself could not be invoked.
  bool RequestJavaCover(std::uint64_t gen, int x, int y, int w, int h) {
    JavaVM* vm = g_java_vm.load(std::memory_order_acquire);
    if (vm == nullptr) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                   "[wetpad] cover capture: no JavaVM");
      return false;
    }
    JNIEnv* env = nullptr;
    bool attached = false;
    jint status = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (status == JNI_EDETACHED) {
      if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[wetpad] cover capture: JNI attach failed");
        return false;
      }
      attached = true;
    } else if (status != JNI_OK) {
      return false;
    }

    bool ok = false;
    jclass cls = GetNotesActivityClass(env);
    if (cls == nullptr) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                   "[wetpad] cover capture: NotesActivity class unavailable");
    } else {
      jmethodID method =
          env->GetStaticMethodID(cls, "requestWetPadCover", "(JIIII)V");
      if (method == nullptr) {
        if (env->ExceptionCheck()) {
          env->ExceptionDescribe();
          env->ExceptionClear();
        }
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[wetpad] cover capture: requestWetPadCover not found");
      } else {
        env->CallStaticVoidMethod(cls, method, static_cast<jlong>(gen), x, y, w,
                                  h);
        if (!env->ExceptionCheck()) {
          ok = true;
        } else {
          env->ExceptionDescribe();
          env->ExceptionClear();
          SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                       "[wetpad] cover capture: requestWetPadCover threw");
        }
      }
      env->DeleteLocalRef(cls);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (attached) vm->DetachCurrentThread();
    return ok;
  }

  // Upload the captured rectangle and draw it behind the frozen ink with
  // destination-over blending. Pixels the ink already claimed stay untouched;
  // uncovered pixels are filled with the SDL surface snapshot.
  bool DrawCoverUnder(const Shared::CoverPixels& capture) {
    if (!cover_available || cover_program == 0 || cover_texture == 0) {
      return false;
    }
    if (capture.w <= 0 || capture.h <= 0 ||
        capture.pixels.size() !=
            static_cast<std::size_t>(capture.w) * capture.h) {
      return false;
    }
    glBindTexture(GL_TEXTURE_2D, cover_texture);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, capture.w, capture.h, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, capture.pixels.data());
    if (glGetError() != GL_NO_ERROR) {
      glBindTexture(GL_TEXTURE_2D, 0);
      return false;
    }

    glViewport(capture.x, height - (capture.y + capture.h), capture.w,
               capture.h);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_ONE_MINUS_DST_ALPHA, GL_ONE, GL_ONE_MINUS_DST_ALPHA,
                        GL_ONE);
    glUseProgram(cover_program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, cover_texture);
    glUniform1i(cover_tex_uniform, 0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisable(GL_BLEND);
    glUseProgram(0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glViewport(0, 0, width, height);
    glFlush();
    return glGetError() == GL_NO_ERROR;
  }

  // Wait for the Java PixelCopy callback. Aborts return with `aborted` set and
  // no outcome; Run() handles the abort on its next iteration.
  bool WaitForCover(std::uint64_t gen, Shared::CoverPixels* out,
                    bool* aborted) {
    *aborted = false;
    const auto deadline = std::chrono::steady_clock::now() + kCaptureTimeout;
    std::unique_lock<std::mutex> lock(S().mu);
    for (;;) {
      if (S().quit || S().abort_gen != abort_gen) {
        *aborted = true;
        S().cover_gen_inflight = 0;
        return false;
      }
      while (!S().cover_results.empty()) {
        Shared::CoverPixels result = std::move(S().cover_results.front());
        S().cover_results.pop_front();
        if (result.gen != gen) continue;
        S().cover_gen_inflight = 0;
        if (!result.ok) return false;
        *out = std::move(result);
        return true;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        S().cover_gen_inflight = 0;
        return false;
      }
      S().cv.wait_until(lock, deadline);
    }
  }

  void FinishCoverHandover() {
    if (!has_dirty) {
      SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                  "[wetpad] cover skipped: stroke drew no pixels");
      PublishCoverOutcome(CoverOutcome::kFailed);
      return;
    }
    int x0 = std::max(0, dirty_x0);
    int y0 = std::max(0, dirty_y0);
    int x1 = std::min(width, dirty_x1);
    int y1 = std::min(height, dirty_y1);
    if (x1 <= x0 || y1 <= y0) {
      SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                  "[wetpad] cover skipped: dirty rect is outside pad");
      PublishCoverOutcome(CoverOutcome::kFailed);
      return;
    }
    const std::uint64_t gen = ++next_cover_gen;
    const int w = x1 - x0;
    const int h = y1 - y0;
    const auto t0 = std::chrono::steady_clock::now();
    {
      std::lock_guard<std::mutex> lock(S().mu);
      S().cover_results.clear();
      S().cover_gen_inflight = gen;
    }
    SDL_Log("[wetpad] handover gen=%llu box=%d,%d %dx%d",
            static_cast<unsigned long long>(gen), x0, y0, w, h);
    if (!RequestJavaCover(gen, x0, y0, w, h)) {
      {
        std::lock_guard<std::mutex> lock(S().mu);
        S().cover_gen_inflight = 0;
      }
      SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                  "[wetpad] cover gen=%llu failed: Java capture request",
                  static_cast<unsigned long long>(gen));
      PublishCoverOutcome(CoverOutcome::kFailed);
      return;
    }
    Shared::CoverPixels capture;
    bool aborted = false;
    const bool got = WaitForCover(gen, &capture, &aborted);
    if (aborted) return;
    if (!got) {
      SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                  "[wetpad] cover gen=%llu failed: capture timeout/error",
                  static_cast<unsigned long long>(gen));
      PublishCoverOutcome(CoverOutcome::kFailed);
      return;
    }
    const auto t_capture = std::chrono::steady_clock::now();
    const bool drew = DrawCoverUnder(capture);
    const auto t_draw = std::chrono::steady_clock::now();
    if (!drew) {
      SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                  "[wetpad] cover gen=%llu failed: GL cover draw",
                  static_cast<unsigned long long>(gen));
      PublishCoverOutcome(CoverOutcome::kFailed);
      return;
    }
    has_cover = true;
    const double capture_ms =
        std::chrono::duration<double, std::milli>(t_capture - t0).count();
    const double draw_ms =
        std::chrono::duration<double, std::milli>(t_draw - t_capture).count();
    SDL_Log("[wetpad] cover gen=%llu ready capture=%.1fms draw=%.1fms",
            static_cast<unsigned long long>(gen), capture_ms, draw_ms);
    PublishCoverOutcome(CoverOutcome::kReady);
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
    has_cover = false;
    has_dirty = false;
    want_hide = false;
    hide_due = false;
    stroke.Clear();
  }

  void FailSession() {
    g_failed.store(true);
    AbortSession(/*clear_after=*/true);
    // The main loop may already be holding a pen-up while waiting for this
    // stroke's cover; always wake it with a failure outcome so it can commit
    // through the fallback path instead of sleeping forever.
    PublishCoverOutcome(CoverOutcome::kFailed);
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
    has_cover = false;
    has_dirty = false;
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

  // The covered pad is an opaque copy of the screen, so it can wait generously
  // for the committed SDL frame to latch before being hidden.
  void ReleaseCovered() {
    if (active) return;
    if (!finished || !has_cover) {
      Detach();
      return;
    }
    want_hide = true;
    if (!hide_due) {
      hide_due = true;
      hide_deadline = std::chrono::steady_clock::now() + kCoveredHideDelay;
    }
  }

  void ProcessSamples(const std::vector<PenSample>& samples) {
    ink::StrokeInputBatch batch;
    bool finish = false;
    for (const PenSample& s : samples) {
      // Samples after this stroke's up/cancel belong to a later stroke (the
      // main loop may have deferred them while the cover was being made).
      if (finish) break;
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
                     "[wetpad] UpdateShape failed: %s", st.ToString().c_str());
        FailSession();
        return;
      }
    }
    DrawDirty(t0);
    if (finish) {
      active = false;
      finished = true;
      LogStroke("end");
      if (want_hide) {
        ScheduleHide();
      } else {
        FinishCoverHandover();
      }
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
    int x1 =
        std::min(stage.x + stage.w, static_cast<int>(std::ceil(right)) + 2);
    int y1 =
        std::min(stage.y + stage.h, static_cast<int>(std::ceil(bottom)) + 2);
    x0 = std::max(x0, 0);
    y0 = std::max(y0, 0);
    x1 = std::min(x1, width);
    y1 = std::min(y1, height);
    if (x1 <= x0 || y1 <= y0) return;

    if (!has_dirty) {
      has_dirty = true;
      dirty_x0 = x0;
      dirty_y0 = y0;
      dirty_x1 = x1;
      dirty_y1 = y1;
    } else {
      dirty_x0 = std::min(dirty_x0, x0);
      dirty_y0 = std::min(dirty_y0, y0);
      dirty_x1 = std::max(dirty_x1, x1);
      dirty_y1 = std::max(dirty_y1, y1);
    }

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
    bool do_release_covered = false;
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
          S().release_covered_requested = false;
          do_abort = true;
        } else {
          if (!S().begins.empty()) begins.swap(S().begins);
          do_detach = S().detach_requested;
          S().detach_requested = false;
          do_release_covered = S().release_covered_requested;
          S().release_covered_requested = false;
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
    if (do_release_covered) ReleaseCovered();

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
      has_cover = false;
      has_dirty = false;
      active = false;
      SDL_Log("[wetpad] pad hidden");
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

std::uint32_t WetPadEventType() {
  std::call_once(g_wetpad_event_once, [] {
    g_wetpad_event.store(static_cast<std::uint32_t>(SDL_RegisterEvents(1)),
                         std::memory_order_release);
  });
  return g_wetpad_event.load(std::memory_order_acquire);
}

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
    S().cover_results.clear();
    S().cover_gen_inflight = 0;
    S().release_covered_requested = false;
    S().detach_requested = false;
  }
  g_cover_outcome.store(0, std::memory_order_release);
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

CoverOutcome WetPadTakeCoverOutcome() {
  return static_cast<CoverOutcome>(
      g_cover_outcome.exchange(0, std::memory_order_acq_rel));
}

void WetPadReleaseAfterCover() {
  std::lock_guard<std::mutex> lock(S().mu);
  if (S().quit) return;
  S().release_covered_requested = true;
  ++S().version;
  S().cv.notify_all();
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
  S().release_covered_requested = false;
  S().cover_results.clear();
  S().cover_gen_inflight = 0;
  ++S().version;
  S().cv.notify_all();
  g_cover_outcome.store(0, std::memory_order_release);
}

bool WetPadFailed() { return g_failed.load(); }

std::uint64_t WetPadPresents() { return g_presents.load(); }

void WetPadNotifySamples() {
  std::lock_guard<std::mutex> lock(S().mu);
  if (S().quit) return;
  ++S().version;
  S().cv.notify_all();
}

void OnNativeCoverPixels(std::uint64_t gen, int x, int y, int w, int h,
                         std::vector<std::uint32_t>&& pixels) {
  std::lock_guard<std::mutex> lock(S().mu);
  if (S().quit || S().cover_gen_inflight != gen) return;
  Shared::CoverPixels result;
  result.gen = gen;
  result.x = x;
  result.y = y;
  result.w = w;
  result.h = h;
  result.ok = true;
  result.pixels = std::move(pixels);
  S().cover_results.push_back(std::move(result));
  ++S().version;
  S().cv.notify_all();
}

void OnNativeCoverFailure(std::uint64_t gen) {
  std::lock_guard<std::mutex> lock(S().mu);
  if (S().quit || S().cover_gen_inflight != gen) return;
  Shared::CoverPixels result;
  result.gen = gen;
  result.ok = false;
  S().cover_results.push_back(std::move(result));
  ++S().version;
  S().cv.notify_all();
}

}  // namespace platform::android

// NotesActivity.nativeWetPadSurface(Surface, SurfaceControl, int, int): the
// whole Java side of the pad is this one callback from the overlay SurfaceView.
extern "C" JNIEXPORT void JNICALL
Java_com_example_handwrittennotes_NotesActivity_nativeWetPadSurface(
    JNIEnv* env, jclass clazz, jobject surface, jobject control, jint width,
    jint height) {
  using namespace platform::android;
  if (env == nullptr) return;
  CacheNotesActivityClass(env, clazz);
  if (g_shutdown.load()) return;
  JavaVM* vm = nullptr;
  if (env->GetJavaVM(&vm) == JNI_OK && vm != nullptr) {
    g_java_vm.store(vm, std::memory_order_release);
  }

  SurfaceApi& api = Api();
  ANativeWindow* window = nullptr;
  ASurfaceControl* ctrl = nullptr;
  if (surface != nullptr && control != nullptr) {
    if (!api.ok) {
      static bool logged = false;
      if (!logged) {
        logged = true;
        SDL_Log(
            "[wetpad] SurfaceControl NDK API unavailable; wet pad disabled");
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

// NotesActivity.nativeWetPadCoverResult(long, Bitmap, int, int): copies the
// captured pixels into native memory and wakes the pad thread. Runs on the
// Java main thread; stale results are discarded by generation.
extern "C" JNIEXPORT void JNICALL
Java_com_example_handwrittennotes_NotesActivity_nativeWetPadCoverResult(
    JNIEnv* env, jclass clazz, jlong gen, jobject bitmap, jint x, jint y) {
  using namespace platform::android;
  if (env == nullptr || bitmap == nullptr) return;
  CacheNotesActivityClass(env, clazz);
  AndroidBitmapInfo info{};
  if (AndroidBitmap_getInfo(env, bitmap, &info) != 0 ||
      info.format != ANDROID_BITMAP_FORMAT_RGBA_8888 || info.width == 0 ||
      info.height == 0) {
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[wetpad] cover bitmap has unsupported format=%d",
                static_cast<int>(info.format));
    OnNativeCoverFailure(static_cast<std::uint64_t>(gen));
    return;
  }
  const int w = static_cast<int>(info.width);
  const int h = static_cast<int>(info.height);
  std::vector<std::uint32_t> pixels(static_cast<std::size_t>(w) * h);
  void* addr = nullptr;
  if (AndroidBitmap_lockPixels(env, bitmap, &addr) != 0 || addr == nullptr) {
    OnNativeCoverFailure(static_cast<std::uint64_t>(gen));
    return;
  }
  const auto* src = static_cast<const std::uint8_t*>(addr);
  for (int row = 0; row < h; ++row) {
    std::memcpy(pixels.data() + static_cast<std::size_t>(row) * w,
                src + static_cast<std::size_t>(row) * info.stride,
                static_cast<std::size_t>(w) * 4);
  }
  AndroidBitmap_unlockPixels(env, bitmap);
  OnNativeCoverPixels(static_cast<std::uint64_t>(gen), static_cast<int>(x),
                      static_cast<int>(y), w, h, std::move(pixels));
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_handwrittennotes_NotesActivity_nativeWetPadCoverFailed(
    JNIEnv* env, jclass clazz, jlong gen) {
  using namespace platform::android;
  CacheNotesActivityClass(env, clazz);
  OnNativeCoverFailure(static_cast<std::uint64_t>(gen));
}

#endif  // __ANDROID__
