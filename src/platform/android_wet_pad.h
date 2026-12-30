#pragma once

#ifdef __ANDROID__

#include <cstdint>

#include "ink/brush/brush.h"
#include "ui/rect.h"

namespace platform::android {

// Front-buffered wet-ink overlay ("wet pad") for Android.
//
// A thin Java overlay SurfaceView (NotesActivity) provides a transparent
// Surface + SurfaceControl. This module owns the rest in C++: a dedicated
// thread with its own EGL context creates a single-buffered window surface
// (EGL_KHR_mutable_render_buffer + EGL_ANDROID_front_buffer_auto_refresh), and
// draws the active Ink stroke straight into the buffer being scanned out with
// glFlush() -- no eglSwapBuffers, no BufferQueue and no SurfaceFlinger latch.
// The main loop still builds the canonical Ink stroke and commits it at pen-up.
//
// Atomic pen-up handover: at pen-up the pad freezes the stroke, copies the SDL
// surface under it through a PixelCopy bridge, and draws that capture *behind*
// the existing ink in one front-buffer present. The pad region is then an
// opaque copy of the screen, so the main loop can commit and swap the canonical
// stroke underneath and hide the pad later without a gap or doubled edges. If
// the capture fails, the main loop falls back to the timed freeze/hide path.

// Starts the pad thread (idempotent). Returns false if disabled/unavailable.
void WetPadInit();

// Stops the pad thread and releases all EGL/NDK resources.
void WetPadShutdown();

// True when an EGL single-buffered surface is ready on a surface matching the
// main window. Thread-safe.
bool WetPadReady();

// Attaches the pad to a new stroke. `start_seq` is the sequence number of the
// stroke's pen-down sample in the shared input log; the pad thread reads the
// stroke's samples from there on its own. `stage` is the workbench stage rect
// in window pixels; `window_w/h` are the SDL window pixel dimensions that the
// overlay surface must match. Returns false if not ready.
bool WetPadAttachStroke(std::uint64_t start_seq, const ink::Brush& brush,
                        const Recti& stage, int window_w, int window_h);

// Result of the cover capture for a finished pad stroke. kReady means the
// opaque cover is on the front buffer and the main loop may commit and swap the
// canonical stroke; kFailed means the timed fallback must be used.
enum class CoverOutcome : std::uint8_t { kNone, kReady, kFailed };

// SDL user event pushed when the pad has a cover outcome for the main loop.
std::uint32_t WetPadEventType();

// Returns and clears the pending cover outcome. Ignore stale events when the
// main loop is not waiting for a handover.
CoverOutcome WetPadTakeCoverOutcome();

// Called after swapping a frame committed beneath a covered pad. The pad is
// opaque, so it can wait long enough for the frame to latch before hiding.
void WetPadReleaseAfterCover();

// Fallback handover, called after swapping the frame that commits the stroke
// when no opaque cover was captured. The pad shows the frozen stroke for about
// one refresh period and then hides and clears (brief doubled-AA fallback).
void WetPadDetachAfterPresent();

// Abandons the current pad stroke immediately (clear, background, resize...).
void WetPadAbort();

// True when the last attached stroke could not be shown by the pad (surface
// lost, EGL error, sample log overrun); the main loop should fall back to
// drawing the active stroke in the main window.
bool WetPadFailed();

// Number of front-buffer presents (glFlush + frame updates) since init.
std::uint64_t WetPadPresents();

// Called from the stylus hook (Java UI thread) after samples were appended to
// the input log. Wakes the pad thread only while a pad stroke may be active.
void WetPadNotifySamples();

}  // namespace platform::android

#endif  // __ANDROID__
