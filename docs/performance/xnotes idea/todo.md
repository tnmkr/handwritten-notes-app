# TODO: xnotes-style incremental wet geometry (Ink-compatible)

Deferred idea for the next latency pass. Current build (front-buffered wet pad,
`67ef372` / `6703641`) is considered good enough for now. Pick this up only if
a physical 240 Hz S Pen outruns the pad or if we want to push latency further.

## Where the benchmark app gets its edge

`shardulvs/xnotes-android` (Kotlin + its own GL/Skia engine, not AndroidX Ink
and no prediction) does incremental settled-prefix/tail geometry for wet ink:

- `core/stroke/WetRibbon.kt`: causal ribbon with `settledCount` = how many
  leading points can no longer change; points behind it are computed once and
  kept, only the live tail is recomputed. Tracks speed-window/blur/nib causal
  channels and supports conservative settle/retract of un-settled points.
- `canvas/FrontInk.kt`:
  - when `settledCount - meshed >= runPoints`, meshes
    `[meshed - 1, settledCount)` once and calls `pad.appendRun(...)`; those
    triangles are uploaded permanently and never rebuilt (`meshed` advances);
  - builds the live tail `[meshed - 1, pointCount)` every present and sends it
    with `pad.setTail(...)`, replacing the previous tail;
  - `FRONT_RUN_POINTS = 8` for the front-buffer pad (small tail = small present
    cost), `WET_RUN_POINTS = 96` for the ordinary wet-cache path.
- `gl/GlWetPadInk.kt`: batches are tagged settled (`appendRun`) vs mutable
  (`setTail`); settled geometry lives in a persistent `GeometryStore`, the tail
  in a separate store replaced each present. Damage = union of old/new tail
  bounds; clears just that rect transparent, redraws into a small MSAA scratch
  FBO, resolve-blits into the single-buffered surface, then `glFlush()`.

## How our current wet pad differs

- `src/platform/android_wet_pad.cpp` already draws the active Ink stroke on a
  front-buffered overlay (`EGL_SINGLE_BUFFER` via
  `EGL_KHR_mutable_render_buffer`, `EGL_FRONT_BUFFER_AUTO_REFRESH`,
  `glFlush()`, no swap/BufferQueue) and uses
  `InProgressStroke::GetUpdatedRegion()` to limit the cleared/redrawn raster
  rect.
- But Ink does not give us a settled-prefix/tail split at the renderer level:
  `OpenGlRenderer::Draw(InProgressStroke&)` re-uploads the **entire** mesh
  (`UploadDynamicMesh` with full raw vertex/index data, `GL_STREAM_DRAW`) and
  draws all triangles (twice for shader AA) on every present.
- Measured pad cost (synthetic stylus): update + dirty draw avg ~2.8–4.4 ms
  per present (3 s / 362-sample stroke: 352 presents, avg 3.09 ms), with
  30–65 ms spikes observed. At 240 Hz the sample period is ~4.17 ms, so a real
  pen could outrun this.

## Compatibility with Ink

Ink already implements the same *concept* internally:

- `BrushTipExtruder::ExtendStroke(new_fixed_states, volatile_states)` reverts
  past volatile (tail) extrusions and re-extrudes only the live tail; fixed
  geometry in `MutableMesh` stays.
- `StrokeShapeBuilder::ExtendStroke` returns
  `ink::strokes_internal::StrokeShapeUpdate`
  (`strokes/internal/stroke_shape_update.h`) with:
  - `region` (updated bounding envelope), and
  - `first_vertex_offset` / `first_index_offset` ("useful for efficiently
    updating GPU buffers by sending only the new / updated data to the GPU").
- `InProgressStroke::UpdateShapeInternal` already collects
  `first_changed_index_offsets`, but the public `UpdateShape()` discards them.
  Only `GetUpdatedRegion()` is exposed.
- `strokes/in_progress_stroke.cc` has the TODO (b/286547863): pass
  `first_vertex_offset` / `first_index_offset` to a `RenderCache` once
  implemented. That GPU cache does not exist yet.
- `OpenGlRenderer::Draw(InProgressStroke&)` (`rendering/opengl/opengl_renderer.cc`)
  therefore still uploads the full mesh every frame and draws all triangles.

xnotes' own `WetRibbon`/`ItemMesher`/`InkShader`/`GlWetPadInk` are **not**
drop-in compatible with Ink: different brush model, mesh format, vertex
attributes, shaders and stencil/paint rules. Using them only for wet preview
would make the wet stroke disagree with the committed Ink stroke at pen-up
unless Ink brush behaviors were reproduced exactly. Prefer extending Ink.

## Plan when we revisit

- [ ] **Split the pad timing first.** Instrument
  `PadWorker::ProcessSamples` / `DrawDirty` separately: `EnqueueInputs` +
  `UpdateShape` (+ `FinishInputs`) vs `Draw` (scissor/clear, Ink draw,
  `glFlush`). Log mesh vertex/triangle counts and, from a temporary debug hook,
  Ink's updated vertex/index counts per sample. Earlier main-loop perf showed
  Ink `UpdateShape` alone around ~3–4 ms, so determine whether the tail
  modeling/extrusion or the full-mesh upload/draw is dominant before changing
  anything.
- [ ] **If draw/upload is significant — Ink fork incremental render cache.**
  - Expose an incremental update result from `InProgressStroke` (updated
    region + first changed vertex/index offsets + whether a full
    restart/rebuild happened), keeping the public API small and documented.
  - Add a persistent mesh cache in `OpenGlRenderer` (the upstream `RenderCache`
    TODO): keep a VBO/EBO for the active stroke, upload/append only from the
    first changed offsets on normal updates, full upload when modeling
    restarted (`first_index_offset == 0`/brush restart), preserve shader-AA
    pass uniforms, stencil/discard clears and `first_pos`/`last_pos` texture
    uniforms.
  - Optional refinement if full-mesh vertex processing is still costly: chunk
    the mesh with bounds (like xnotes' `runPieces`/`tailPieces`) and draw only
    chunks intersecting the dirty rect plus the tail.
  - Keep the Ink fork changes small and documented; verify desktop Ink tests
    and rebuild Android.
- [ ] **If `UpdateShape` itself dominates — inspect Ink's tail window.** Look at
  `StrokeInputModeler` / `BrushTipModeler` / `BrushTipExtruder` volatile-state
  horizon and triangulation cost per update for `PressurePen`/`Marker`; see if
  the volatile tail window or extrusion/tessellation can be tightened without
  changing committed strokes. A custom wet-only ribbon is the last resort and
  needs pixel-parity validation against Ink's committed stroke.
- [ ] **Validation.**
  - Synthetic stylus benchmarks as in `docs/latency.md` §2.5: compare pad
    `shape`/`draw` avg/max, presents per sample, main-loop `frames`.
  - Visual parity: mid-stroke pad frame vs committed Ink frame, plus
    screenshot/pixel diff against `--no-wet-pad` (expect identical shape).
  - Real S Pen 240 Hz feel, glass-to-photon latency proxy, and handover
    behavior; confirm no regressions on highlighter/fallback path.
  - Update `docs/android-wet-pad.md` / `docs/latency.md` with new numbers.

## References

- Our implementation: `src/platform/android_wet_pad.cpp`,
  `src/canvas/canvas.{h,cpp}`, `docs/android-wet-pad.md` §5–6,
  `docs/latency.md` §2.5–2.6.
- Ink fork: `strokes/in_progress_stroke.{h,cc}`,
  `strokes/internal/stroke_shape_builder.{h,cc}`,
  `strokes/internal/stroke_shape_update.h`,
  `strokes/internal/brush_tip_extruder.h`,
  `rendering/opengl/opengl_renderer.cc` (`UploadDynamicMesh`, `Draw(InProgressStroke)`).
- xnotes reference (cloned to temp during research):
  `shardulvs/xnotes-android` master — `core/stroke/WetRibbon.kt`,
  `canvas/FrontInk.kt`, `gl/GlWetPadInk.kt`, `gl/GlWetPad.kt`.
