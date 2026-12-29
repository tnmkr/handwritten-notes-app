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
// The main loop still builds the canonical Ink stroke and commits it at pen-up;
// the pad keeps the last wet pixels visible until the committed frame has been
// swapped, then hides itself (see WetPadDetachAfterPresent()).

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

// Called by the main loop right after it swapped the frame that commits the
// stroke. The pad keeps showing the frozen stroke for about one refresh period
// (so the committed frame is latched under it) and then hides and clears.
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
