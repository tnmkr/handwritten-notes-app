# Pen pressure toggle and low-latency notes

Follow-up to `docs/plans/ui-platform-and-pen-panel.md` (M1). Two pieces:

1. a user-facing **pressure sensitivity toggle** for the pen, and
2. an ongoing effort to bring pen-to-photon latency as close as possible to
   the display pipeline floor.

## 1. Pressure toggle

`PenService::State` gained `bool pressure_enabled = true`. Everything else
derives from it:

| Layer | Change |
| --- | --- |
| `src/app/pen_service.{h,cpp}` | `SetPressureEnabled(bool)`. When `tip == Pen` and the flag is off, the brush family is Ink's fixed-width round `stock_brushes::Marker()` instead of `stock_brushes::PressurePen()`. Marker and Highlighter never used pressure and are unchanged. `Reset()` restores `pressure_enabled = true`. |
| `src/ui/host_models.cpp` | RmlUi `pen` model var `pressure_enabled` (get/set) and controller `toggle_pressure`; dirtied on change. |
| `assets/core/ui/pen_panel.{rml,rcss}` | A `Pressure` pill button (`data-class-selected="pressure_enabled"`, `data-event-click="toggle_pressure"`) between the tips and the size slider. Accent = on, neutral = off. |
| `samples/plugins/alt_pen_panel` | Mirrors the same button to show third-party usage of the model var/controller. |
| `src/plugin/lua_api.cpp` | `host.pen.get()` and `host.pen.subscribe` include `pressure_enabled`; new `host.pen.set_pressure_enabled(bool)` (still gated by the `pen` permission). |

Semantics and non-goals:

- The toggle applies to the **Pen tip only**; it is still visible while Marker
  or Highlighter is selected because it is a pen-model setting.
- It takes effect on the **next stroke**: an in-progress Ink stroke keeps the
  brush it started with.
- While off, the Pen tip is visually identical to the Marker tip (both are the
  stock fixed-width circular brush). That is intentional: it removes every
  per-sample pressure/speed/direction behavior from the stroke.
- Pen settings are not persisted across launches (only `layout.json` is), so
  the flag starts as `true` on every launch, matching the rest of `pen`.

## 2. Latency work

### 2.1 What changed

**Event-driven main loop (`src/main.cpp`).** Previously the loop polled events
and then cleared, drew the canvas, rendered the whole RmlUi UI and swapped on
every iteration, even when fully idle. With `SDL_GL_SetSwapInterval(1)` the
loop could be blocked inside `SDL_GL_SwapWindow` when a pen event arrived, and
the app continuously had frames queued ahead of the display.

Now the loop:

- only presents when something needs it: input that affects the canvas, UI
  state that needs `Workbench::Update()` / RmlUi layout, a `MarkDirty()`, an
  active stroke that still wants `UpdateShape()` calls (`Canvas::WantsAnimation()`),
  or RmlUi's next animation deadline (`RmlUi::Context::GetNextUpdateDelay()`,
  driven by transitions, smooth scrolling, blinking text cursors);
- otherwise sleeps in `SDL_WaitEventTimeout` for the next event or the RmlUi
  deadline, so an idle app is never sitting in a swap;
- drains all queued input, updates, and draws immediately in the same loop
  iteration (one batch = one frame);
- keeps `--swap-interval 1` as the default (vsync-locked present);
  `--swap-interval 0` is available for A/B measurement. Note that interval 0
  with continuous input can queue frames faster than the display and increase
  latency, so the default stays 1 and is measured against 0 on device.

`Canvas::WantsAnimation()` also keeps time-dependent brush behavior animating
while the pen is down even without new SDL events.

`Workbench::Update()` now always finishes with a RmlUi `Update()` on dirty
passes so data-model changes (for example a Lua command that resets the pen
while a menu closes) can never be missed when there is no follow-up frame.

**Mouse drag fix.** `SDL_EVENT_MOUSE_MOTION` while drawing previously did not
feed `Canvas::AddMousePoint`, so mouse/finger strokes were straight lines
between press and release. Drag samples are now added.

**Cached RmlUi UI layer (`src/ui/rmlui/RmlUi_Renderer_GL3.*`, `UiHost`,
`main.cpp`).** RmlUi renders the header, dock, panels and overlays into an
RGBA8 offscreen framebuffer (cleared to transparent, premultiplied alpha) only
when UI state changed. Canvas-only frames (the active-stroke path) blit that
layer over the canvas with a single premultiplied source-over pass instead of
re-running RmlUi's update/render. If the layer FBO cannot be created the code
falls back to the previous direct rendering path. The layered output was
verified pixel-identical to the direct path on desktop.

**Ink pipeline pre-warm.** At startup `Canvas::Prewarm()` draws a tiny
throwaway stroke into a 64x64 scratch viewport so Ink's GL pipeline resources
are created before the first real stroke; the first presented frame clears it.

**Opt-in options (for on-device A/B):**

| Flag | Effect |
| --- | --- |
| `--perf-log` | Periodic latency report to stdout / logcat (see 2.2). |
| `--swap-interval 0\|1` | Present immediately (0) or vsync-locked (1, default). |
| `--msaa N` | `0` = Ink shader AA (default), `1` = no AA, `2/4/..` = hardware MSAA. |
| `--predict` | Experimental stroke-end prediction, off by default (see 2.4). |
| `--wet-pad` / `--no-wet-pad` | Android front-buffered wet-ink overlay (default on for Android, off on desktop; falls back automatically if unavailable, see 2.5). |
| `--unbuffered-pen` | A/B: request unbuffered stylus dispatch for every canvas stylus stroke even without the wet pad (default off; see 2.5 for why unbuffered only helps on the pad path). |

On Android these are passed through the launch intent:
`adb shell am start -n com.example.handwrittennotes/.NotesActivity --es app_args "'--perf-log --swap-interval 0'"`
(inner quotes matter so the device shell keeps it as one extra).

**Android refresh rate and args (`NotesActivity.java`).**
`getArguments()` forwards `app_args` to native `main()`. On API 30+ the
activity asks the system to drive its surface at the panel's highest supported
refresh rate (`Surface.setFrameRate(rate, FRAME_RATE_COMPATIBILITY_FIXED_SOURCE, CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS)`),
re-evaluated on resume and focus gain. On API 33+ the rate comes from
`Display.getSupportedRefreshRates()`, with modes as fallback.

### 2.2 Reading the perf log

```
perf: frames=104 span=3.01s idle_waits=104 pen_events=0 |
  update=0.01/0.24ms render=0.03/1.25ms canvas=3.87/10.50ms composite=0.04/0.11ms
  poll=0.12/1.30ms swap=1.35/22.00ms |
  present=5.31/26.40ms input_latency=5.08/8.93ms pen_wait=0.00/0.00ms (p50/p95) |
  lua_calls=... stage=1471x2087 strokes=3
```

- `frames`, `span`, `idle_waits`: rendered frames in the window, wall time,
  number of times the loop went to sleep idle. `strokes` is the finished
  stroke count at the end of the window.
- `update`: `Workbench::Update()` (incl. RmlUi `Update`) — 0 on canvas-only
  frames. `render`: RmlUi render into the UI layer (or direct fallback) — 0
  when the cached layer is reused. `canvas`: `Canvas::Update` + window clear +
  `Canvas::Draw` (all finished strokes + active stroke). `composite`: blit of
  the cached UI layer.
- `poll`: time spent draining SDL events. `swap`: wall time inside
  `SDL_GL_SwapWindow`.
- `present`: poll done → swap returned. `input_latency`: oldest pointer/pen
  event timestamp in the frame → swap returned. `pen_wait`: pen event timestamp
  → consumed by our loop (how long it sat queued, e.g. while blocked in swap
  or drawing the previous frame). Pairs are avg/max except the two p50/p95
  percentile fields.
- Note: GL calls are asynchronous. CPU timings understate GPU work; the GPU
  cost shows up in `swap` when the driver/compositor throttles. Compare
  options on the same workload rather than reading absolute ms as GPU time.

### 2.3 On-device measurements (Galaxy Tab S9 FE+, Android 16, Mali-G68)

Synthetic touch swipes via `adb shell input swipe` (500 ms each, 4 strokes)
with `--perf-log`. No physical S Pen was available for these runs.

| Config | frames (stroke window) | canvas avg/max | present avg/max | input_latency p50/p95 | swap avg/max |
| --- | --- | --- | --- | --- | --- |
| swap 1 (default) | 104 | 3.87 / 10.50 ms | 5.31 / 26.40 ms | 5.08 / 8.93 ms | 1.35 / 22.00 ms |
| swap 0 + `--predict` | 103 | 4.24 / 11.47 ms | 5.94 / 45.23 ms | 5.54 / 10.17 ms | 1.62 / 41.02 ms |

Observations:

- UI layer caching works as intended: during strokes `update` is ~0.01 ms and
  `render` ~0.03 ms (no RmlUi work per canvas frame).
- Swap interval 0 was not better than 1 on this workload (worse tail), which
  is why 1 stays the default.
- The tablet was configured with Samsung's 60 Hz refresh mode
  (`settings system refresh_rate_mode=0`): `Display.getSupportedRefreshRates()`
  reported only 60/30 Hz and the display compositor stayed at 60 Hz, so the
  90 Hz mode could not be exercised without changing the user's system display
  setting. The app requests the highest rate the display reports.
- Startup's first RmlUi render costs ~80 ms avg / 157 ms max on device (shader
  compile + first textures); later UI re-renders are ~0.1 ms avg, ~2.4 ms max.
- Scaling with finished strokes: 11 finished strokes on the page still showed
  `canvas` 3.76 ms avg / 8.15 ms max (3–4 strokes: 3.72–3.87 ms avg), i.e. no
  measurable growth with stroke count on this GPU. The fixed per-frame cost is
  clear + active-stroke update/draw, not redrawing finished strokes.

Desktop (Windows, AMD Radeon, shader AA): after the changes, a window with a
mouse drag showed `canvas` ~1.1 ms avg including composite, UI re-render
~0.1–0.5 ms, with the idle loop sleeping between events.

### 2.4 Stroke-end prediction (`--predict`, experimental)

When enabled, `Canvas` extrapolates the newest real sample forward by 8 ms and
16 ms (velocity smoothed over recent samples, clamped to 8,000 px/s, skipped
below 40 px/s) and passes the two points to Ink through
`InProgressStroke::EnqueueInputs(real, predicted)`. Ink replaces them on every
new real sample and discards them when the stroke finishes, so the committed
stroke only ever contains real inputs. The intent is to hide roughly one to
two frames of display latency on smooth strokes; the 16 ms horizon is a
starting point and should be tuned against a physical S Pen. It is off by
default because aggressive prediction can overshoot at sharp direction changes.

### 2.5 Android front-buffered wet-ink pad and native stylus input (latest)

The 2.1–2.3 measurements predate the Android-native input path: SDL stamped
pen events at receipt time, hiding Android's input dispatch delay. The current
Android pipeline (details and every Java change in `docs/android-wet-pad.md`)
adds:

**Thin Java shell + raw stylus hook.** `SDLSurface` and
`SDLControllerManager` forward raw stylus `MotionEvent`s to
`SDLActivity.onNativeStylusEvent`; C++ reads all historical + current samples
with real `MotionEvent.getEventTime()` timestamps (mapped to SDL ticks),
assigns a sequence number, and appends them to a shared input log. The main
loop drains its own queue; the pad thread reads the same log with a cursor, so
raw samples bypass SDL's event queue and the main loop's swap while the pad
owns a stroke.

**Unbuffered stylus dispatch.** While the pad owns a stroke, C++ calls
`SDLActivity.mSurface.requestUnbufferedDispatch(SOURCE_STYLUS)` (off again on
pen-up / pad abort). On the test tablet the first logged event ages dropped
from 7–26 ms (batched, with historical samples) to 0–3 ms after this is
enabled. Unbuffered dispatch alone (`--no-wet-pad --unbuffered-pen`) is
actually worse than buffered on the main swapped path because every sample then
triggers a full Ink update + swap (4-stroke run: `canvas` 14.46 ms avg,
`input_latency` p50/p95 32.02/35.51 ms vs 3.91 ms and 21.44/36.56 ms buffered),
so by default it is only enabled for pad-owned strokes.

**Front-buffered wet pad (`src/platform/android_wet_pad.cpp`).** A transparent
overlay `SurfaceView` (created in `NotesActivity` on API 34+, non-interactive)
gives C++ an `ANativeWindow` and `ASurfaceControl`. A dedicated pad thread
creates its own EGL context with a mutable-render-buffer config and switches
the window surface to `EGL_SINGLE_BUFFER` + `EGL_FRONT_BUFFER_AUTO_REFRESH`,
then draws the active Ink stroke (its own Ink renderer and `InProgressStroke`)
straight into the buffer being scanned out: dirty rect from
`GetUpdatedRegion()` -> scissor -> clear transparent -> Ink draw -> `glFlush()`.
There is no `eglSwapBuffers`, no BufferQueue and no SurfaceFlinger latch for
wet ink; layer show/hide uses `ASurfaceTransaction_setVisibility`. Only opaque
Pen/Marker strokes on the stage use the pad; the translucent Highlighter,
strokes started on UI, and strokes while a menu/sheet/floating panel overlaps
the stage stay on the existing main-canvas path (which keeps the pad off UI
chrome). The main loop still receives every sample into its canonical
`Canvas` stroke, but while `Canvas::SetPadOwned(true)` is active it skips Ink
shape updates and draws nothing for the active stroke; at pen-up it enqueues
all accumulated inputs, finishes the stroke, swaps the committed frame, then
calls `WetPadDetachAfterPresent()`. The pad keeps its frozen pixels for ~20 ms
after that swap and then hides/clears (choosing a brief ~one-refresh overlap
over a possible one-frame blink). If the pad fails or a condition changes
mid-stroke, the main loop falls back to drawing the active stroke in the main
window.

**Measured on Galaxy Tab S9 FE+ (Android 16, 60 Hz system mode, synthetic
`adb shell input stylus swipe`, 4 strokes of 400 ms / 50 samples each):**

| Config | Java-hook event age | Pad stroke log | Main-loop perf window |
| --- | --- | --- | --- |
| default (pad + unbuffered while owned) | 0–3 ms after unbuffered is enabled on DOWN | 44–47 presents per 50-sample stroke; draw (UpdateShape + dirty clear/draw/`glFlush`) avg 2.8–4.4 ms; 3 s / 362-sample stroke: 352 presents, avg 3.09 ms; occasional 32–65 ms spikes observed | `frames=2` for the stroke window (only DOWN/UP frames present; per-sample work is on the pad thread) |
| `--no-wet-pad --unbuffered-pen` | 0–3 ms | — (main canvas) | frames=102, canvas 14.46/34.29 ms, present 16.45/35.69 ms, input_latency 32.02/35.51 ms, pen_wait 15.49/19.85 ms |
| `--no-wet-pad` (buffered baseline) | 7–26 ms, `history=1` frequently | — (main canvas) | frames=95, canvas 3.91/9.72 ms, present 5.69/27.06 ms, input_latency 21.44/36.56 ms, pen_wait 16.50/29.43 ms |

On-device checks: stylus swipes and taps work; Pressure/Marker/Highlighter
pill taps work without drawing; Highlighter falls back to the main path;
`C` clears both layers; multiple strokes commit and remain visible; Home
resume and rotation recreate the single-buffered surface (`single=1`); no
FATAL/JNI/EGL errors. Final screenshot pixel comparison with `--no-wet-pad`
differs only on stroke edges (sampling/timing of the pressure pen), not in
shape/position.

### 2.6 Not done yet / next steps

- **Incremental wet geometry on the pad.** Ink's `UpdateShape()` processes the
  whole active stroke per batch (~3–4 ms avg synthetic, 30–65 ms spikes seen).
  A real 240 Hz S Pen may outrun that; the next step is settled-prefix + live-
  tail meshing (as the benchmark app does) or coalescing pad presents to
  refresh boundaries if needed.
- **Exact pen-up handover.** The current pad hides ~20 ms after the committed
  main swap (one-refresh overlap fallback). Capturing the window under the
  stroke (`PixelCopy`-style cover) and hiding via a frame-commit transaction
  would remove even that overlap. A new stroke starting inside the 20 ms
  window keeps the previous pad pixels to avoid a blink, so the previous stroke
  may briefly show a doubled antialiased edge.
- **Pad availability/UX.** Pad needs `EGL_KHR_mutable_render_buffer` /
  `EGL_ANDROID_front_buffer_auto_refresh` and API 34+ for the SurfaceControl
  JNI path; otherwise the app automatically uses the main-canvas path.
  `--no-wet-pad` exists as a launch flag but there is no in-app preference
  toggle yet. Perf `wetpad` presents are only in `[wetpad]` logs, not the
  `perf:` line.
- **Physical S Pen test.** Real pressure, hover, 240 Hz cadence, handover
  overlap visibility and true glass-to-glass latency still need a human with
  the S Pen. Suggested A/B: `--wet-pad` vs `--no-wet-pad`, `--predict`,
  `--msaa 4`, system display mode at 90 Hz, capturing `adb logcat -s SDL/APP`
  (including `[pen] event age=...` and `[wetpad] end ...` lines).
- **Stage layer cache (deferred, measurement says not yet).** `Canvas::Draw`
  still redraws every finished stroke each frame. Ink already caches each
  stroke's GPU buffers, and the tablet run showed no growth in `canvas` time up
  to 11 finished strokes (see 2.3), so caching finished strokes into a
  stage-sized FBO was left out. Revisit if `canvas` time grows with
  `strokes=N` on real pages, or if GPU cost (visible in `swap`) becomes the
  bottleneck.
- **Physical S Pen test.** Real pressure, hover, 240 Hz sampling, prediction
  feel and glass-to-glass latency need a human with the S Pen. Suggested A/B:
  pressure toggle on/off, `--swap-interval 0/1`, `--predict`, `--msaa 4`,
  system display mode at 90 Hz (if the user enables high refresh), each with
  `--perf-log` captured from `adb logcat -s SDL/APP`.
- **Glass-to-glass measurement.** `input_latency` covers event timestamp →
  swap return. Display scanout/compositor latency is not visible from inside
  the app; a high-speed camera or `SurfaceFlinger` frame-timeline inspection
  would be needed for true pen-to-photon numbers.
