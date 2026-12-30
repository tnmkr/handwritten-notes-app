# Android native stylus input and front-buffered wet-ink pad

This note documents the Android-only changes for the low-latency pen work:
a native stylus input hook, unbuffered stylus dispatch, and a front-buffered
wet-ink overlay ("wet pad") that draws the active stroke straight into the
buffer being scanned out. Everything is C++ behind a very thin Java shell: **no
Kotlin is added**, there is no androidx input/motion-prediction dependency and
no `androidx.ink` dependency. The pad renders with the same Ink renderer and
brushes as the main canvas; the only Android-platform pieces are the surface
plumbing, unbuffered dispatch, visibility transactions and a small `PixelCopy`
bridge for the opaque pen-up cover.

This supersedes the earlier attempted native-input/prediction design: there is
**no stroke prediction** here (`--predict` keeps its old experimental meaning
and stays off) because the benchmark app (`shardulvs/xnotes-android`) reaches
its latency without prediction, using a front-buffered wet layer and unbuffered
stylus dispatch.

## 1. Java changes (thin shell only)

All files are under `android/app/src/main/java/`. No Kotlin file exists in the
app; `AndroidManifest.xml`, `build.gradle`, and `res/` are unchanged.

| File | Change | Why |
| --- | --- | --- |
| `org/libsdl/app/SDLActivity.java` | One native declaration: `public static native boolean onNativeStylusEvent(MotionEvent event, int pointerIndex);` | Single JNI entry point for raw stylus `MotionEvent`s. Implemented in C++ as `Java_org_libsdl_app_SDLActivity_onNativeStylusEvent`. Returning `false` falls back to SDL's own `onNativePen` path. |
| `org/libsdl/app/SDLSurface.java` | In `onTouch`, the `TOOL_TYPE_STYLUS` / `TOOL_TYPE_ERASER` branch is wrapped in `if (!SDLActivity.onNativeStylusEvent(event, i)) { ...existing SDL pen path... }`. | Forwards touch-phase stylus events (`DOWN` / `MOVE` / `UP` / `CANCEL`) raw to C++. Hover and finger paths are untouched. |
| `org/libsdl/app/SDLControllerManager.java` | In `SDLGenericMotionListener_API14.onGenericMotion`, the stylus/eraser hover branch first calls `SDLActivity.onNativeStylusEvent(event, i)`; if true, sets `consumed = true`, otherwise runs the existing SDL hover code. | Hover (`HOVER_ENTER` / `HOVER_MOVE` / `HOVER_EXIT`) goes through the same native path so RmlUi hover still works. |
| `com/example/handwrittennotes/NotesActivity.java` | 1. Overrides `onCreate`: on API 34+ adds a `WetPadView` (private static inner class extending `SurfaceView`) on top of SDL's content view with `MATCH_PARENT` layout params.<br>2. `WetPadView` sets `setZOrderMediaOverlay(true)`, non-clickable/non-focusable, transparent background, `PixelFormat.TRANSLUCENT`, and overrides `onTouchEvent` / `onHoverEvent` to return `false` so input falls through to SDL's surface.<br>3. Its `SurfaceHolder.Callback` forwards `holder.getSurface()`, `getSurfaceControl()`, `getWidth()`, `getHeight()` to `nativeWetPadSurface(Surface, SurfaceControl, int, int)` on `surfaceCreated`/`surfaceChanged` and `(null, null, 0, 0)` on `surfaceDestroyed`.<br>4. One native declaration: `private static native void nativeWetPadSurface(...)`.<br>5. Static `requestWetPadCover(gen, x, y, w, h)` helper: posts to the main looper, allocates an `ARGB_8888` bitmap and calls `PixelCopy.request(SDLActivity.getNativeSurface(), srcRect, ...)`, forwarding success/failure to `nativeWetPadCoverResult` / `nativeWetPadCoverFailed`. | Gives C++ a transparent overlay surface for the front-buffered pad and a `SurfaceControl` handle for hiding/showing its layer, plus the SDL-surface snapshot needed to make the pen-up cover opaque. No drawing, EGL, input, timeout or handover state logic lives in Java. On API < 34 the overlay is not created and the pad falls back to the main canvas path. |

Why API 34+ for the overlay: hiding/showing the pad layer uses the NDK
`ASurfaceControl_fromJava`, which is available from API 34. All drawing and
EGL logic is C++ (`src/platform/android_wet_pad.cpp`), and the
`ASurfaceControl*` functions are resolved with `dlopen`/`dlsym` at runtime so
`libmain.so` still loads on API 26 devices where the pad is simply inactive.

Existing `NotesActivity` methods (`getArguments` for `--es app_args`,
`requestHighestRefreshRate`) are unchanged.

## 2. Native C++ files added

### 2.1 `src/platform/android_pen_input.{h,cpp}`

- **JNI hook** `Java_org_libsdl_app_SDLActivity_onNativeStylusEvent(...)`:
  - Lazily caches `android.view.MotionEvent` accessors
    (`getActionMasked`, `getEventTime`, `getHistorySize`, `getToolType`,
    `getX/Y/Pressure`, `getHistoricalX/Y/Pressure`) and
    `android.os.SystemClock.uptimeMillis`.
  - Reads **every historical sample plus the current sample** on `MOVE`
    events (historical times are interpolated between the previous touch event
    and this event; 4 ms fallback spacing when that span is unusable).
  - Converts `MotionEvent.getEventTime()` (uptime ms) to SDL tick nanoseconds
    with a per-process `CLOCK_MONOTONIC`/`SDL_GetTicksNS` base, so timestamps
    are real driver event times instead of SDL receipt times.
  - Assigns a process-wide monotonic `seq` to each `PenSample` and appends it
    to a shared history log (8192 samples, ~34 s at 240 Hz) and to the main
    loop queue. A microsecond timestamp clamp (`+0.001 ms`) keeps samples from
    one batch strictly ordered.
  - Pushes one registered SDL user event (`PenEventType()`) and calls
    `WetPadNotifySamples()` when a pad stroke may be active.
  - Logs the first eight stylus events with real dispatch age:
    `[pen] event action=0 age=3.0ms history=0`.
- **`DrainPenInput`** moves queued samples for the main loop.
- **`ReadPenSamplesFrom(cursor, max, out, lost)`** lets the pad thread consume
  the same log with its own sequence cursor (`cursor >= history.front().seq`
  is checked; an overrun sets `lost` so the pad falls back).
- **`SetUnbufferedStylus(bool)`**: thin JNI call on
  `SDLActivity.mSurface` (`View.requestUnbufferedDispatch`) with
  `InputDevice.SOURCE_STYLUS` (`0x4002`) or `SOURCE_CLASS_NONE` (`0`). Caches a
  global ref to the SDL surface view and the `View` method ID on first use.
  Logs `[pen] unbuffered stylus dispatch enabled` once.

### 2.2 `src/platform/android_wet_pad.{h,cpp}`

The wet pad is a dedicated C++ thread with its own EGL context and Ink
renderer. It never touches SDL's GL context.

- **Surface setup**: on the overlay `Surface` callback, obtains an
  `ANativeWindow` (`ANativeWindow_fromSurface`) and an `ASurfaceControl`
  (`ASurfaceControl_fromJava`, dynamically loaded), creates an EGL display,
  and chooses a config with
  `EGL_SURFACE_TYPE = EGL_WINDOW_BIT | EGL_MUTABLE_RENDER_BUFFER_BIT_KHR`,
  ES3 renderable, RGBA8 and stencil 8 (verified on the test tablet: 1 config).
  It then:
  - sets `EGL_RENDER_BUFFER = EGL_SINGLE_BUFFER`, enables
    `EGL_FRONT_BUFFER_AUTO_REFRESH_ANDROID`, clears, does the one transition
    `eglSwapBuffers`, and reads the mode back with `eglQuerySurface`
    (`single=1` is required; otherwise the pad stays disabled);
  - creates a per-context `ink::rendering::opengl::OpenGlRenderer` with shader
    anti-aliasing (`sample_count = nullopt`, stencil available), compiles a
    small cover shader for the handover underlay, and pre-warms Ink with a
    throwaway stroke while hidden;
  - hides its layer initially through
    `ASurfaceTransaction_setVisibility(HIDE)` and leaves auto-refresh off while
    idle.
- **Stroke attachment**: main calls `WetPadAttachStroke(start_seq, brush,
  stage, window_w, window_h)`. The pad thread checks that its single-buffered
  surface matches the window pixel size, makes the layer visible, and reads
  samples from `start_seq` onward with `ReadPenSamplesFrom`. If the layer is
  still visible from a previous stroke it keeps those pixels and draws the new
  stroke over them (no wipe of a visible front buffer); if hidden it clears
  the surface transparent, enables auto-refresh and shows the layer.
- **Per-frame rendering** (own Ink `InProgressStroke`):
  - drains up to 256 new samples at once, builds one `StrokeInputBatch`
    (stage-relative positions, real elapsed times, clamped pressure), calls
    `EnqueueInputs(batch, {})`, then `UpdateShape(now)` once per batch (or up
    to 8 iterations + `FinishInputs()` on `UP`/`CANCEL`).
  - renders only `stroke.GetUpdatedRegion()`: converts the Ink envelope to a
    window-pixel rect, expands by 2 px, intersects with the stage rect and
    surface, then enables `GL_SCISSOR_TEST` for that rect, clears it to
    transparent `(0,0,0,0)` (colour + stencil), draws the active stroke with
    `object_to_canvas = translate(stage.x, stage.y)` and full-surface NDC, and
    calls `glFlush()`. No `eglSwapBuffers` happens per frame. The updated
    region is reset after each draw, and the union of all drawn rects is kept
    for the pen-up cover. This means every present repaints every changed pixel
    from geometry, so retracting or changing tail geometry is correct without
    copying old pixels forward.
  - if `ChangesWithTime()`/`NeedsUpdate()` remains true, wakes itself every
    8 ms for time-dependent brush animation.
- **Pen-up handover (opaque cover)**: when the pad reads `UP`/`CANCEL` it
  finishes the shape, freezes and clips the stroke's dirty-union box, and asks
  Java (via JNI on the pad thread) to `PixelCopy` that rectangle of the **SDL
  surface** (`SDLActivity.getNativeSurface()`, which excludes the pad overlay)
  into an `ARGB_8888` bitmap. The Java callback copies the pixels into native
  memory and wakes the pad thread. The pad uploads the rectangle as a texture
  and draws it *under* the existing ink with destination-over blending
  (`GL_ONE_MINUS_DST_ALPHA, GL_ONE` on colour and alpha; shader alpha `1.0`)
  in one `glFlush()`. The pad region is now an opaque copy of what was already
  on screen. The pad publishes `CoverOutcome::kReady` via a registered SDL user
  event (`WetPadEventType`); the main loop then commits, draws and swaps the
  canonical Ink stroke underneath, and calls `WetPadReleaseAfterCover()`. The
  pad stays put for a `60 ms` opaque settle delay (invisible because its pixels
  already match the pre-commit composite, but long enough for the SDL frame to
  latch), then disables auto-refresh, hides the layer with a `SurfaceControl`
  transaction and clears the hidden surface. Hiding can no longer blink or
  double-composite: the background under the ink is already part of the pad's
  pixels.
- **Handover failure / timed fallback**: `PixelCopy` has a `120 ms` timeout and
  captures are generation-tagged; stale callbacks are ignored. Empty/invalid
  boxes, allocation/PixelCopy failures, GL cover errors or timeouts publish
  `CoverOutcome::kFailed`. The main loop then commits and swaps normally and
  calls `WetPadDetachAfterPresent()`; that legacy path freezes the pad for
  `20 ms` and hides it, retaining the old brief doubled-AA edge rather than
  ever dropping a stroke.
- **Abort / fallback**: `WetPadAbort()` bumps an abort generation, clears
  queued attaches and tells the pad thread to hide and clear immediately.
  EGL/surface loss, sample-log overrun, `EnqueueInputs`/`UpdateShape`/`Draw`
  errors set `WetPadFailed()`; the main loop notices on the next pen sample and
  switches back to drawing the active stroke in the main canvas.
- **Surface lifecycle**: `surfaceChanged` posts a new surface generation;
  the pad thread destroys and recreates its EGL surface/context (single-buffer
  surfaces never pick up a resize on swap), resets readiness and applies a
  hide to the new layer. `surfaceDestroyed` passes a null surface and tears
  EGL down. `WetPadShutdown()` joins the thread on app exit.
- **Diagnostics**: `[wetpad] surface ready WxH single=1`, and for the first
  8 strokes (then every 50th):
  `[wetpad] end stroke=N samples=S presents=P draw=avg/maxms`.
  Handover logs `[wetpad] handover gen=G box=x,y WxH`,
  `[wetpad] cover gen=G ready capture=...ms draw=...ms`, and
  `[wetpad] pad hidden`; cover failures log the failed stage (`Java capture
  request`, `capture timeout/error`, or `GL cover draw`).

### 2.3 Main loop and canvas integration

- `src/main.cpp`:
  - New options: `--wet-pad` (default on for Android, off on desktop),
    `--no-wet-pad`, and `--unbuffered-pen` (A/B: request unbuffered dispatch
    for every canvas stylus stroke even without the pad; default off because it
    hurts on the swapped main path, see measurements).
  - On Android, the loop handles `PenEventType()` user events by draining
    `PenInputBatch` and routing each sample through `route_pen_sample`:
    hover -> synthetic mouse move; `DOWN` -> UI hit-test with synthetic mouse
    motion/down; if the UI does not consume it, `canvas.BeginPenStroke(...)`.
  - Pad attach condition on a canvas `DOWN`: `options.wet_pad`, `options.msaa
    == 0`, a registered wet-pad user event, `pen.state().tip !=
    PenTip::kHighlighter` (only opaque pen/marker strokes; the translucent
    highlighter stays on the existing path), `!workbench.ChromeOverlapsStage()`,
    non-empty stage, and `WetPadAttachStroke` accepted (pad ready with matching
    surface/window size). `--msaa N` disables the pad because the pad always
    uses shader AA; otherwise hiding the pad would swap one AA style for
    another. On success `canvas.SetPadOwned(true)`, the active stroke's
    preview is drawn by the pad, and `SetUnbufferedStylus(true)` is enabled
    for the stroke.
  - On pad-owned `UP`/`CANCEL`, unbuffered dispatch is turned off and the final
    sample is held in `pad_pending_up` (`PadHandover::kAwaitingCover`): the
    canvas is not ended, committed or presented yet, so the pad's PixelCopy
    still sees the underlay without the new stroke. While waiting, the loop
    sleeps on the wet-pad SDL user event; unrelated `frame_dirty`/UI deadlines
    stay pending. When `CoverOutcome::kReady` or `kFailed` arrives,
    `apply_cover_outcome` releases the held up sample into
    `canvas.EndPenStroke(...)`, marks the frame dirty (`kReadyForFrame`) and
    the next normal frame commits/swaps the stroke. After the swap the loop
    calls `WetPadReleaseAfterCover()` (covered) or
    `WetPadDetachAfterPresent()` (timed fallback).
  - Pen samples arriving for a new stroke while a handover is still in flight
    are deferred in `pad_deferred_samples`. After the handover frame has swapped
    and the pad has been released, they are replayed in order through
    `route_pen_sample`; if a replayed stroke finishes during that replay, the
    remaining samples stay deferred for its own handover. A new stroke can
    therefore start on a pad layer that is still visible/covered; `Begin`
    keeps those opaque pixels and the new stroke's cover fills underneath its
    own ink.
  - While the pad owns the active stroke, `MOVE` samples only add input to the
    canonical `Canvas` (no frame dirty, no main-loop present per sample). If
    `WetPadFailed()` turns true, or before a frame `ChromeOverlapsStage()`,
    the stage rect changed, or the pad failed, the loop aborts the pad, calls
    `canvas.SetPadOwned(false)` and renders the active stroke in the main
    window again.
  - Pad is aborted on `C` (clear), `SDL_EVENT_WILL_ENTER_BACKGROUND`, window
    pixel-size / display-scale / safe-area changes and focus loss/minimize/hide.
    An abort with a held pen-up ends the stroke on the normal canvas first, so
    the stroke is still committed; pending cover callbacks/timers are ignored
    by generation.
  - `WetPadInit()` runs at startup; `WetPadShutdown()` runs after the main loop
    before GL teardown.
- `src/canvas/canvas.{h,cpp}`:
  - `Canvas::SetPadOwned(bool)`: while owned and not finishing,
    `Canvas::Update()` returns without touching Ink (all `StrokeInput`s simply
    accumulate in `pending_inputs_`), `Canvas::Draw()` skips the active stroke,
    and `Canvas::WantsAnimation()` returns false. At `UP` the deferred path
    enqueues the accumulated batch once, calls `FinishInputs()` and runs up to
    8 `UpdateShape()` iterations, then copies the finished stroke exactly as
    the normal path does. `BeginStroke`/finish/`Clear` reset the flag.
    This avoids duplicate Ink tessellation while the pad draws and lets the
    main thread commit the final stroke while the pad still displays the
    frozen wet pixels.
- `src/ui/workbench.{h,cpp}`: restored `ChromeOverlapsStage()` (true when a
  menu, sheet, drag preview exists or a mounted panel is floating), used to
  keep the overlay from covering UI chrome.
- `CMakeLists.txt` (Android block only): adds
  `src/platform/android_pen_input.cpp` and `src/platform/android_wet_pad.cpp`
  to `notes_app`; links `EGL`, `GLESv3`, `android`, `dl`, and `jnigraphics`
  (for `AndroidBitmap_lockPixels` when copying the PixelCopy bitmap).

## 3. Threading and safety

- **Java UI thread**: `onNativeStylusEvent` does all `MotionEvent`/JNI reads,
  appends to the input log, pushes the SDL user event and notifies the pad
  condition variable. No `MotionEvent` object is kept after the hook returns.
  The runnable posted by `requestWetPadCover` runs there too: it allocates the
  bitmap and starts PixelCopy; the callback invokes
  `nativeWetPadCoverResult`/`Failed`, which copies pixels into a native vector
  and wakes the pad thread (stale generations are dropped before copying).
- **Native main loop thread**: drains main samples, routes input/UI, owns the
  canonical `Canvas` Ink stroke, attaches/detaches/aborts the pad, and makes
  `requestUnbufferedDispatch` JNI calls via `SDL_GetAndroidJNIEnv()`.
- **Pad thread**: owns its EGL context, Ink renderer/stroke, cover shader and
  all `ANativeWindow`/`ASurfaceControl` dereferences; reads samples through
  `ReadPenSamplesFrom` and never touches SDL GL state or the main canvas. It
  attaches to the cached `JavaVM` only to call `requestWetPadCover` (using a
  `jclass` global ref cached from the surface callback, because `FindClass`
  from a freshly attached native thread cannot see app classes), then waits on
  the shared condition variable with a 120 ms deadline for the copied pixels
  or an abort. The main loop receives cover outcomes through a separate
  registered SDL user event (`WetPadEventType`).
- `Shared` state between main loop and pad thread is guarded by one mutex +
  condition variable with a version counter (no missed wakeups); sample
  transfer between hook, main loop and pad uses a separate mutex-protected log
  and cursor. No lock is held while rendering.
- Java `Surface` callbacks and native calls after `WetPadShutdown()` are
  ignored/release their refs; the pad thread joins before GL teardown.

## 4. On-device verification (Galaxy Tab S9 FE+, Android 16, Mali-G68)

Device supports `EGL_KHR_mutable_render_buffer` and
`EGL_ANDROID_front_buffer_auto_refresh`; the pad logs
`[wetpad] surface ready 1600x2560 single=1` (also recreated as
`2560x1600 single=1` after rotation and back after resume).

The opaque-cover handover was exercised on the same tablet with synthetic
stylus swipes (`adb shell input stylus swipe`): every stroke completed
`handover -> cover ready -> pad hidden` with no fallback, including eight
strokes where rapid follow-up strokes canceled earlier hide timers. Observed
captures took ~3–34 ms for stroke boxes up to 940x442 px and the cover draw
~0.5–1.4 ms; screenshots after single and rapid strokes show every stroke
crisp and complete. A `--msaa 4` launch logs `Wet pad: off (hardware MSAA uses
the main renderer)` and the swipe takes the main-canvas path with no wet-pad
handover logs.

Exercised with `adb shell input stylus ...` (synthetic stylus source, real
Java MotionEvent path and timestamps):

- stylus swipes (300–400 ms and a 3 s 362-sample stroke) draw live ink on the
  pad; mid-stroke screenshot shows the partial stroke, post-stroke screenshot
  shows the same stroke committed;
- stylus taps on the panel toggle **Pressure** and select **Pen / Marker /
  Highlighter** without drawing; the translucent Highlighter stroke falls back
  to the main canvas (no `[wetpad]` log), opaque Pen/Marker use the pad;
- every stroke survives the handover (`C` clears both layers; three strokes in
  a row commit and stay visible);
- overflow menu opens via stylus tap; drawing while a menu is open falls back
  to the main canvas (stroke dismisses the menu, as before);
- Home then resume recreates the overlay surface; rotation to landscape and
  back recreates the pad surface at the new size and strokes still work;
- no `FATAL`/`AndroidRuntime`/JNI/EGL errors in logcat.

## 5. Measurements (same tablet, 60 Hz system mode)

Synthetic stylus: four 400 ms `adb shell input stylus swipe` strokes per run
(50 samples each), `--perf-log`; `[pen] event` ages are measured at the Java
hook, `[wetpad] end` lines report pad thread presents and draw cost
(Ink `UpdateShape` + dirty-region clear/draw/`glFlush`).

| Config | Java-hook event age (first 8) | Pad log | Main-loop perf window |
| --- | --- | --- | --- |
| default (front pad + unbuffered while owned) | 0–3 ms after the first DOWN (unbuffered enabled) | 44–47 presents for 50 samples; draw avg 2.8–4.4 ms (3 s / 362-sample stroke: 352 presents, avg 3.09 ms); max 32–65 ms spikes observed | `frames=2` for the stroke window (main loop only presents DOWN/UP frames) |
| `--no-wet-pad --unbuffered-pen` | 0–3 ms | none (main canvas path) | 4 strokes: frames=102, canvas 14.46/34.29 ms avg/max, present 16.45/35.69 ms, `input_latency` p50/p95 32.02/35.51 ms, `pen_wait` 15.49/19.85 ms |
| `--no-wet-pad` (baseline buffered) | 7–26 ms (batched, historical samples) | none | 4 strokes: frames=95, canvas 3.91/9.72 ms, present 5.69/27.06 ms, `input_latency` 21.44/36.56 ms, `pen_wait` 16.50/29.43 ms |

Interpretation:

- Unbuffered dispatch removes the Android input batching delay (event age
  drops from ~7–26 ms to 0–3 ms on synthetic stylus input). On the swapped
  main-canvas path alone it is counter-productive: every unbuffered sample
  triggers a full Ink `UpdateShape` + swap frame, so `canvas` cost and
  `input_latency` get worse. That is why default behavior ties unbuffered
  dispatch to pad-owned strokes, matching the benchmark app's own note.
- With the pad, the main loop is no longer in the per-sample path:
  ink updates/presents happen on the pad thread directly into the scanout
  buffer (`glFlush`, no `eglSwapBuffers`/BufferQueue latch), with 88–94 % of the
  synthetic 400 ms stroke samples producing a present and ~3–4 ms average
  update+draw cost. `input_latency` from the main perf window is not meaningful
  during pad strokes because the main window intentionally does not present
  them.
- Pixel comparison of final screenshots against the `--no-wet-pad` path shows
  differences only along stroke edges (timing/sampling differences of the
  pressure pen), not shape or position artifacts.
- These are CPU-side/latency-proxy numbers; real pen-to-photon latency and
  physical S Pen 240 Hz/pressure behavior still need a hands-on test.

## 6. Limits and next steps

- **Ink work per pad present.** The pad repaints the active stroke clipped to
  its changed region, but Ink's `UpdateShape()` still processes the whole
  active stroke for every batch; synthetic measurements show ~3–4 ms average
  and occasional 30–65 ms spikes. If a real 240 Hz S Pen outruns that, the next
  step is incremental wet geometry (settled prefix + live tail, as the
  benchmark app does) or coalescing to display refresh boundaries.
- **Handover cost and fast consecutive strokes.** Pen-up now waits for the
  stroke-box PixelCopy plus cover draw before committing/replaying (~4–35 ms
  observed for synthetic strokes on the test tablet). The frozen pad hides
  this tail latency, but a new stroke that starts inside that window has its
  samples deferred until the cover frame swaps, adding start latency to very
  fast consecutive strokes. If that feels slow on hardware, the next step is
  xnotes-style joining/pre-capture; the timed 20 ms fallback retains the old
  brief doubled-AA edge only when capture fails.
- **Cover parity.** The cover captures the SDL surface, not the Activity
  window, because SDL renders into its own `SurfaceView`. It assumes the SDL
  surface and pad surface have the same pixel dimensions/origin (checked at
  `WetPadAttachStroke`), and that no UI/theme change alters the stage between
  the last main frame and the capture; any mismatch or failure falls back to
  the timed handover. With `--msaa N` the pad is disabled entirely (shader AA
  vs hardware MSAA would otherwise still pop at hide).
- **Device support.** Pad requires the two EGL extensions and API 34+ for
  `ASurfaceControl_fromJava`; otherwise the overlay is skipped or
  `EGL init failed` leaves the app on the existing main-canvas path. A user
  toggle equivalent to xnotes's preference is not added (no `--no-wet-pad`
  equivalent in UI; available as a launch flag).
- **No prediction.** Neither MotionPredictor nor the earlier native fallback
  extrapolator is used; `--predict` remains the old opt-in Ink prediction.
- **Perf log.** `WetPadPresents()` is exposed but not yet merged into the main
  `perf:` line; pad cadence is read from `[wetpad] end` log lines. Real pen
  testing should A/B `--wet-pad`/`--no-wet-pad` and `--unbuffered-pen` with
  `adb logcat -s SDL/APP`.
