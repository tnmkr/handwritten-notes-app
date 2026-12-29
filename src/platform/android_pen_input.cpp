#include "platform/android_pen_input.h"

#ifdef __ANDROID__

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_log.h>
#include <SDL3/SDL_system.h>
#include <SDL3/SDL_timer.h>
#include <jni.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

#include "platform/android_wet_pad.h"

namespace platform::android {
namespace {

// MotionEvent constants (android.view.MotionEvent).
constexpr int kToolTypeEraser = 4;
constexpr int kActionDown = 0;
constexpr int kActionUp = 1;
constexpr int kActionMove = 2;
constexpr int kActionCancel = 3;
constexpr int kActionPointerDown = 5;
constexpr int kActionPointerUp = 6;
constexpr int kActionHoverMove = 7;
constexpr int kActionHoverEnter = 9;
constexpr int kActionHoverExit = 10;

// Historical samples have no public per-sample timestamps. When an event
// carries history we interpolate their times between the previous touch event
// and this event's time; if that span is unusable we assume a 4 ms cadence.
constexpr double kFallbackHistorySpacingMs = 4.0;

// Samples kept for the wet-ink pad's sequence cursor (~34 s at 240 Hz). The
// pad attaches within one main-loop iteration of pen-down, so a cursor is
// normally only a handful of samples behind the log head.
constexpr std::size_t kHistoryLimit = 8192;

struct JniCache {
  bool initialized = false;
  bool event_methods_ok = false;

  jclass motion_event_class = nullptr;
  jmethodID get_action_masked = nullptr;
  jmethodID get_event_time = nullptr;
  jmethodID get_history_size = nullptr;
  jmethodID get_tool_type = nullptr;
  jmethodID get_x = nullptr;
  jmethodID get_y = nullptr;
  jmethodID get_pressure = nullptr;
  jmethodID get_hist_x = nullptr;
  jmethodID get_hist_y = nullptr;
  jmethodID get_hist_pressure = nullptr;

  jclass system_clock_class = nullptr;
  jmethodID uptime_millis = nullptr;
};

JniCache g_jni;

struct StoredSample {
  std::uint64_t seq = 0;
  PenSample sample;
};

std::mutex g_mutex;  // guards the shared log and the main-loop queue
std::deque<StoredSample> g_history;
std::vector<PenSample> g_main_pending;
std::uint64_t g_next_seq = 1;

bool g_have_mono_base = false;
std::int64_t g_mono_base_ns = 0;  // CLOCK_MONOTONIC ns - SDL tick ns

// Previous real touch event time (uptime ms) for interpolating history.
double g_prev_touch_event_ms = -1.0;
int g_logged_events = 0;  // first few events: report dispatch age

std::once_flag g_event_once;
Uint32 g_pen_event = 0;

jmethodID FindMethod(JNIEnv* env, jclass cls, const char* name,
                     const char* signature) {
  jmethodID id = env->GetMethodID(cls, name, signature);
  if (id == nullptr && env->ExceptionCheck()) env->ExceptionClear();
  return id;
}

jmethodID FindStaticMethod(JNIEnv* env, jclass cls, const char* name,
                           const char* signature) {
  jmethodID id = env->GetStaticMethodID(cls, name, signature);
  if (id == nullptr && env->ExceptionCheck()) env->ExceptionClear();
  return id;
}

bool EnsureJniLocked(JNIEnv* env) {
  if (g_jni.initialized) return g_jni.event_methods_ok;
  g_jni.initialized = true;

  jclass motion_event = env->FindClass("android/view/MotionEvent");
  if (motion_event == nullptr) {
    if (env->ExceptionCheck()) env->ExceptionClear();
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[pen] MotionEvent class not found; falling back to SDL pen");
    return false;
  }
  g_jni.motion_event_class =
      static_cast<jclass>(env->NewGlobalRef(motion_event));
  env->DeleteLocalRef(motion_event);

  g_jni.get_action_masked =
      FindMethod(env, g_jni.motion_event_class, "getActionMasked", "()I");
  g_jni.get_event_time =
      FindMethod(env, g_jni.motion_event_class, "getEventTime", "()J");
  g_jni.get_history_size =
      FindMethod(env, g_jni.motion_event_class, "getHistorySize", "()I");
  g_jni.get_tool_type =
      FindMethod(env, g_jni.motion_event_class, "getToolType", "(I)I");
  g_jni.get_x = FindMethod(env, g_jni.motion_event_class, "getX", "(I)F");
  g_jni.get_y = FindMethod(env, g_jni.motion_event_class, "getY", "(I)F");
  g_jni.get_pressure =
      FindMethod(env, g_jni.motion_event_class, "getPressure", "(I)F");
  g_jni.get_hist_x =
      FindMethod(env, g_jni.motion_event_class, "getHistoricalX", "(II)F");
  g_jni.get_hist_y =
      FindMethod(env, g_jni.motion_event_class, "getHistoricalY", "(II)F");
  g_jni.get_hist_pressure = FindMethod(env, g_jni.motion_event_class,
                                       "getHistoricalPressure", "(II)F");

  jclass system_clock = env->FindClass("android/os/SystemClock");
  if (system_clock != nullptr) {
    g_jni.system_clock_class =
        static_cast<jclass>(env->NewGlobalRef(system_clock));
    g_jni.uptime_millis =
        FindStaticMethod(env, g_jni.system_clock_class, "uptimeMillis", "()J");
    env->DeleteLocalRef(system_clock);
  } else if (env->ExceptionCheck()) {
    env->ExceptionClear();
  }

  g_jni.event_methods_ok =
      g_jni.get_action_masked != nullptr && g_jni.get_event_time != nullptr &&
      g_jni.get_history_size != nullptr && g_jni.get_tool_type != nullptr &&
      g_jni.get_x != nullptr && g_jni.get_y != nullptr &&
      g_jni.get_pressure != nullptr && g_jni.get_hist_x != nullptr &&
      g_jni.get_hist_y != nullptr && g_jni.get_hist_pressure != nullptr &&
      g_jni.system_clock_class != nullptr && g_jni.uptime_millis != nullptr;
  if (!g_jni.event_methods_ok) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[pen] MotionEvent accessors incomplete; falling back to SDL");
    return false;
  }
  return true;
}

// uptimeMillis (ms) -> SDL tick nanoseconds for this event batch.
struct TimeMap {
  std::int64_t uptime_to_mono_ns = 0;
  std::int64_t mono_base_ns = 0;
  std::int64_t uptime_now_ms = 0;

  std::uint64_t ToSdlNs(double uptime_ms) const {
    const double mono =
        uptime_ms * 1e6 + static_cast<double>(uptime_to_mono_ns);
    const double sdl = mono - static_cast<double>(mono_base_ns);
    return sdl > 0.0 ? static_cast<std::uint64_t>(sdl) : 0;
  }
};

bool MakeTimeMapLocked(JNIEnv* env, TimeMap* out) {
  timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return false;
  const std::int64_t mono_now =
      static_cast<std::int64_t>(ts.tv_sec) * 1'000'000'000LL +
      static_cast<std::int64_t>(ts.tv_nsec);
  const jlong uptime_now_ms =
      env->CallStaticLongMethod(g_jni.system_clock_class, g_jni.uptime_millis);
  if (env->ExceptionCheck()) {
    env->ExceptionClear();
    return false;
  }
  if (!g_have_mono_base) {
    g_mono_base_ns = mono_now - static_cast<std::int64_t>(SDL_GetTicksNS());
    g_have_mono_base = true;
  }
  out->uptime_to_mono_ns =
      mono_now - static_cast<std::int64_t>(uptime_now_ms) * 1'000'000LL;
  out->mono_base_ns = g_mono_base_ns;
  out->uptime_now_ms = static_cast<std::int64_t>(uptime_now_ms);
  return true;
}

// --- unbuffered stylus dispatch (thin JNI call on SDLSurface) ---------------

struct UnbufferedJni {
  jobject view = nullptr;  // global ref to SDLActivity.mSurface (an SDLSurface)
  jmethodID request_unbuffered = nullptr;
  bool failed = false;
  bool logged_on = false;
};

UnbufferedJni g_unbuffered;
std::mutex g_unbuffered_mutex;

UnbufferedJni& EnsureUnbufferedView(JNIEnv* env) {
  std::lock_guard<std::mutex> lock(g_unbuffered_mutex);
  if (g_unbuffered.view != nullptr || g_unbuffered.failed) return g_unbuffered;

  jclass activity = env->FindClass("org/libsdl/app/SDLActivity");
  if (activity == nullptr) {
    if (env->ExceptionCheck()) env->ExceptionClear();
    g_unbuffered.failed = true;
    return g_unbuffered;
  }
  jfieldID surface_field = env->GetStaticFieldID(activity, "mSurface",
                                                 "Lorg/libsdl/app/SDLSurface;");
  if (surface_field == nullptr) {
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(activity);
    g_unbuffered.failed = true;
    return g_unbuffered;
  }
  jobject view = env->GetStaticObjectField(activity, surface_field);
  env->DeleteLocalRef(activity);
  if (view == nullptr) {
    if (env->ExceptionCheck()) env->ExceptionClear();
    return g_unbuffered;  // not created yet; retry on a later stroke
  }

  jclass view_class = env->FindClass("android/view/View");
  jmethodID method = nullptr;
  if (view_class != nullptr) {
    method = env->GetMethodID(view_class, "requestUnbufferedDispatch", "(I)V");
    if (method == nullptr && env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(view_class);
  } else if (env->ExceptionCheck()) {
    env->ExceptionClear();
  }
  if (method == nullptr) {
    env->DeleteLocalRef(view);
    g_unbuffered.failed = true;
    return g_unbuffered;
  }
  g_unbuffered.view = env->NewGlobalRef(view);
  env->DeleteLocalRef(view);
  g_unbuffered.request_unbuffered = method;
  return g_unbuffered;
}

}  // namespace

Uint32 PenEventType() {
  std::call_once(g_event_once, [] {
    g_pen_event = static_cast<Uint32>(SDL_RegisterEvents(1));
  });
  return g_pen_event;
}

bool DrainPenInput(PenInputBatch* out) {
  std::lock_guard<std::mutex> lock(g_mutex);
  out->samples.clear();
  if (g_main_pending.empty()) return false;
  out->samples.swap(g_main_pending);
  return true;
}

bool ReadPenSamplesFrom(std::uint64_t* cursor, std::size_t max_count,
                        std::vector<PenSample>* out, bool* lost) {
  std::lock_guard<std::mutex> lock(g_mutex);
  out->clear();
  if (lost != nullptr) *lost = false;
  if (g_history.empty()) return false;
  if (*cursor < g_history.front().seq) {
    if (lost != nullptr) *lost = true;
    return false;
  }
  auto it = std::lower_bound(g_history.begin(), g_history.end(), *cursor,
                             [](const StoredSample& entry, std::uint64_t seq) {
                               return entry.seq < seq;
                             });
  while (it != g_history.end() && out->size() < max_count) {
    out->push_back(it->sample);
    *cursor = it->seq + 1;
    ++it;
  }
  return !out->empty();
}

void SetUnbufferedStylus(bool enabled) {
  JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
  if (env == nullptr) return;
  UnbufferedJni& u = EnsureUnbufferedView(env);
  if (u.view == nullptr || u.request_unbuffered == nullptr) return;
  // InputDevice.SOURCE_STYLUS = 0x4002, SOURCE_CLASS_NONE = 0.
  env->CallVoidMethod(u.view, u.request_unbuffered, enabled ? 0x4002 : 0);
  if (env->ExceptionCheck()) {
    env->ExceptionClear();
    return;
  }
  if (enabled && !u.logged_on) {
    u.logged_on = true;
    SDL_Log("[pen] unbuffered stylus dispatch enabled");
  }
}

}  // namespace platform::android

// Implemented for SDLActivity.onNativeStylusEvent(MotionEvent, int): the only
// Java-side hook of the native stylus pipeline. Returning true consumes the
// event (SDL's Java pen path is skipped); false falls back to SDL's
// onNativePen.
extern "C" JNIEXPORT jboolean JNICALL
Java_org_libsdl_app_SDLActivity_onNativeStylusEvent(JNIEnv* env, jclass,
                                                    jobject event,
                                                    jint pointer_index) {
  using namespace platform::android;
  if (event == nullptr) return JNI_FALSE;

  bool notify_pad = false;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (env == nullptr || !EnsureJniLocked(env)) return JNI_FALSE;

    const jint action = env->CallIntMethod(event, g_jni.get_action_masked);
    const jlong event_time_ms =
        env->CallLongMethod(event, g_jni.get_event_time);
    const jint tool_type =
        env->CallIntMethod(event, g_jni.get_tool_type, pointer_index);
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      return JNI_FALSE;
    }

    PenPhase phase;
    bool touch_event = true;
    switch (action) {
      case kActionDown:
      case kActionPointerDown:
        phase = PenPhase::kDown;
        break;
      case kActionMove:
        phase = PenPhase::kMove;
        break;
      case kActionUp:
      case kActionPointerUp:
        phase = PenPhase::kUp;
        break;
      case kActionCancel:
        phase = PenPhase::kCancel;
        break;
      case kActionHoverEnter:
        phase = PenPhase::kHoverEnter;
        touch_event = false;
        break;
      case kActionHoverMove:
        phase = PenPhase::kHoverMove;
        touch_event = false;
        break;
      case kActionHoverExit:
        phase = PenPhase::kHoverExit;
        touch_event = false;
        break;
      default:
        // Buttons and other stylus actions are consumed but otherwise ignored.
        return JNI_TRUE;
    }
    const bool eraser = tool_type == kToolTypeEraser;

    TimeMap times;
    if (!MakeTimeMapLocked(env, &times)) return JNI_TRUE;
    const double event_ms = static_cast<double>(event_time_ms);

    // Diagnostic: how old the newest MotionEvent sample already is when the
    // Java hook receives it (input dispatch latency before our code runs).
    const jint history = env->CallIntMethod(event, g_jni.get_history_size);
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      return JNI_TRUE;
    }
    if (g_logged_events < 8) {
      ++g_logged_events;
      SDL_Log("[pen] event action=%d age=%.1fms history=%d",
              static_cast<int>(action),
              static_cast<double>(times.uptime_now_ms - event_time_ms),
              static_cast<int>(history));
    }

    double last_pushed_ms = -1.0;
    auto push_sample = [&](double time_ms, float x, float y, float pressure,
                           PenPhase sample_phase) {
      if (last_pushed_ms >= 0.0 && time_ms <= last_pushed_ms) {
        time_ms = last_pushed_ms + 0.001;
      }
      last_pushed_ms = time_ms;
      PenSample sample;
      sample.seq = g_next_seq++;
      sample.timestamp_ns = times.ToSdlNs(time_ms);
      sample.x = x;
      sample.y = y;
      sample.pressure = pressure;
      sample.phase = sample_phase;
      sample.eraser = eraser;
      g_main_pending.push_back(sample);
      g_history.push_back(StoredSample{sample.seq, sample});
      while (g_history.size() > kHistoryLimit) g_history.pop_front();
    };

    // Historical samples only exist on MOVE events; interpolate their times
    // between the previous touch event and this one.
    if (phase == PenPhase::kMove && history > 0) {
      const double prev_ms = g_prev_touch_event_ms;
      const double span =
          (prev_ms >= 0.0 && event_ms > prev_ms && event_ms - prev_ms <= 40.0)
              ? event_ms - prev_ms
              : -1.0;
      for (jint h = 0; h < history; ++h) {
        double t_ms;
        if (span > 0.0) {
          t_ms = prev_ms + span * static_cast<double>(h + 1) /
                               static_cast<double>(history + 1);
        } else {
          t_ms = event_ms -
                 static_cast<double>(history - h) * kFallbackHistorySpacingMs;
          if (prev_ms >= 0.0 && t_ms < prev_ms) t_ms = prev_ms;
        }
        const float x = static_cast<float>(
            env->CallFloatMethod(event, g_jni.get_hist_x, pointer_index, h));
        const float y = static_cast<float>(
            env->CallFloatMethod(event, g_jni.get_hist_y, pointer_index, h));
        const float p = static_cast<float>(env->CallFloatMethod(
            event, g_jni.get_hist_pressure, pointer_index, h));
        if (env->ExceptionCheck()) {
          env->ExceptionClear();
          break;
        }
        push_sample(t_ms, x, y, p, phase);
      }
    }

    const float cx = static_cast<float>(
        env->CallFloatMethod(event, g_jni.get_x, pointer_index));
    const float cy = static_cast<float>(
        env->CallFloatMethod(event, g_jni.get_y, pointer_index));
    const float cp = static_cast<float>(
        env->CallFloatMethod(event, g_jni.get_pressure, pointer_index));
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      return JNI_TRUE;
    }
    push_sample(event_ms, cx, cy, cp, phase);
    notify_pad = true;

    if (touch_event) {
      if (phase == PenPhase::kUp || phase == PenPhase::kCancel) {
        g_prev_touch_event_ms = -1.0;
      } else {
        g_prev_touch_event_ms = event_ms;
      }
    }
  }

  SDL_Event wake;
  SDL_zero(wake);
  wake.type = PenEventType();
  SDL_PushEvent(&wake);
  if (notify_pad) WetPadNotifySamples();
  return JNI_TRUE;
}

#endif  // __ANDROID__
