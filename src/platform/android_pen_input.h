#pragma once

#ifdef __ANDROID__

#include <SDL3/SDL_stdinc.h>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace platform::android {

// Native Android stylus input pipeline. The (thin) Java hook in SDLSurface /
// SDLControllerManager forwards raw stylus MotionEvents to
// SDLActivity.onNativeStylusEvent(), implemented in android_pen_input.cpp:
//   * every historical + current sample is read via JNI, stamped with the real
//     MotionEvent event time (converted to SDL's tick timebase) and appended to
//     the shared sample log;
//   * the main loop drains new samples through DrainPenInput() (woken by an SDL
//     user event) and the front-buffered wet-ink pad reads the same log with
//     its own sequence cursor, so raw stylus samples never wait on the main
//     loop's swap when the pad owns the active stroke.

enum class PenPhase : std::uint8_t {
  kHoverEnter,
  kHoverMove,
  kHoverExit,
  kDown,
  kMove,
  kUp,
  kCancel,
};

struct PenSample {
  std::uint64_t seq = 0;           // monotonic across the whole process
  std::uint64_t timestamp_ns = 0;  // SDL tick timebase (from MotionEvent time)
  float x = 0.0f;                  // MotionEvent surface pixel coordinates
  float y = 0.0f;
  float pressure = 0.0f;
  PenPhase phase = PenPhase::kMove;
  bool eraser = false;
};

struct PenInputBatch {
  std::vector<PenSample> samples;
};

// SDL user event type pushed after new stylus input was queued.
Uint32 PenEventType();

// Moves newly queued samples into `out.samples`. Returns true when non-empty.
bool DrainPenInput(PenInputBatch* out);

// Reads samples with seq >= *cursor (at most `max_count`) from the shared
// sample log and advances *cursor past the last returned sample. Returns false
// when no samples were available. Sets *lost = true if the log no longer holds
// *cursor (the cursor fell behind the retained window).
bool ReadPenSamplesFrom(std::uint64_t* cursor, std::size_t max_count,
                        std::vector<PenSample>* out, bool* lost);

// Toggles View.requestUnbufferedDispatch(SOURCE_STYLUS / SOURCE_CLASS_NONE)
// on the SDL surface view. Thin JNI call; safe from the native main thread.
void SetUnbufferedStylus(bool enabled);

}  // namespace platform::android

#endif  // __ANDROID__
