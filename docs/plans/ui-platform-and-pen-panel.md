# UI Platform + Pen-panel Vertical Slice — Implementation Plan

Status: **replaces all earlier drafts** (Dec 29 2026).
**Implemented** (M1, Dec 29 2026) — see "Implementation status & deviations"
at the end of this document for the few places where the implementation had
to differ from this plan (notably the RmlUi `pen` model variable `size_px`).

The previous drafts made the core panel a C++ unit, then a fixed shell with slots
that plugins had to match to screen breakpoints. Both are dropped. This plan
implements the agreed architecture:

- Plugins provide **content** (panels, screens) in Lua + RML + RCSS.
- The workbench provides **presentation** (containers, chrome, placement
  algorithm, measuring, clamping, safe areas).
- The user owns **placement** (dock / float / size / visibility, persisted).
- Plugins never choose where they appear and never check screen size.

Milestone 1 delivers the whole stack end-to-end with the smallest real product
UI: the **editor screen with the Ink canvas and the pen customization panel**,
where the pen panel is provided by the bundled **core plugin**.

---

## 1. Non-negotiables

1. **All product UI is plugin content.** No product screen or panel markup,
   styling or controller is compiled into C++ or hard-coded as host documents.
   The bundled `core` plugin uses the same public API as third parties.
2. **Plugins are content, not layout.**
   - A plugin registers **panels** (`register_panel`) and **screens**
     (`register_screen`). A panel has no coordinates, no slot, no dock edge and
     no size in its markup.
   - Plugin RCSS contains **no `@media`**, no orientation checks, no screen-size
     branches. It styles content that reflows inside whatever box the workbench
     gives it (kit flow components + workbench-applied box classes).
3. **Workbench owns presentation.** It wraps every panel in a container (Dock,
   Float, Sheet via chip rail), draws the chrome, measures auto sizes, clamps to
   the viewport/safe area, converts intents into concrete containers per current
   viewport, and computes the canvas stage rect. Only the workbench evaluates
   `@media` breakpoints and safe-area/keyboard insets.
4. **User owns placement.** A persisted `WorkspaceLayout` stores per-panel
   intents (dock edge + size, float anchor + rect, hidden, provider override).
   Plugins ship default *presets*; once the user moves/resizes something, their
   layout wins. Changing window size, rotating, or opening a keyboard never
   changes stored intents — only the current presentation.
5. **Replaceability.** Panel and screen ids resolve to providers; any plugin can
   provide a replacement for an id (wherever the user placed it, the content
   changes). Themes replace tokens; presets replace defaults. The workbench
   chrome/presenter is stable host infrastructure (themeable through the kit, not
   replaceable): user placement depends on it. A plugin needing a different
   interaction paradigm registers a full-screen `screen`.
6. **Mobile-first.** One RmlUi context, `dp` units, safe areas, touch targets,
   bottom-dock and floating presets designed for phones; wide windows are just
   bigger boxes.
7. **Performance by construction.**
   - No per-frame hook in the plugin API. Lua runs on registration, commands,
     and opt-in subscriptions/timers only.
   - Values are bound from **C++-backed RmlUi data models**; service changes
     dirty variables; RmlUi updates views natively. Core pen-panel interactions
     run **zero Lua**.
   - Canvas drawing, input, presenter math, drag/resize, measuring, clamping are
     C++.
   - No Lua or document reload on resize/rotation; panel documents are resized
     and relaid out natively.

## 2. Architecture

```
┌──────────────────────────────── C++ HOST ─────────────────────────────────────┐
│ Platform     SDL3 window/GL · frame loop · InputRouter · IME · insets/DPI     │
│ Canvas       Ink renderer into the stage rect computed by the workbench      │
│ Services     PenService (M1) · later: Notes, Strokes/Undo, Viewport, Tools    │
│ Models       C++-backed RmlUi data models (pen, …) + dirty bridge            │
│ Workbench    one RmlUi context · base stylesheet injection · screen header   │
│              Presenter + containers (Dock / Float / Sheet + chip rail)       │
│              Container chrome (host RML) · drag/resize · box classes         │
│              content measuring · workspace layout store · canvas stage rect  │
│ Plugin host  manifests · capabilities · per-plugin Lua state (sol2) ·        │
│              registries (panels, screens, commands, presets) · lifecycle     │
└──────────────▲─────────────────────────────────────┬─────────────────────────┘
               │ host API (Lua)                      │ RML data-model bindings
┌──────────────┴─────────────────────────────────────▼─────────────────────────┐
│ UI PLUGINS — Lua + RML + RCSS, one Lua state per plugin                      │
│  core plugin (bundled, privileged): pen.panel, editor screen, presets, …     │
│  third-party: replace panel/screen providers, add panels, commands, themes   │
└──────────────────────────────────────────────────────────────────────────────┘
```

### 2.1 Ownership

| Concern | Owner |
|---|---|
| Panel/screen content, its layout inside its own box, commands | Plugin |
| Which panel exists where on screen, container kind, chrome, size | Workbench (from user intent + viewport) |
| Moving, docking, resizing, choosing a provider, resetting | User (persisted `WorkspaceLayout`) |
| Pen values, validation, Ink brush, undo-able engine state | C++ `PenService` |
| Screen breakpoints, safe areas, keyboard insets, orientation | Workbench only |

### 2.2 Placement intents and presentation

Intents (user-owned, persisted):

```cpp
enum class DockEdge { kLeft, kRight, kBottom };

struct PanelIntent {
  enum class Mode { kHidden, kDocked, kFloating } mode = Mode::kHidden;

  // mode == kDocked
  DockEdge dock_edge = DockEdge::kBottom;
  int dock_size_dp = 0;            // 0 = auto (content measured along the axis)

  // mode == kFloating : anchored to a window corner so rotation keeps it reachable
  enum class Anchor { kTopLeft, kTopRight, kBottomLeft, kBottomRight };
  Anchor anchor = Anchor::kBottomRight;
  int dx_dp = 12, dy_dp = 12;      // gap from the anchored edges
  int width_dp = 320;
  int height_dp = 0;               // 0 = auto (content measured at width_dp)
};

struct PanelHints {               // from register_panel; presentation hints only
  int min_width_dp = 200;
  int min_height_dp = 80;
  int preferred_width_dp = 320;
};

struct WorkspaceLayout {
  int version = 1;
  std::string screen = "editor";
  std::unordered_map<std::string, PanelIntent> panels;          // panel id -> intent
  std::unordered_map<std::string, std::string> provider;        // panel id -> plugin id
};
```

Presentations (computed, never persisted): `Dock(edge, rect)`, `Float(rect)`,
`Chip` (panel collapsed to a rail chip; tapping opens a modal `Sheet`),
`Hidden`. When a dock/float intent cannot produce a usable box for the current
viewport, the panel becomes a `Chip`; its stored intent is untouched and it
returns to its Dock/Float as soon as the window allows.

### 2.3 Presenter rules (M1)

Constants (dp, workbench-owned): `MAIN_MIN_W = 320`, `MAIN_MIN_H = 240`,
`FLOAT_MARGIN = 8`, `MIN_FLOAT_W = 180`, `MIN_FLOAT_H = 80`. Usable area = window
minus safe-area insets, minus the screen header row when a header is shown.
Chrome sizes: dock strip `28dp`, float header `36dp`, chip `44dp` (touch target).

```
stage = usable window area below the screen header

for each panel with an intent, in stable order (core order, then mounted order):
  resolve provider (layout.provider[panel_id] ?? bundled/core provider ?? any other)
  if mode == kHidden or no provider: unmount; continue

  case kDocked(edge, size_dp):
    if edge is left/right:
      width = size_dp if size_dp > 0 else clamp(hints.preferred_width_dp, hints.min_width_dp, 320)
      width = clamp(width, hints.min_width_dp, stage.w)
      if stage.w - width >= MAIN_MIN_W and width >= hints.min_width_dp:
        -> Dock(edge, width); stage.w -= width       // fills stage height
      else:
        -> Chip(panel)
    if edge is bottom:
      width = stage.w
      height = size_dp if size_dp > 0 else measured_content_height(panel, width)  // 0 until measured
      height = clamp(height, hints.min_height_dp, stage.h)
      if height > 0 and stage.h - height >= MAIN_MIN_H and height >= hints.min_height_dp:
        -> Dock(bottom, height); stage.h -= height
      else:
        -> Chip(panel)

  case kFloating(anchor, dx, dy, w, h):
    w = clamp(w, max(hints.min_width_dp, MIN_FLOAT_W), usable.w - 2*FLOAT_MARGIN)
    h = (settled auto height at width w) if h == 0 else clamp(h, hints.min_height_dp, usable.h - 2*FLOAT_MARGIN)
    rect = place_from_anchor(anchor, dx, dy, w, h, usable) clamped inside usable inset by FLOAT_MARGIN
    if h >= hints.min_height_dp and rect fits while keeping its size:
      -> Float(rect)
    else:
      -> Chip(panel)
```

Details:

- **Auto size** (`dock_size_dp == 0` bottom dock, `height_dp == 0` float): the
  workbench lays the panel document out at the target width with the box class
  already chosen, calls `Context::Update()` if needed, and reads
  `body->GetOffsetHeight()`. The result is stored as `auto_height_px` and reused
  until width, box class, content revision, or provider changes. It is *not*
  re-measured every frame.
- **Box classes** are derived from the container's client width in dp, not from
  the window: `box-xs` (< 200), `box-s` (< 300), `box-m` (< 480), `box-l` (≥ 480).
  Applied on the panel document's `body` element. Kit rules react to them (e.g.
  `body.box-xs .kit-optional { display: none; }`).
- **Overlay vs flow**: real Docks shrink `stage`; Floats and the chip rail
  overlay the stage; Sheets are modal (scrim consumes input, back/scrim closes).
- **Chips**: workbench rail at the trailing edge near the top of the stage; one
  44dp chip per panel presented as `Chip`. Tapping opens the panel in a Sheet.
- **Docks in M1 hold one panel each.** Tabs/multi-panel docks are M2.

### 2.4 Container chrome (host RML, kit-styled)

- **Dock**: strip across the top of the container with a grabber, panel title
  and a menu button (`Float`, `Dock left`, `Dock right`, `Dock bottom`,
  `Reset`). Bottom dock also gets a resize grip on its top inner edge; side
  docks on their inner vertical edge. Resizing writes an explicit `dock_size_dp`.
- **Float**: header strip with title, a dock button (returns to the last dock
  edge), and a resize grip in the bottom-right corner. Drag anywhere on the
  header to move; bring-to-front on press; live clamp against the usable area;
  commit intent on release (convert to the nearest corner anchor).
- **Sheet**: scrim + bottom/side card with grabber, title, close; height =
  measured content clamped to 85% of the window.
- **Chip**: icon + title; opens the Sheet.
- Chrome docs are host RML files using the same kit and tokens; the workbench
  positions chrome docs itself (rect math in C++, no dependency on plugin CSS).
- Chrome drags/resizes are plain C++ pointer handling started from C++ event
  listeners on chrome elements; no Lua.

### 2.5 Canvas stage

- The workbench computes `stage_rect_px` = usable window below the screen
  header minus real Docks. Floats, chips and Sheets overlay it.
- `Canvas` renders Ink only inside `stage_rect_px`:
  - `gl.Viewport(stage.x, fb_h - stage.y - stage.h, stage.w, stage.h)`;
  - `CanvasToNdc(stage.w, stage.h)` as today, with stroke coordinates relative
    to the stage origin (window pixel positions minus stage origin);
  - pointer → canvas conversion subtracts the stage origin; when the stage
    changes mid-stroke, the active stroke finishes on a best-effort basis (or is
    dropped if the stage collapses).
- `edit screen` has `main = "canvas"`; no screen document is loaded for it.

### 2.6 Environment published by the workbench

- **Root custom properties** (set on `context->GetRootElement()` with
  `SetProperty("--safe-top", "…dp")` etc., inherited by every document):
  `--safe-top/right/bottom/left`, `--keyboard-inset`. Inset changes update only
  these properties; presenter re-runs.
- **Media themes** (`Context::ActivateTheme`): `dark` (kit tokens override via
  `@media (theme: dark)`), `pointer` (hover affordances). M1: `dark` follows the
  OS theme via SDL where available; `pointer` set when the last input was a
  mouse.
- **Viewport/density**: `Context::SetDimensions` + `SetDensityIndependentPixelRatio`
  on resize/scale changes.
- The `app` data model is **not** added in M1 (no consumer yet). CSS media
  queries (workbench/kit only), root variables and box classes cover M1.

### 2.7 Resize / rotation / keyboard timeline

1. SDL window/inset/scale event → update context dims, dp ratio, root variables,
   themes; mark presenter dirty.
2. `Workbench::Update()`:
   - if no layout-affecting change: apply any pending geometry diff, then
     `Context::Update()`. Done.
   - if dirty: run presenter → apply new container rects/box classes/kinds →
     `Context::Update()` (layout) → measure auto sizes for changed panels →
     re-run presenter once with measured heights → apply final rects → if
     anything changed, one more `Context::Update()`. Update stage rect.
3. No remount, no reload, no Lua. Panel documents that stay mounted keep their
   state; only body box/class change.

### 2.8 File map

```
assets/
  fonts/LatoLatin-Regular.ttf, LatoLatin-Bold.ttf, LICENSE.txt   (copied, RmlUi 6.3)
  ui/tokens.rcss                 design tokens + dark theme overrides
  ui/kit.rcss                    resets, slider skin, .kit-flow, box-class helpers
  ui/chrome/                     host chrome docs: screen_header, dock_frame,
                                 float_frame, sheet_frame, chip, menu (.rml) + chrome.rcss
  core/manifest.json             bundled core UI plugin
  core/lua/init.lua              registrations: pen.panel, editor screen, preset, commands
  core/ui/pen_panel.rml          pen customization content (no placement, no @media)
  core/ui/pen_panel.rcss
samples/plugins/alt_pen_panel/   desktop dev plugin replacing panel:pen.panel (proves contract)
src/
  main.cpp                       GL context, wiring, event routing, frame order
  app/pen_service.h/.cpp         PenService: pen state, Ink brush, subscriptions
  canvas/canvas.h/.cpp           stroke state + Ink draw, stage-relative coordinates
  ui/rmlui/                      vendored RmlUi 6.3 backend files (5 files, unmodified)
  ui/sdl_file_interface.h/.cpp   Rml::FileInterface over SDL_IOFromFile + AssetPath()
  ui/ui_host.h/.cpp              RmlUi lifecycle, context, fonts, events, render frame
  ui/host_models.h/.cpp          BindPenModel: `pen` model + controllers
  ui/presenter.h/.cpp            pure layout decisions (intents -> Dock/Float/Chip), stage
  ui/layout_store.h/.cpp         WorkspaceLayout <-> layout.json, presets merge
  ui/workbench.h/.cpp            registries, containers, chrome, measure, drag/resize, stage
  plugin/plugin_host.h/.cpp      manifests, capabilities, Lua states, lifecycle
  plugin/lua_api.h/.cpp          sol2 `host.*` bindings
  plugin/commands.h/.cpp         command registry (C++ + Lua handlers)
tests/
  test_pen_service.cpp           clamping, brush rebuild, subscriptions
  test_presenter.cpp             dock/float/chip decisions across viewport sizes and insets
CMakeLists.txt                   FreeType/RmlUi/Lua/sol2/json, notes_app, notes_tests, assets
android/app/build.gradle         shared assets dir for the APK
```

---

## 3. Data models and public Lua API (M1)

### 3.1 C++-backed RmlUi models

Rule: a service is the source of truth; its RmlUi model is a projection built
with `BindFunc` getters/setters; service change notifications dirty only changed
variables. No polling, no Lua per value change.

M1 has one model, `pen` (see `BindPenModel` in §5.2), available to any mounted
document with `data-model="pen"`. Later models (`document`, `tool`, `library`,
`app`, …) follow the same pattern.

M1 model `pen`:

| Variable | Type | Access | Notes |
|---|---|---|---|
| `size_px` | int | read/write | 2..48, writes rebuild the brush. Named `size_px` because RmlUi reserves `size` as a data variable (used by `data-for` loops). |
| `color_index` | int | read/write | index into the 8-color palette |
| `tip` | int | read/write | 0 Pen, 1 Marker, 2 Highlighter |

Controllers callable from data bindings: `select_tip(n)`, `select_color(n)`.

### 3.2 Lua API

All plugins receive a global `host` table whose functions are bound to that
plugin's id and checked against its manifest capabilities.

**M1 namespaces**

```lua
host.ui.register_panel { id, title, icon, rml, rcss = {…},
                         size = { min_width, min_height, preferred_width } }
host.ui.register_screen { id, title, main = "canvas" }   -- or rml/rcss (M2)
host.layout.register_preset { id, screen, panels = { { id, dock = "…", size = "auto" | dp } } }
host.commands.register { id, title, icon, run = function() … end }
host.commands.run(id)
host.pen.get()                         -- { size = int, color_index = int, tip = int }
host.pen.set_size(px) / set_color_index(i) / set_tip(i) / reset()
host.pen.subscribe(function(state) … end)   -- optional; core does not use it
host.pen.limits()                      -- { size_min, size_max, palette_size }
host.log.info / warn / error(fmt, ...)
host.app.version()                     -- API version string
```

Notes:

- `host.pen.set_*` and `host.pen.subscribe` are event-rate. The core pen panel
  uses none of them at runtime.
- Panel controllers with per-element event handlers (`panel:on(element_id, …)`)
  and a DOM facade are **M2**; M1 panels are pure RML + data bindings.
- `require`/`package`, `io`, `os`, `debug` are not available. One entry file per
  plugin in M1.

### 3.3 Manifest

```json
{
  "id": "core.ui",
  "name": "Core UI",
  "version": "0.1.0",
  "ui_api": 1,
  "bundled": true,
  "entry": "lua/init.lua",
  "provides": ["panel:pen.panel", "screen:editor"],
  "permissions": ["ui.register", "commands.register", "pen"]
}
```

- Capabilities in M1: `ui.register` (panels, screens, presets),
  `commands.register`, `pen` (read/write pen state through `host.pen` *and* use
  of the `pen` data model / its controllers in the plugin's RML). `ui.core` is
  reserved for bundled plugins.
- Model access is tied to the `pen` capability in M1. Splitting `pen.read` /
  `pen.write` with a read-only model projection is M2.
- Duplicate panel/screen ids register additional providers. Resolution order:
  `WorkspaceLayout.provider[id]` → bundled core provider → first loaded
  provider.

### 3.4 Registries and lifecycle

- `Workbench` holds `PanelRegistry` (id → ordered provider list),
  `ScreenRegistry`, `PresetRegistry`, and `CommandRegistry`; every entry carries
  its owning `plugin_id`.
- `PluginHost` loads manifests, creates one Lua state per plugin, runs the entry
  with a protected call and an instruction budget, and keeps a per-plugin list
  of registrations and subscriptions.
- Unloading/destroying a plugin removes its providers, commands, presets and
  Lua-callbacks, unmounts its panel documents and closes the state. If a panel
  loses its last provider, its container is removed. (M1 only exercises unload
  at shutdown and on plugin-load failure; hot reload is M2.)
- Lua errors never propagate into C++ UI code: every entry/command/subscriber
  call goes through a protected wrapper that logs the plugin id, error and
  traceback, and returns a failure result.

---

## 4. Theme, kit, and base style injection

### 4.1 Base injection

Every document the workbench loads (panel docs, host chrome docs, later screen
docs) gets the host base stylesheets prepended programmatically:

```cpp
// Workbench ctor: build the base container once from assets/ui/tokens.rcss and
// assets/ui/kit.rcss (read through the file interface, load into a
// Rml::StyleSheetContainer).
//
// On load of a document `doc`:
Rml::SharedPtr<Rml::StyleSheetContainer> combined =
    base_->CombineStyleSheetContainer(*doc->GetStyleSheetContainer());
doc->SetStyleSheetContainer(std::move(combined));
```

- Order: base first, document's own linked RCSS second, so plugin rules win over
  kit defaults.
- Verified RmlUi 6.3 API: `StyleSheetContainer::CombineStyleSheetContainer` and
  `ElementDocument::SetStyleSheetContainer`.
- Consequence: plugin RML only links its own RCSS.

### 4.2 `assets/ui/tokens.rcss` (excerpt)

```css
/* Theme tokens: the only place raw design values live. Themes override them. */
body {
  --background: #f6f1e7;
  --surface: #fffdf8;
  --surface-variant: #f3ede2;
  --surface-variant-hover: #ebe2d3;
  --on-surface: #3b3329;
  --on-surface-muted: #6b6156;
  --border-subtle: #e4dccd;
  --border-strong: #cfc3ae;
  --accent: #3b3329;
  --accent-on: #fffdf8;
  --danger: #c0392b;

  --radius-s: 6dp;
  --radius-m: 9dp;
  --radius-l: 14dp;
  --radius-pill: 999dp;

  --font-s: 13dp;
  --font-m: 15dp;
  --font-l: 18dp;
  --shadow-panel: 0 4dp 16dp #00000024;
  --touch-min: 44dp;
  --scrim: #00000066;
}

@media (theme: dark) {
  body {
    --background: #12110f;
    --surface: #1d1b18;
    --surface-variant: #282521;
    --surface-variant-hover: #322e29;
    --on-surface: #efe9df;
    --on-surface-muted: #b3a898;
    --border-subtle: #35302a;
    --border-strong: #4a433a;
    --accent: #efe9df;
    --accent-on: #1d1b18;
    --shadow-panel: 0 4dp 16dp #00000059;
    --scrim: #000000a6;
  }
}
```

RmlUi specifics used here: `#RRGGBBAA` colors, `var()`, custom properties
inherited down the tree, `@media (theme: dark)` toggled with
`Context::ActivateTheme("dark", true)`.

### 4.3 `assets/ui/kit.rcss` (excerpt)

```css
/* Resets (RmlUi ships no user-agent stylesheet) */
body { margin: 0; padding: 0; }
div { display: block; }
span { display: inline; }
button, input {
  display: inline-block;
  box-sizing: border-box;
  font-family: LatoLatin;
  font-size: var(--font-m);
  color: inherit;
}
button { padding: 0; cursor: pointer; tab-index: auto; }
input { margin: 0; }

/* Adaptive flow: children wrap onto new rows as the panel box narrows.
   Plugins put .kit-flow on a wrapper and give children a flex-basis. */
.kit-flow {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  width: 100%;
  box-sizing: border-box;
}

/* Workbench-applied box classes on the panel document body */
body.box-xs .kit-optional { display: none; }

/* Range slider skin (RmlUi builds these child elements internally).
   RmlUi anchors the track and bar boxes at the top of the input, so the
   margins center a 6dp track and 22dp thumb inside the 32dp-tall input. */
input[type="range"] slidertrack {
  height: 6dp; margin-top: 13dp;
  background-color: var(--border-subtle); border-width: 0; border-radius: 3dp;
}
input[type="range"] sliderprogress {
  height: 6dp; background-color: var(--accent); border-radius: 3dp;
}
input[type="range"] sliderbar {
  width: 22dp; height: 22dp; margin-top: 5dp;
  background-color: var(--surface); border: 2dp var(--accent);
  border-radius: 11dp;
}
input[type="range"] sliderarrowdec,
input[type="range"] sliderarrowinc { width: 0; height: 0; margin: 0; }
```

Chrome styles live in `assets/ui/chrome/chrome.rcss` (host-owned), also using
tokens and loaded after the base.

### 4.4 Fonts and IME

- Fonts: LatoLatin Regular + Bold, loaded by `UiHost` from `assets/fonts/`.
- Text input: `SystemInterface_SDL` activates the OS IME when a RmlUi text input
  is focused; M1 has no text inputs in product UI, the plumbing stays in place
  and `--keyboard-inset` is published for M2 sheets with inputs.

---

## 5. Host code

### 5.1 `PenService` — `src/app/pen_service.h/.cpp`

```cpp
// src/app/pen_service.h
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

#include "ink/brush/brush.h"

enum class PenTip : int { kPressurePen = 0, kMarker = 1, kHighlighter = 2 };

inline constexpr int kMinPenSize = 2;
inline constexpr int kMaxPenSize = 48;
inline constexpr int kDefaultPenSize = 28;

struct Rgba { std::uint8_t r, g, b, a; };

// color_index -> palette entry. Keep in sync with .swatch-N in the core panel.
inline constexpr std::array<Rgba, 8> kPalette = {{
    {0x1e, 0x1e, 0x1e, 0xff}, {0x64, 0x74, 0x8b, 0xff},
    {0xd9, 0x2b, 0x2b, 0xff}, {0xf0, 0x7c, 0x1a, 0xff},
    {0xf2, 0xc2, 0x30, 0xff}, {0x1f, 0x9d, 0x55, 0xff},
    {0x25, 0x63, 0xeb, 0xff}, {0x7c, 0x3a, 0xed, 0xff},
}};

// Source of truth for pen settings. UI (core or third-party, bound or scripted)
// talks to this only through the `pen` model or host.pen.
class PenService {
 public:
  struct State {
    int size = kDefaultPenSize;
    int color_index = 0;
    PenTip tip = PenTip::kPressurePen;
    bool operator==(const State&) const = default;
  };
  using Listener = std::function<void(const State& before, const State& after)>;
  using Subscription = std::uint64_t;

  PenService();

  const State& state() const { return state_; }
  const ink::Brush& brush() const { return brush_; }

  void SetSize(int px);
  void SetColorIndex(int index);
  void SetTip(PenTip tip);
  void Reset();

  Subscription Subscribe(Listener listener);
  void Unsubscribe(Subscription id);

 private:
  void Update(State next);
  void RebuildBrush();

  State state_;
  ink::Brush brush_;
  Subscription next_subscription_ = 1;
  std::vector<std::pair<Subscription, Listener>> listeners_;
};
```

```cpp
// src/app/pen_service.cpp
#include "app/pen_service.h"

#include <SDL3/SDL_log.h>
#include <algorithm>

#include "ink/brush/stock_brushes.h"

namespace {
constexpr float kEpsilon = 0.25f;

ink::BrushFamily FamilyFor(PenTip tip) {
  switch (tip) {
    case PenTip::kMarker: return ink::stock_brushes::Marker();
    case PenTip::kHighlighter: return ink::stock_brushes::Highlighter();
    case PenTip::kPressurePen: break;
  }
  return ink::stock_brushes::PressurePen();
}

ink::Color ColorFor(int index, PenTip tip) {
  const Rgba& c = kPalette[std::clamp(index, 0, int(kPalette.size()) - 1)];
  ink::Color color = ink::Color::FromUint8(c.r, c.g, c.b, c.a);
  if (tip == PenTip::kHighlighter) color = color.WithAlphaFloat(0.4f);
  return color;
}
}  // namespace

PenService::PenService() { RebuildBrush(); }

void PenService::SetSize(int px) {
  State next = state_;
  next.size = std::clamp(px, kMinPenSize, kMaxPenSize);
  Update(next);
}

void PenService::SetColorIndex(int index) {
  State next = state_;
  next.color_index = std::clamp(index, 0, int(kPalette.size()) - 1);
  Update(next);
}

void PenService::SetTip(PenTip tip) {
  if (static_cast<int>(tip) < 0 ||
      static_cast<int>(tip) > static_cast<int>(PenTip::kHighlighter)) return;
  State next = state_;
  next.tip = tip;
  Update(next);
}

void PenService::Reset() { Update(State{}); }

void PenService::Update(State next) {
  if (next == state_) return;
  const State before = state_;
  state_ = next;
  RebuildBrush();
  // Snapshot so listeners may subscribe/unsubscribe during dispatch.
  std::vector<Listener> snapshot;
  snapshot.reserve(listeners_.size());
  for (auto& [id, listener] : listeners_) snapshot.push_back(listener);
  for (auto& listener : snapshot) listener(before, state_);
}

PenService::Subscription PenService::Subscribe(Listener listener) {
  const Subscription id = next_subscription_++;
  listeners_.emplace_back(id, std::move(listener));
  return id;
}

void PenService::Unsubscribe(Subscription id) {
  std::erase_if(listeners_, [id](const auto& e) { return e.first == id; });
}

void PenService::RebuildBrush() {
  absl::StatusOr<ink::Brush> next = ink::Brush::Create(
      FamilyFor(state_.tip), ColorFor(state_.color_index, state_.tip),
      static_cast<float>(state_.size), kEpsilon);
  if (!next.ok()) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Brush::Create failed: %s",
                 next.status().ToString().c_str());
    return;  // keep the previous brush
  }
  brush_ = *next;
}
```

Ink facts relied on: `Brush::Create` accepts any finite `size > epsilon` (our
range 2..48, epsilon 0.25 always succeeds); finished strokes carry their brush,
`InProgressStroke` captures the brush at `Start()`.

### 5.2 `BindPenModel` — `src/ui/host_models.h/.cpp`

```cpp
// src/ui/host_models.h
#pragma once
namespace Rml { class Context; }
class PenService;
void BindPenModel(Rml::Context& context, PenService& pen);
```

```cpp
// src/ui/host_models.cpp
#include "ui/host_models.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/DataModelHandle.h>
#include <RmlUi/Core/Event.h>

#include "app/pen_service.h"

void BindPenModel(Rml::Context& context, PenService& pen) {
  Rml::DataModelConstructor ctor = context.CreateDataModel("pen");
  if (!ctor) return;
  Rml::DataModelHandle model = ctor.GetModelHandle();

  // Service change -> dirty only changed variables -> bound views refresh in
  // the next Context::Update(). Works for every document and plugin.
  // (mutable: DirtyVariable is non-const; RmlUi reserves the name "size", so
  // the model variable is "size_px".)
  pen.Subscribe([model](const PenService::State& before,
                        const PenService::State& after) mutable {
    if (before.size != after.size) model.DirtyVariable("size_px");
    if (before.color_index != after.color_index) model.DirtyVariable("color_index");
    if (before.tip != after.tip) model.DirtyVariable("tip");
  });

  // Getters project the service; setters (used by data-value="size_px") call the
  // service, which rebuilds the Ink brush in C++.
  ctor.BindFunc("size_px",
      [&pen](Rml::Variant& out) { out = pen.state().size; },
      [&pen](const Rml::Variant& in) { pen.SetSize(in.Get<int>()); });
  ctor.BindFunc("color_index",
      [&pen](Rml::Variant& out) { out = pen.state().color_index; },
      [&pen](const Rml::Variant& in) { pen.SetColorIndex(in.Get<int>()); });
  ctor.BindFunc("tip",
      [&pen](Rml::Variant& out) { out = static_cast<int>(pen.state().tip); },
      [&pen](const Rml::Variant& in) {
        pen.SetTip(static_cast<PenTip>(in.Get<int>()));
      });

  // Standard controllers usable by any document with data-model="pen".
  ctor.BindEventCallback("select_tip",
      [&pen](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (!args.empty()) pen.SetTip(static_cast<PenTip>(args[0].Get<int>()));
      });
  ctor.BindEventCallback("select_color",
      [&pen](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (!args.empty()) pen.SetColorIndex(args[0].Get<int>());
      });
}
```

Lifetimes: `PenService` is constructed before the UI stack and outlives the
RmlUi context, so the subscription's `DataModelHandle` is always valid when
called. Correctness check for WP2: confirm two-way `data-value` on a `BindFunc`
variable invokes the setter on slider `change` in RmlUi 6.3; if it does not,
switch the slider to `<input type="range" data-event-change="select_size()">`
with a third controller that reads the element's `value` attribute.

### 5.3 RmlUi integration (`UiHost`) and `SdlFileInterface`

Unchanged in substance from the earlier draft; both are prerequisites:

- Vendor copies from RmlUi 6.3 into `src/ui/rmlui/` (unmodified):
  `RmlUi_Platform_SDL.h/.cpp`, `RmlUi_Renderer_GL3.h/.cpp`,
  `RmlUi_Include_GL3.h`.
- `SdlFileInterface` (`SDL_IOFromFile`/`SDL_ReadIO`/`SDL_SeekIO`/`SDL_TellIO`,
  `AssetPath("…")` → `<exe>/assets/…` on desktop, APK assets on Android) and
  `--plugin <dir>` handling on desktop.
- `UiHost`:
  - ctor: `RmlGL3::Initialize`, `RenderInterface_GL3`, `SystemInterface_SDL`,
    `SdlFileInterface`, `Rml::Initialise`, `CreateContext("main", px_w, px_h)`,
    load LatoLatin Regular/Bold from `assets/fonts/`.
  - `ProcessEvent(const SDL_Event&)` → `RmlSDL::InputEventHandler` (returns
    false = consumed / pointer is on UI).
  - `SendSyntheticMouse(x, y, type)` for stylus samples and hover-sync before
    presses.
  - `OnPixelSizeChanged(w, h)` → render viewport + context dimensions.
  - `Update()` → `context->Update()`; `Render()` → `render.BeginFrame()`,
    `context->Render()`, `render.EndFrame()`.
  - `context()`, `render_width/height`, `root_element()`.
  - dtor: remove context → `Rml::Shutdown` → destroy interfaces → `RmlGL3::Shutdown`.
- GL context in `main.cpp`: desktop GL 4.3 core only; Android GLES 3.2
  (`RmlUi_Renderer_GL3.cpp` compiles `#version 320 es` there). Remove the old
  "try ES 3.0 first on desktop" path.

### 5.4 `Presenter` — `src/ui/presenter.h/.cpp` (pure logic, unit-testable)

```cpp
// src/ui/presenter.h
#pragma once

#include <string>
#include <vector>

struct DpRect { int x = 0, y = 0, w = 0, h = 0; };

enum class DockEdge { kLeft, kRight, kBottom };
enum class Anchor { kTopLeft, kTopRight, kBottomLeft, kBottomRight };
enum class PresentationKind { kHidden, kDocked, kFloating, kChip };

struct PanelIntent {
  enum class Mode { kHidden, kDocked, kFloating } mode = Mode::kHidden;
  DockEdge dock_edge = DockEdge::kBottom;
  int dock_size_dp = 0;  // 0 = auto
  Anchor anchor = Anchor::kBottomRight;
  int dx_dp = 12, dy_dp = 12;
  int width_dp = 320;
  int height_dp = 0;     // 0 = auto
};

struct PanelHints {
  int min_width_dp = 200;
  int min_height_dp = 80;
  int preferred_width_dp = 320;
};

struct PanelRequest {
  std::string panel_id;
  PanelIntent intent;
  PanelHints hints;
  int auto_height_dp = 0;   // measured content height at this width; 0 = not yet known
};

struct Placement {
  PresentationKind kind = PresentationKind::kHidden;
  DockEdge edge = DockEdge::kBottom;  // kDocked
  DpRect frame;                       // container rect (window coords, dp)
  DpRect client;                      // panel doc box inside frame
  bool needs_measure = false;         // auto height still unknown/stale
  int measure_width_dp = 0;           // width to lay out for measuring
};

struct PresentResult {
  std::vector<Placement> placements;  // same order as requests
  DpRect stage;                       // canvas stage after docks (window coords, dp)
};

// usable = window minus safe-area insets; reserved_top = usable.y (below header).
PresentResult Present(const std::vector<PanelRequest>& panels, DpRect usable,
                      int reserved_top_dp);
```

Implementation notes:

- Pure arithmetic, no RmlUi; table-driven unit tests for compact portrait
  (360×780), landscape (780×360), tablet (1280×800), with insets and edge cases
  (huge floats, tiny windows, multiple chips).
- Chrome constants (dp): `kDockStrip = 28`, `kFloatHeader = 36`, `kFloatingMargin = 8`,
  `kChip = 44`, `kMainMinW = 320`, `kMainMinH = 240`, `kAutoSideMaxW = 320`.
- Container geometry: `frame` includes the chrome strip; `client` is the rest:
  - Dock left/right: `frame = {x:0,y:reserved_top,w,stage.h}`, `client = frame`
    below the 28dp dock strip; bottom: `frame = {x:0, y:win_h-h, w:stage.w, h}`,
    client below strip.
  - Float: `frame` from anchor + size; `client` starts 36dp below `frame.y`.
  - Chip: no frame; the workbench rail lays chips out (not the presenter).

### 5.5 `WorkspaceLayout` store — `src/ui/layout_store.h/.cpp`

- JSON via `nlohmann::json`; file `<SDL_GetPrefPath("handwritten-notes", "notes")>/layout.json`.
- `Load()` returns stored layout or `{}`; validation clamps values and drops
  unknown keys; on parse failure starts empty and logs.
- Missing panel entries in a loaded layout are filled from the active preset for
  the current screen (so new panels appear with sane defaults, while existing
  user intents are never overwritten).
- `Save()` writes atomically (temp file + rename where supported).
- CLI for development: `--reset-layout`, `--plugin <dir>`, `--provider <panel_id>=<plugin_id>`.

### 5.6 `Workbench` — `src/ui/workbench.h/.cpp`

```cpp
// src/ui/workbench.h (interface sketch)
class Workbench {
 public:
  // Uses ui.context() and the host-owned file interface inside UiHost.
  Workbench(UiHost& ui, PenService& pen);
  ~Workbench();

  // Registries (called by PluginHost after capability checks).
  void RegisterPanel(std::string plugin_id, PanelDescriptor desc);
  void RegisterScreen(std::string plugin_id, ScreenDescriptor desc);
  void RegisterPreset(std::string plugin_id, PresetDescriptor desc);
  CommandRegistry& commands() { return commands_; }

  void LoadLayout();                       // layout.json + preset defaults
  void ApplyProviderOverrides();           // CLI --provider / layout.provider
  void SetScreen(std::string screen_id);   // M1: only "editor"

  void Update();                           // presenter + measure + Context::Update
  void Render();                           // UiHost::Render
  Recti stage_rect_px() const;             // for Canvas
  void OnPointerStateChanged();            // api host calls when sizes/insets change
  // Chrome click handlers are C++ EventListeners on chrome docs; they call:
  void SetPanelIntent(const std::string& panel_id, PanelIntent intent); // + save + mark dirty
  void HandleBack();                       // close sheet/menu first (M2: screens)

 private:
  // ... descriptors, mounted panels, containers, chrome docs, drag state ...
};
```

Mounted panel record:

```cpp
struct MountedPanel {
  std::string panel_id;
  const PanelDescriptor* provider = nullptr;   // active provider
  Rml::ElementDocument* doc = nullptr;         // plugin RML document
  std::string box_class;                       // "box-s" etc.
  int measured_height_px = 0;
  int measured_width_px = 0;
  std::uint64_t content_revision = 0;
  // current presentation (owned chrome objects: dock/float/sheet/chip frames)
};
```

`Workbench::Update()`:

```cpp
void Workbench::Update() {
  if (dirty_) {
    // 1. Present with last measured heights.
    PresentResult result = Present(CollectRequests(), usable_dp_, header_bottom_dp_);
    // 2. Apply container kinds/rects/box classes for panels whose width or
    //    provider changed; body box uses height:auto for needs_measure panels.
    ApplyPlacements(result, /*pass=*/kMeasure);
    // 3. Lay out: panel docs measure their content now.
    ui_.Update();
    // 4. Read body->GetOffsetHeight() for needs_measure panels; update
    //    MountedPanel::measured_height_px.
    ReadMeasurements();
    // 5. Present again with measured heights and apply final rects.
    result = Present(CollectRequests(), usable_dp_, header_bottom_dp_);
    ApplyPlacements(result, /*pass=*/kFinal);
    // 6. Only pay for a second layout when geometry/classes actually changed.
    if (geometry_changed_) ui_.Update();
    UpdateStageRect(result.stage);
    UpdateChipsAndSheets(result);
    dirty_ = false;
  } else if (geometry_changed_) {          // drag/resize in progress
    ui_.Update();
    UpdateStageRect(/* cached result with patched float rect */);
    geometry_changed_ = false;
  } else {
    ui_.Update();                          // normal frame: native RmlUi update only
  }
}
```

- `MarkDirty()` is called on viewport/inset/theme changes, layout store edits,
  provider changes, plugin load/unload, and when a panel requests relayout
  (M2 for dynamic content; M1: mount/measure).
- **Applying geometry to a panel document** (only on change):

```cpp
void SetDocBox(Rml::Element* body, const Recti& r_px, bool auto_height) {
  body->SetProperty("position", "absolute");
  body->SetProperty("left",   std::to_string(r_px.x) + "px");
  body->SetProperty("top",    std::to_string(r_px.y) + "px");
  body->SetProperty("width",  std::to_string(r_px.w) + "px");
  body->SetProperty("height", auto_height ? "auto" : std::to_string(r_px.h) + "px");
}
void SetBoxClass(Rml::Element* body, std::string& current, const std::string& next) {
  if (current == next) return;
  if (!current.empty()) body->SetClass(current, false);
  body->SetClass(next, true);   // box-xs | box-s | box-m | box-l
  current = next;
}
```

- **Panel document loading**: `ui.context().LoadDocument(provider.rml_path)`;
  combine base + doc RCSS; `doc->Show()`; disallow `data-model` ids other than
  those granted by the plugin's capabilities (M1: only `pen`, requires `pen`).
- **Chrome docs**: host RML from `assets/ui/chrome/`. Each container creates its
  chrome document(s), positions their body via absolute px, wires C++ listeners:
  - `menu-button` click → opens the workbench menu popup (`Float`, `Dock left`,
    `Dock right`, `Dock bottom`, `Reset`).
  - drag on header strip (`pointerdown` on the strip, then host tracks pointer
    until release) → float move; resize grip → resize.
  - Resize live-updates only the float/dock rect (no presenter re-run until
    release); on release: commit intent via `SetPanelIntent` (anchor + dx/dy or
    explicit size), `MarkDirty()`.
  - Floating chrome docs are raised together with the panel doc on press (the
    workbench keeps document z-order within the context; `doc->Show()` /
    `BringToFront` on both docs, chrome above panel).
- **Menu popup**: one host-owned popup doc (`assets/ui/chrome/menu.rml`) with a
  vertical list of buttons built by the workbench; closes on action, scrim tap
  or back.
- **Sheet**: chrome doc with scrim + card; the panel document is positioned in
  the card client box; closing returns to chip.
- **Chips**: host doc per chip on the rail; tap → open sheet for that panel.

### 5.7 Chrome assets (host)

Example `assets/ui/chrome/float_frame.rml`:

```html
<rml>
<head>
  <title>Float frame</title>
  <link type="text/rcss" href="chrome.rcss"/>
</head>
<body class="chrome-float">
  <div class="float-header">
    <span class="float-title" id="title">Panel</span>
    <button class="chrome-btn" id="dock-button">Dock</button>
    <button class="chrome-btn" id="menu-button">…</button>
  </div>
  <div class="resize-grip" id="resize-grip"></div>
</body>
</rml>
```

```css
/* assets/ui/chrome/chrome.rcss (excerpt) */
body.chrome-float { pointer-events: none; width: 100%; height: 100%; }
.float-header {
  display: flex; align-items: center; height: 36dp;
  padding: 0 6dp 0 12dp; pointer-events: auto;
  background-color: var(--surface); color: var(--on-surface);
  border-radius: var(--radius-l) var(--radius-l) 0 0;
  border: 1dp var(--border-subtle); border-bottom-width: 0;
  cursor: move;
}
.float-title { flex-grow: 1; font-size: var(--font-s); font-weight: bold; }
.resize-grip {
  position: absolute; right: 0; bottom: 0; width: 28dp; height: 28dp;
  pointer-events: auto; cursor: resize;
}
.dock-strip { /* 28dp high: grabber, title, menu button */ }
.chip { /* 44dp min touch target */ }
.sheet-scrim { /* var(--scrim), pointer-events: auto */ }
```

Full chrome set for M1: `screen_header.rml` (title, back button, host-owned
actions), `dock_frame.rml`, `float_frame.rml`, `sheet_frame.rml`, `chip.rml`,
`menu.rml`, plus `chrome.rcss`.

### 5.8 `Canvas` — `src/canvas/canvas.h/.cpp`

Extract the existing stroke state and Ink code from `main.cpp` unchanged
(`WindowToCanvas`, `NanosToDuration`, `MakeMouseInput`, `MakePenInput`,
`ClampPressure`, `AppendInput`, finish loop, `Draw`). One addition: the canvas
origin is the stage origin.

```cpp
class Canvas {
 public:
  Canvas(SDL_Window* window, ink::rendering::opengl::OpenGlRenderer& renderer);

  bool IsDrawing() const { return active_input_ != ActiveInput::kNone; }
  // Stage rect in framebuffer pixels; pointer/canvas coords are relative to it.
  void SetStageRect(const Recti& stage_px) { stage_px_ = stage_px; }
  const Recti& stage_rect() const { return stage_px_; }

  void BeginMouseStroke(const ink::Brush& brush, float window_x, float window_y, Uint64 timestamp_ns);
  void AddMousePoint(float window_x, float window_y, Uint64 timestamp_ns);
  void EndMouseStroke(float window_x, float window_y, Uint64 timestamp_ns);

  void BeginPenStroke(const ink::Brush& brush, float window_x, float window_y, Uint64 timestamp_ns, float pressure);
  void AddPenPoint(float window_x, float window_y, Uint64 timestamp_ns, float pressure);
  void EndPenStroke(float window_x, float window_y, Uint64 timestamp_ns, float pressure);

  void Update(Uint64 now_ns);
  bool Draw(const ink::AffineTransform& canvas_to_ndc);
  void Clear();
 private:
  // WindowToCanvas(): window logical px -> fb px, then subtract stage origin.
  // ...
};
```

- `WindowToCanvas` returns `{x * scale_x - stage_px_.x, y * scale_y - stage_px_.y}`.
- `main` handles `SDL_EVENT_PEN_AXIS` into `pen_pressure` and passes pressure
  into the pen calls (Canvas holds no pressure member).

---

## 6. Plugin host

### 6.1 Files

- `src/plugin/plugin_host.h/.cpp` — discovery, manifest parsing (`nlohmann::json`),
  capability checks, Lua state creation, lifecycle, error reporting, instruction
  budget hook.
- `src/plugin/lua_api.h/.cpp` — sol2 bindings for the `host` table.
- `src/plugin/commands.h/.cpp` — command registry + invocation.

Only the main thread touches Lua. Nothing in the render or pen path calls into
Lua unless a registered Lua callback is explicitly invoked by a command or
subscription (core registers none).

### 6.2 Loading a plugin

```cpp
// plugin/plugin_host.cpp (sketch, desktop dev-directory path; LoadBundled does
// the same with files read through the host file interface + luaL_loadbufferx)
bool PluginHost::LoadDir(const std::filesystem::path& dir) {
  Manifest manifest = ParseManifest(dir / "manifest.json");     // throws/logs
  if (manifest.ui_api != 1) { LogError; return false; }
  if (plugins_.contains(manifest.id)) { LogError; return false; }

  auto plugin = std::make_unique<Plugin>(manifest, dir, /*bundled=*/false);

  plugin->lua = std::make_unique<sol::state>();
  plugin->lua->open_libraries(sol::lib::base, sol::lib::table, sol::lib::string,
                              sol::lib::math, sol::lib::utf8);
  BindHostApi(*plugin->lua, *this, *plugin);   // host.* / host.pen.* bound to this plugin

  // Instruction budget for third-party code: 200k VM instructions per host call.
  lua_sethook(plugin->lua->lua_state(), &InstructionHook, LUA_MASKCOUNT, kHookCount);

  sol::protected_function_result result =
      plugin->lua->safe_script_file((dir / manifest.entry).string(),
                                    sol::script_pass_on_error);
  if (!result.valid()) {
    sol::error err = result;
    LogError(manifest.id, err.what());           // plugin disabled
    UnregisterPlugin(manifest.id);               // remove partial registrations
    return false;
  }
  plugins_.emplace(manifest.id, std::move(plugin));
  return true;
}
```

- `core.ui` is copied to `<exe>/assets/core/` (desktop) and into the APK
  (Android) by the existing asset copy / Gradle asset dir; loaded first with
  `bundled = true` (all M1 capabilities granted; budget hook still installed
  with a generous cap or skipped for bundled plugins).
- **Bundled plugins are read through the host file interface**
  (`SdlFileInterface`, i.e. `SDL_IOFromFile`) into memory and executed with
  `luaL_loadbufferx` + protected `lua_pcall`, so the same path works with APK
  assets on Android. `safe_script_file` is only used by `LoadDir` for desktop
  dev plugin directories (`--plugin`). Descriptor `rml`/`rcss` paths are
  resolved against the plugin root at registration time:
  `AssetPath("core/ui/pen_panel.rml")` for bundled plugins (relative asset path
  on Android) or the directory path for dev plugins.
- Dev/third-party plugins: desktop `--plugin <dir>` (repeatable). Android
  third-party loading is M2.
- Every registration call checks the plugin's manifest permissions and is
  recorded on the `Plugin` for cleanup. A failed call raises a Lua error, which
  the protected wrapper turns into a logged failure.
- Every Lua call (`safe_script_file`, command `run`, `pen.subscribe` callbacks)
  goes through `InvokeProtected(plugin, fn)` which catches `sol::error`, logs
  `[plugin_id] message`, and counts calls/timing for the perf HUD.

### 6.3 Host API bindings (M1)

`BindHostApi(state, host, plugin)` creates:

- `host.ui.register_panel(table)`: required `id` (lowercase `[a-z0-9_.-]+`),
  `title`, `rml`; optional `icon`, `rcss` array, `size` table
  (`{min_width, min_height, preferred_width}` in dp). Paths must resolve inside
  the plugin directory. Requires `ui.register`. Registers with the workbench
  (which validates the RML loads later and marks the presenter dirty).
- `host.ui.register_screen(table)`: `id`, `title`, `main = "canvas"` (M1).
  Requires `ui.register`.
- `host.layout.register_preset(table)`: `id`, `screen`, `panels` array of
  `{ id, dock = "left"|"right"|"bottom", size = "auto" | <dp> }` or
  `{ id, float = { anchor, dx, dy, width, height } }`. Requires `ui.register`.
- `host.commands.register(table)`: `id`, `title`, optional `icon`, `run`
  (Lua function). Requires `commands.register`.
- `host.commands.run(id)`: runs a registered command (C++ or Lua).
- `host.pen.*`: `get`, `set_size`, `set_color_index`, `set_tip`, `reset`,
  `subscribe`, `limits`; `get`/`limits`/`subscribe` need `pen` permission (M1
  single capability); setters need `pen` too. Lua errors inside commands or
  subscriber callbacks are caught and logged; a failing subscriber is removed.
- `host.log.*`, `host.app.version()`.

"Hidden" plugin checks: `register_panel` for an id already registered by another
plugin is allowed (provider list); all path access goes through the plugin's
directory + host file interface.

---

## 7. Core plugin bundle (M1)

Location: `assets/core/` (desktop: next to exe under `assets/core`; Android:
inside APK assets). Loaded first by the plugin host.

```
assets/core/
  manifest.json
  lua/init.lua
  ui/pen_panel.rml
  ui/pen_panel.rcss
```

### 7.1 `assets/core/manifest.json`

```json
{
  "id": "core.ui",
  "name": "Core UI",
  "version": "0.1.0",
  "ui_api": 1,
  "bundled": true,
  "entry": "lua/init.lua",
  "provides": ["panel:pen.panel", "screen:editor"],
  "permissions": ["ui.register", "commands.register", "pen"]
}
```

### 7.2 `assets/core/lua/init.lua`

```lua
-- Core UI plugin: composition only.
--
-- The pen panel is content: it has no position, no slot and no screen-size
-- logic. The workbench wraps it in a container; the user decides where it lives.
host.ui.register_panel {
  id = "pen.panel",
  title = "Pen",
  icon = "pen",
  rml = "ui/pen_panel.rml",
  rcss = { "ui/pen_panel.rcss" },
  -- Presentation hints only (dp); used for measuring and clamping.
  size = { min_width = 200, min_height = 88, preferred_width = 320 },
}

-- The editor's main content is the host-rendered Ink canvas.
host.ui.register_screen { id = "editor", title = "Editor", main = "canvas" }

-- First-run preset: initial workspace layout only. The user's layout.json
-- overrides it; the user can float, dock or resize the panel at any time.
host.layout.register_preset {
  id = "core.editor",
  screen = "editor",
  panels = {
    { id = "pen.panel", dock = "bottom", size = "auto" },
  },
}

host.commands.register {
  id = "pen.reset",
  title = "Reset pen",
  icon = "undo",
  run = function() host.pen.reset() end,
}
```

### 7.3 `assets/core/ui/pen_panel.rml`

```html
<rml>
<head>
  <title>Pen</title>
  <link type="text/rcss" href="pen_panel.rcss"/>
</head>
<body class="pen-panel" data-model="pen">
  <div class="pen-flow kit-flow">
    <div class="pen-group tips">
      <button class="tip" data-class-selected="tip == 0" data-event-click="select_tip(0)">Pen</button>
      <button class="tip" data-class-selected="tip == 1" data-event-click="select_tip(1)">Marker</button>
      <button class="tip" data-class-selected="tip == 2" data-event-click="select_tip(2)">Highlighter</button>
    </div>

    <div class="pen-group size">
      <span class="size-label kit-optional">Size</span>
      <input class="size-slider" type="range" min="2" max="48" step="1" data-value="size_px"/>
      <span class="size-value">{{ size_px }}</span>
    </div>

    <div class="pen-group swatches">
      <button class="swatch swatch-0" data-class-selected="color_index == 0" data-event-click="select_color(0)"></button>
      <button class="swatch swatch-1" data-class-selected="color_index == 1" data-event-click="select_color(1)"></button>
      <button class="swatch swatch-2" data-class-selected="color_index == 2" data-event-click="select_color(2)"></button>
      <button class="swatch swatch-3" data-class-selected="color_index == 3" data-event-click="select_color(3)"></button>
      <button class="swatch swatch-4" data-class-selected="color_index == 4" data-event-click="select_color(4)"></button>
      <button class="swatch swatch-5" data-class-selected="color_index == 5" data-event-click="select_color(5)"></button>
      <button class="swatch swatch-6" data-class-selected="color_index == 6" data-event-click="select_color(6)"></button>
      <button class="swatch swatch-7" data-class-selected="color_index == 7" data-event-click="select_color(7)"></button>
    </div>
  </div>
</body>
</rml>
```

No Lua runs for slider drags, swatch taps or tip taps: `data-value`, model
getters/setters and the two host controllers handle everything in C++.

### 7.4 `assets/core/ui/pen_panel.rcss`

```css
/* Panel-specific skin and content layout only.
   No screen queries, no positioning, no knowledge of which container it is in:
   the workbench owns the container box, the kit owns resets, slider skin and
   .kit-flow wrapping, tokens own colors/radii/typography. */
body.pen-panel {
  box-sizing: border-box;
  padding: 10dp 14dp;
  background-color: var(--surface);
  color: var(--on-surface);
  border: 1dp var(--border-subtle);
  border-radius: var(--radius-l);
  box-shadow: var(--shadow-panel);
}

/* Groups wrap onto new rows when the container is narrow (.kit-flow parent). */
.pen-group {
  display: flex;
  align-items: center;
  flex-grow: 1;
  flex-shrink: 1;
  flex-basis: 150dp;
  padding: 4dp 6dp;
}

/* ---- tips ---- */
.tip {
  flex-grow: 1;
  height: 40dp;
  border-radius: var(--radius-m);
  background-color: var(--surface-variant);
  color: var(--on-surface-muted);
  font-size: var(--font-s);
  font-weight: bold;
  transition: background-color 0.12s ease-out, color 0.12s ease-out;
}
.tip + .tip { margin-left: 8dp; }
.tip:hover { background-color: var(--surface-variant-hover); }
.tip.selected { background-color: var(--accent); color: var(--accent-on); }

/* ---- size ---- */
.size-label { margin-right: 6dp; font-size: var(--font-s); }
.size-slider {
  flex-grow: 1; flex-shrink: 1; flex-basis: 80dp;
  height: 32dp; margin-right: 8dp;
}
.size-value { width: 26dp; text-align: right; font-weight: bold; }

/* ---- colors ---- */
.swatches { flex-wrap: wrap; justify-content: space-between; }
.swatch {
  width: 28dp; height: 28dp; margin: 2dp;
  border-radius: 15dp; border: 2dp var(--surface);
}
.swatch:hover { border-color: var(--border-strong); }
.swatch.selected { border-color: var(--on-surface); }

/* Mirror kPalette in src/app/pen_service.h (Lean would generate both in M2) */
.swatch-0 { background-color: #1e1e1e; }
.swatch-1 { background-color: #64748b; }
.swatch-2 { background-color: #d92b2b; }
.swatch-3 { background-color: #f07c1a; }
.swatch-4 { background-color: #f2c230; }
.swatch-5 { background-color: #1f9d55; }
.swatch-6 { background-color: #2563eb; }
.swatch-7 { background-color: #7c3aed; }
```

Resulting behavior without any plugin-side breakpoints:

- Default 360dp phone: bottom Dock, auto height measured from wrapped content
  (tips row, size row, swatch row at narrow widths), canvas stage above it.
- User floats it and drags it wider: groups fit on fewer rows; auto height
  shrinks; surface fills the container.
- User docks it right on a tablet: 288dp column; groups wrap/stack; inbox
  `box-s` class is set by the workbench.
- User shrinks it below 200dp: presenter clamps to `min_width`; in `box-xs`
  `.kit-optional` labels hide automatically via kit.

---

## 8. Dev replacement plugin (proves replaceability)

`samples/plugins/alt_pen_panel/` (desktop-only sample, loaded with `--plugin`):

```
manifest.json
lua/init.lua
ui/pen_panel_alt.rml
ui/pen_panel_alt.rcss
```

```json
{
  "id": "sample.alt_pen_panel",
  "name": "Alt Pen Panel (sample)",
  "version": "0.1.0",
  "ui_api": 1,
  "entry": "lua/init.lua",
  "provides": ["panel:pen.panel"],
  "permissions": ["ui.register", "commands.register", "pen"]
}
```

```lua
-- Replaces the provider for the existing panel id. The user's placement,
-- size and visibility for "pen.panel" are kept; only the content changes.
host.ui.register_panel {
  id = "pen.panel",
  title = "Ink",
  icon = "pen",
  rml = "ui/pen_panel_alt.rml",
  rcss = { "ui/pen_panel_alt.rcss" },
  size = { min_width = 200, min_height = 88, preferred_width = 300 },
}

host.commands.register {
  id = "ink.cycle_tip",
  title = "Cycle tip",
  run = function()
    host.pen.set_tip((host.pen.get().tip + 1) % 3)
  end,
}
```

The alt RML uses a genuinely different structure (e.g. a color strip above a
two-column "tip + size" row, showing `{{ size }}px` in a label that only shows in
`box-m`+ boxes) while still binding to the same `pen` model; it includes no
`@media`. Load with:

```powershell
.\build\windows-x64\notes.exe --plugin samples\plugins\alt_pen_panel --provider pen.panel=sample.alt_pen_panel
```

---

## 9. Work packages and order

### WP0 — Dependencies, vendor copies, assets

Steps:

1. Copy RmlUi 6.3 backend files into `src/ui/rmlui/` and fetch fonts, exactly as
   before:

```powershell
New-Item -ItemType Directory -Force assets/fonts | Out-Null
'LatoLatin-Regular.ttf','LatoLatin-Bold.ttf','LICENSE.txt' | ForEach-Object {
  Invoke-WebRequest "https://raw.githubusercontent.com/mikke89/RmlUi/6.3/Samples/assets/$_" -OutFile "assets/fonts/$_"
}
New-Item -ItemType Directory -Force src/ui/rmlui | Out-Null
'Backends/RmlUi_Platform_SDL.h','Backends/RmlUi_Platform_SDL.cpp',
'Backends/RmlUi_Renderer_GL3.h','Backends/RmlUi_Renderer_GL3.cpp',
'Backends/RmlUi_Include_GL3.h' | ForEach-Object {
  Invoke-WebRequest "https://raw.githubusercontent.com/mikke89/RmlUi/6.3/$_" -OutFile "src/ui/rmlui/$(Split-Path $_ -Leaf)"
}
```

2. Create host assets: `assets/ui/tokens.rcss`, `assets/ui/kit.rcss`,
   `assets/ui/chrome/*` (§4, §5.7).
3. Create the core plugin bundle (`assets/core/...`, §7) and the sample plugin
   (`samples/plugins/alt_pen_panel/...`, §8).

### WP1 — CMake (FreeType, RmlUi, Lua 5.4 as C++, sol2, nlohmann/json)

Add after the Ink block; replace the target section as below. Keep the existing
`/Zc:__cplusplus` flag on `notes_app`.

```cmake
# --- Static dependencies -----------------------------------------------------
set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build dependencies as static libraries" FORCE)

# FreeType (RmlUi font engine)
FetchContent_Declare(freetype
  GIT_REPOSITORY https://github.com/freetype/freetype.git
  GIT_TAG VER-2-13-3 GIT_SHALLOW TRUE SYSTEM EXCLUDE_FROM_ALL)
set(FT_DISABLE_ZLIB ON CACHE BOOL "" FORCE)
set(FT_DISABLE_BZIP2 ON CACHE BOOL "" FORCE)
set(FT_DISABLE_PNG ON CACHE BOOL "" FORCE)
set(FT_DISABLE_HARFBUZZ ON CACHE BOOL "" FORCE)
set(FT_DISABLE_BROTLI ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(freetype)
if(NOT TARGET Freetype::Freetype)
  add_library(Freetype::Freetype ALIAS freetype-interface)
endif()

# RmlUi 6.3
set(CMAKE_DISABLE_FIND_PACKAGE_Freetype ON CACHE BOOL "" FORCE)
set(RMLUI_SAMPLES OFF CACHE BOOL "" FORCE)
set(RMLUI_LUA_BINDINGS OFF CACHE BOOL "" FORCE)   # host-owned sol2 bindings instead
FetchContent_Declare(RmlUi
  GIT_REPOSITORY https://github.com/mikke89/RmlUi.git
  GIT_TAG 6.3 GIT_SHALLOW TRUE SYSTEM EXCLUDE_FROM_ALL)
FetchContent_MakeAvailable(RmlUi)

# Lua 5.4, compiled as C++ so sol2/Lua errors unwind C++ frames properly
FetchContent_Declare(lua
  GIT_REPOSITORY https://github.com/lua/lua.git
  GIT_TAG v5.4.9 GIT_SHALLOW TRUE
  SOURCE_SUBDIR no-cmake-here)
FetchContent_MakeAvailable(lua)
file(GLOB LUA_SOURCES CONFIGURE_DEPENDS "${lua_SOURCE_DIR}/*.c")
list(FILTER LUA_SOURCES EXCLUDE REGEX "(lua|luac|ltests)\\.c$")
add_library(lua54 STATIC ${LUA_SOURCES})
set_source_files_properties(${LUA_SOURCES} PROPERTIES LANGUAGE CXX)
target_include_directories(lua54 PUBLIC "${lua_SOURCE_DIR}")
target_compile_definitions(lua54 PRIVATE _CRT_SECURE_NO_WARNINGS)

# sol2 (header-only)
FetchContent_Declare(sol2
  GIT_REPOSITORY https://github.com/ThePhD/sol2.git
  GIT_TAG v3.3.0 GIT_SHALLOW TRUE
  SOURCE_SUBDIR no-cmake-here)
FetchContent_MakeAvailable(sol2)
add_library(sol2 INTERFACE)
target_include_directories(sol2 INTERFACE "${sol2_SOURCE_DIR}/include")
target_link_libraries(sol2 INTERFACE lua54)

# JSON (manifests + layout.json)
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(JSON_Install OFF CACHE BOOL "" FORCE)
FetchContent_Declare(json
  GIT_REPOSITORY https://github.com/nlohmann/json.git
  GIT_TAG v3.11.3 GIT_SHALLOW TRUE SYSTEM EXCLUDE_FROM_ALL)
FetchContent_MakeAvailable(json)

# --- Application -------------------------------------------------------------
if(ANDROID)
  set(NOTES_SDL_TARGET SDL3::SDL3)
else()
  set(NOTES_SDL_TARGET SDL3::SDL3-static)
endif()

add_library(notes_app STATIC
  src/app/pen_service.cpp
  src/canvas/canvas.cpp
  src/ui/sdl_file_interface.cpp
  src/ui/ui_host.cpp
  src/ui/host_models.cpp
  src/ui/presenter.cpp
  src/ui/layout_store.cpp
  src/ui/workbench.cpp
  src/plugin/plugin_host.cpp
  src/plugin/lua_api.cpp
  src/plugin/commands.cpp
  src/ui/rmlui/RmlUi_Platform_SDL.cpp
  src/ui/rmlui/RmlUi_Renderer_GL3.cpp
)
target_include_directories(notes_app PUBLIC src)
target_link_libraries(notes_app PUBLIC
  ${NOTES_SDL_TARGET}
  ink::rendering_opengl
  RmlUi::Core
  sol2
  nlohmann_json::nlohmann_json
)
target_compile_definitions(notes_app PUBLIC RMLUI_SDL_VERSION_MAJOR=3)

if(ANDROID)
  target_link_libraries(notes_app PUBLIC GLESv3)
  add_library(main SHARED src/main.cpp)
  target_link_libraries(main PRIVATE notes_app ${NOTES_SDL_TARGET})
else()
  add_executable(notes src/main.cpp)
  target_link_libraries(notes PRIVATE notes_app ${NOTES_SDL_TARGET})
  add_custom_command(TARGET notes POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/assets"
            "$<TARGET_FILE_DIR:notes>/assets")
endif()

if(NOT ANDROID AND (MSVC OR
    (CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND
     CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")))
  target_compile_options(notes_app PUBLIC
    "$<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>")
endif()
```

Gradle (`android/app/build.gradle`, inside `android { }`):

```groovy
    sourceSets {
        main {
            assets.srcDirs += ['../../assets']
        }
    }
```

Unit tests (no window/GL needed; plain asserts, exit code = failures):

```cmake
enable_testing()
add_executable(notes_tests
  tests/test_pen_service.cpp
  tests/test_presenter.cpp
  src/app/pen_service.cpp
  src/ui/presenter.cpp
)
target_include_directories(notes_tests PRIVATE src)
target_link_libraries(notes_tests PRIVATE ${NOTES_SDL_TARGET} ink::brush)
add_test(NAME notes_tests COMMAND notes_tests)
```

Notes / risks:

- `lua/lua` has no CMake project: `SOURCE_SUBDIR no-cmake-here` populates sources
  without `add_subdirectory`. Compiling `.c` as C++ needs no extra glue; Lua
  headers already use `extern "C"` guards.
- RmlUi/FreeType must be static (`BUILD_SHARED_LIBS OFF` set before both).
- If `find_package(Freetype)` inside RmlUi misbehaves, the
  `CMAKE_DISABLE_FIND_PACKAGE_Freetype` + alias target combination makes RmlUi
  use the fetched target (RmlUi only checks `TARGET Freetype::Freetype`).
- On Android, `libmain.so` grows by RmlUi + FreeType + Lua; acceptable for M1.
- Compiling Lua as C++ requires `SOL_USING_CXX_LUA=1` on the `sol2` interface
  target (otherwise sol2 wraps the Lua headers in `extern "C"` and links fail).
- sol2 3.3.0's bundled `optional<T&>::emplace()` does not compile under clang
  22; the fetched copy is patched at configure time (`optional_implementation.hpp`).
- FreeType's Windows version resource (`ftver.rc`) is filtered out of the
  `freetype` target; it is a DLL resource and its `rc.exe` step can stall.
- `notes_tests` also covers `layout_store` (JSON round-trip, validation,
  clamping, atomic-ish file save).

### WP2 — PenService + model binding

- Add `src/app/pen_service.h/.cpp` (§5.1), `src/ui/host_models.h/.cpp` (§5.2).
- Unit-test `PenService` (clamping, highlighter alpha, brush rebuild on change,
  subscriber add/remove, Reset).
- Early RmlUi check (throw-away test doc): `data-value` + `BindFunc` setter works
  for `<input type="range">`; `DirtyVariable` from inside a setter updates the
  `{{ size }}` text and slider on the next `Context::Update()`.

### WP3 — SdlFileInterface + UiHost + GL context

- Implement `SdlFileInterface` / `AssetPath` as in the earlier draft
  (`SDL_IOFromFile`, relative APK asset fallback on Android; desktop base path +
  `assets/`). Add plugin-directory mapping for `--plugin` (desktop).
- Implement `UiHost` (§5.3): RmlUi lifecycle, GL loader init, fonts, event
  feeding, synthetic mouse, resize, update/render.
- `main.cpp`: desktop GL 4.3 core only; Android GLES 3.2; keep
  `SDL_HINT_PEN_MOUSE_EVENTS=0`, `SDL_HINT_PEN_TOUCH_EVENTS=0`, and default
  `SDL_HINT_TOUCH_MOUSE_EVENTS` (synthetic mouse from finger).

### WP4 — Presenter, layout store, Workbench

1. `src/ui/presenter.h/.cpp` (§5.4) + table-driven unit tests.
2. `src/ui/layout_store.h/.cpp` (§5.5).
3. Host chrome assets (§5.7) + `BaseStyles` loading/combining (§4.1).
4. `src/ui/workbench.h/.cpp` (§5.6):
   - registries; panel/screen/preset descriptors and provider resolution;
   - mount/unmount panel documents (Show, base injection, geometry, box class);
   - presenter application; measuring; box classes; second Update only on change;
   - container chrome docs, z-order, drag/resize with clamp and commit;
   - menu popup, chips, sheets, panel rail; screen header (title, back, menu);
   - stage rect and env properties/themes; `MarkDirty` triggers.
5. Acceptance unit/integration checks inside the app with a scratch harness:
   present-dock-bottom auto measure, float clamp, chip fallback, layout
   save/load round-trip.

### WP5 — Plugin host + Lua API

- `CommandRegistry` (C++ commands with `std::function<void()>` and Lua commands
  via protected call).
- `PluginHost` and `BindHostApi` (§6): manifest parsing/validation (nlohmann
  JSON), capability checks, per-plugin `sol::state`, `host` table, protected
  invocation, instruction-budget hook, registration tracking, unload.
- Load order at boot: core plugin from `assets/core`; then `--plugin` dirs;
  apply `--provider` overrides; load layout; mount default screen.
- Error path: plugin load failure logs and continues with remaining plugins; no
  partial registrations left behind.

### WP6 — Core plugin + sample plugin

- Files exactly as §7 and §8.
- Manual test: replace provider with the sample plugin using `--plugin` and
  `--provider pen.panel=sample.alt_pen_panel`; pen panel keeps its user layout
  and drives the same `PenService`.

### WP7 — Canvas extraction + main loop wiring

- Extract `Canvas` (§5.8) from `main.cpp`; stage-relative conversion.
- Construction order in `main`:

```cpp
PenService pen;                                   // outlives UI (service + model)
// ... Ink renderer (existing) ...
UiHost ui(glc.window, width, height);             // dies before pen
Workbench workbench(ui, pen);                     // needs ui + pen; registers `pen` model
workbench.LoadLayout();
PluginHost plugins(workbench, ui);
plugins.LoadBundled("core");                      // reads assets/core via the host file interface
for (auto& dir : dev_plugin_dirs) plugins.LoadDir(dir);   // desktop dev plugins (--plugin)
workbench.ApplyProviderOverrides();               // CLI --provider + layout.provider
workbench.SetScreen("editor");
```

- Event routing per frame (mouse/touch/keyboard/pen rules as in the earlier
  plan, with the workbench owning chrome drags internally):

```cpp
while (SDL_PollEvent(&event)) {
  switch (event.type) {
    case SDL_EVENT_QUIT: running = false; break;
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
      ui.OnPixelSizeChanged(event.window.data1, event.window.data2);
      workbench.MarkDirty();
      break;
    case SDL_EVENT_KEY_DOWN:
      if (!ui.ProcessEvent(event)) break;              // consumed by RmlUi/workbench
      if (event.key.key == SDLK_ESCAPE) { if (!workbench.HandleBack()) running = false; }
      else if (event.key.key == SDLK_C && !(event.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)))
        canvas.Clear();
      break;
    case SDL_EVENT_KEY_UP:
    case SDL_EVENT_TEXT_INPUT:
    case SDL_EVENT_TEXT_EDITING:
      ui.ProcessEvent(event);
      break;
    case SDL_EVENT_MOUSE_MOTION:
      if (!canvas.IsDrawing()) ui.ProcessEvent(event);
      break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
      if (event.button.button != SDL_BUTTON_LEFT) { ui.ProcessEvent(event); break; }
      if (canvas.IsDrawing()) break;
      ui.SendSyntheticMouse(event.button.x, event.button.y, SDL_EVENT_MOUSE_MOTION);
      if (!ui.ProcessEvent(event)) break;              // UI / workbench chrome owns it
      canvas.BeginMouseStroke(pen.brush(), event.button.x, event.button.y, event.button.timestamp);
      break;
    case SDL_EVENT_MOUSE_BUTTON_UP:
      if (canvas.IsDrawing()) {
        canvas.EndMouseStroke(event.button.x, event.button.y, event.button.timestamp);
        SDL_CaptureMouse(false);
      } else {
        ui.ProcessEvent(event);
      }
      break;
    case SDL_EVENT_MOUSE_WHEEL: ui.ProcessEvent(event); break;
    case SDL_EVENT_PEN_AXIS:
      if (event.paxis.axis == SDL_PEN_AXIS_PRESSURE) pen_pressure = ClampPressure(event.paxis.value);
      break;
    case SDL_EVENT_PEN_DOWN:
      if (canvas.IsDrawing()) break;
      ui.SendSyntheticMouse(event.ptouch.x, event.ptouch.y, SDL_EVENT_MOUSE_MOTION);
      if (!ui.SendSyntheticMouse(event.ptouch.x, event.ptouch.y, SDL_EVENT_MOUSE_BUTTON_DOWN)) {
        pen_on_ui = true; break;
      }
      pen_on_ui = false;
      canvas.BeginPenStroke(pen.brush(), event.ptouch.x, event.ptouch.y, event.ptouch.timestamp, pen_pressure);
      break;
    case SDL_EVENT_PEN_MOTION:
      if (canvas.IsDrawing())
        canvas.AddPenPoint(event.pmotion.x, event.pmotion.y, event.pmotion.timestamp, pen_pressure);
      else
        ui.SendSyntheticMouse(event.pmotion.x, event.pmotion.y, SDL_EVENT_MOUSE_MOTION);
      break;
    case SDL_EVENT_PEN_UP:
      if (canvas.IsDrawing()) {
        canvas.EndPenStroke(event.ptouch.x, event.ptouch.y, event.ptouch.timestamp, pen_pressure);
        SDL_CaptureMouse(false);
      } else if (pen_on_ui) {
        ui.SendSyntheticMouse(event.ptouch.x, event.ptouch.y, SDL_EVENT_MOUSE_BUTTON_UP);
        pen_on_ui = false;
      }
      break;
    default:
      if (event.type == SDL_EVENT_WINDOW_MOUSE_LEAVE) {
        ui.ProcessEvent(event);                      // resets hover state
      } else if (event.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
        ui.ProcessEvent(event);                      // RmlSDL updates dp ratio
        workbench.MarkDirty();
      }
      break;
  }
}
```

`SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED` and `SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED`
must both mark the workbench dirty (and update dp-based inset/chrome values via
the scale exposed by `UiHost`).

- Frame:

```cpp
canvas.Update(SDL_GetTicksNS());
workbench.Update();                               // presenter + measure + Context::Update
const Recti stage = workbench.stage_rect_px();
canvas.SetStageRect(stage);

SDL_GetWindowSizeInPixels(glc.window, &width, &height);
gl.Viewport(0, 0, width, height);
gl.ClearColor(kPaperR, kPaperG, kPaperB, 1.0f);
gl.Clear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

bool draw_ok = true;
if (stage.w > 0 && stage.h > 0) {
  gl.Viewport(stage.x, height - stage.y - stage.h, stage.w, stage.h);
  draw_ok = canvas.Draw(CanvasToNdc(stage.w, stage.h));
}
workbench.Render();                               // RmlUi BeginFrame/Render/EndFrame, restores GL state
if (!draw_ok) running = false;
SDL_GL_SwapWindow(glc.window);
```

- Teardown order: inner scope `{ ui, workbench, plugins }` before
  `renderer->Destroy()` / `SDL_GL_DestroyContext` / `SDL_Quit`; plugins are
  destroyed before the workbench (they reference its registries), workbench
  before `UiHost` (RmlUi shutdown calls into the render interface).

### WP8 — Perf instrumentation and checks

- `PluginHost` counts protected Lua invocations (`lua_calls`) and time spent.
- `Workbench` exposes `last_update_ms`, `presenter_runs`, `measures`,
  `documents_loaded`; `main` samples Update/Render/Canvas timings behind
  `--perf-log` (aggregate every 120 frames). No on-screen HUD in M1.
- Target invariants verified manually and by reading the counters:
  - dragging the slider, tapping swatches/tips, drawing with the pen:
    `lua_calls` does not increase;
  - resize/rotate with layout settled: `documents_loaded` unchanged,
    `lua_calls` unchanged, no extra `measures`;
  - idle frame: one `Context::Update`, no presenter run, no measure.

---

## 10. Verification checklist (Definition of Done for M1)

### Build

- [ ] `cmake --preset windows-x64` and `cmake --build --preset windows-x64`
      succeed; first configure fetches FreeType, RmlUi, Lua, sol2, json.
- [ ] Android `.\gradlew.bat assembleDebug` builds; APK contains `assets/ui`,
      `assets/core`, `assets/fonts`.
- [ ] `pen_service` and `presenter` unit tests pass (`ctest` or standalone test
      target wired into `notes_app` tests, no UI needed).

### Core UI through the core plugin

- [ ] App boots into the `editor` screen: Ink canvas in the stage, workbench
      header at top, pen panel docked at the bottom with auto-measured height,
      LatoLatin text, dark/light tokens applied per system theme.
- [ ] Slider, swatches and tip buttons change the brush for new strokes; old
      strokes unchanged; `{{ size }}` follows the slider.
- [ ] Drawing on the canvas works everywhere outside UI; pressing on panel
      background/chrome never draws.

### User placement

- [ ] Panel menu → Float: panel becomes a floating window with header and
      resize grip; dragging the header moves it under pointer/touch and clamps
      at usable edges; dragging the grip resizes within min/max; it stays on top
      when pressed; layout.json records anchor/dx/dy/width/height; restart
      restores it.
- [ ] Menu → Dock right / Dock left / Dock bottom: panel becomes a real dock
      where there is room; canvas stage shrinks accordingly; resize grip changes
      the dock size (explicit `dock_size_dp`).
- [ ] Menu → Reset: panel returns to the preset default (bottom dock, auto size)
      and canvas stage returns to full size.
- [ ] Shrink a desktop window so a right dock would leave < 320dp for the
      canvas: the panel collapses to a rail chip; tapping opens a modal sheet
      over the canvas; closing returns to the chip; widening the window restores
      the right dock automatically without reload or Lua.
- [ ] A float larger than the window is clamped; if it cannot be shown at
      usable size it becomes a chip + sheet with its stored intent preserved.
- [ ] Rotation / foldable / Android split-screen: same behavior on device; one
      panel doc, no reload, no Lua calls on resize.

### Pen interactions stay native

- [ ] With `--perf-log`: during slider drags, swatch/tip taps and drawing,
      `lua_calls` stays constant (no Lua on pen/UI value path).
- [ ] Workbench presenter does not run on idle frames; `Context::Update` only.

### Replaceability

- [ ] `notes.exe --plugin samples\plugins\alt_pen_panel --provider pen.panel=sample.alt_pen_panel`
      shows the alternate UI in the same container/placement the user already
      had for `pen.panel`; its controls drive the same `PenService`; `pen.reset`
      command still works; restarting without the flags restores the core panel.
- [ ] Removing a provider's plugin (simulated by loading the dev plugin with a
      broken entry) leaves the core panel active and logs a clear plugin error.

### Stylus / touch / desktop input

- [ ] Windows mouse, touch simulation via SDL hint, and stylus (if available):
      UI first look; stylus down on panel controls does not draw; stylus down on
      canvas draws with pressure and does not activate the panel under the last
      hover position; finger touch draws via synthetic mouse on canvas and
      operates controls/panel drag/resize via synthetic mouse.
- [ ] `Esc`/back closes menu/sheet first, otherwise quits; `C` clears canvas
      only when UI did not consume the key.

---

## 11. Risks and things to verify early

| Risk | Where it bites | Mitigation / verification |
|---|---|---|
| `data-value` + `BindFunc` setter direction | WP2 | Throw-away test before building the panel; fallback: `data-event-change` controller reading the slider value |
| StyleSheetContainer combining / base injection order | WP4 | Smoke test with tokens + kit + panel RCSS; fallback: plugin RML links `host://ui/kit.rcss` virtual paths in the file interface |
| Measuring auto height causes feedback loops (box class changes height) | WP4 | Compute box class from target width first, measure once; document that `.kit-flow` heights depend only on width/class; test in presenter/workbench harness |
| RmlUi percentage/flex quirks with `flex-basis` on form controls | WP4/§7.4 | Tune `.pen-group` basis values in the core RCSS only; presenter unaffected |
| Chrome docs eating pointer input over panel content | WP4 | Chrome frame bodies are `pointer-events: none`; only header/grips enable it; test press-through |
| RmlUi z-order between chrome doc and panel doc | WP4 | Raise chrome doc together with panel doc (`BringToFront`/Show order); one panel above chrome only via its body; verify in smoke test |
| Android asset access for `assets/core/*` and `assets/ui/chrome/*` on SDL 3.4 | WP3 | `SdlFileInterface` relative-path fallback; verify on device; fallback: `AAssetManager` direct or bump SDL to 3.6+ `assets://` |
| Android GLES 3.2 requirement (minSdk 26) | WP3 | Target phone must expose ES 3.2; else patch shader header to `#version 300 es` + `<GLES3/gl3.h>` and request ES 3.0 |
| Lua compiled as C++ with clang-cl | WP1 | Exclude `lua.c`/`luac.c`/`ltests.c`; test early with a tiny `sol::state` smoke call |
| Layout JSON churn / bad saved data | WP5 | Version field, clamp on load, ignore unknown keys, atomic save, `--reset-layout` |
| Chrome + panel + sheet docs cost on low-end Android | WP8 | Only active containers have docs; docs hidden when chipped; sample timings with `--perf-log`; lower `RMLUI_NUM_MSAA_SAMPLES` if needed |
| Data-model permissions leakage | WP5 | M1: `pen` model + controllers require the `pen` capability, enforced by Workbench when mounting plugin docs (reject/deny access if missing); read-only split in M2 |

## 12. M2+ (not in this plan, interfaces left ready)

1. **Screens & navigation**: `library`, `settings` screens as core-plugin content;
   screen stack, transitions, back; editor header actions via commands.
2. **Panel controllers**: per-plugin DOM facade (`panel:on(id, event, fn)`,
   element getters/setters, scroll) delivered to the plugin's Lua state via sol2;
   timers (`host.after`), host-native tweens; contract/validation of RML model
   access.
3. **Plugin management UI**: enable/disable, capability prompts, provider picker
   per panel, dev hot reload; third-party plugin storage on Android.
4. **Kit growth**: toasts, dialogs, list/grid with virtualization, icons sheet;
   `app` data model; read-only model projections (`pen` vs `pen.edit`).
5. **Lean**: define manifest schema, panel/screen descriptors, command
   descriptors, `PenSettings`/palette types; generate JSON schema validators,
   C++ constants (palette), LuaCATS stubs for `host.*`.
6. **Themes**: theme plugins overriding token files; user theme selection UI.
7. **Layouts**: multi-panel docks (tabs), per-screen workspaces, drag-to-dock
   gestures (edge snap previews), import/export of layouts.

---

## 13. Implementation status & deviations (M1)

Implemented across WP0–WP8; unit tests (`notes_tests`, 32 checks across
PenService, Presenter and layout store) pass. Desktop verification via
automated input and `--perf-log` covered: bottom/right docks with live resize,
floating with header drag + corner resize + persistence, dock↔float switching
and "Dock" returning to the last dock edge, reset, chip collapse on narrow
windows, sheet open/close (Close button, scrim, Esc), automatic dock restore
when widening, pen slider/swatches/tips (native, `lua_calls +0`), canvas
drawing with stage-relative coordinates, `C` clear, Esc back/quit, header
commands (`Reset pen`), replacement provider via `--plugin` + `--provider`
keeping the user's placement, and broken/over-budget plugins being disabled
with the core panel intact.

Deviations from the plan text above, all forced by RmlUi 6.3 or the toolchain:

1. **Model variable `size` → `size_px`.** RmlUi reserves `size` (along with
   `it`, `it_index`, `ev`, `true`, `false`, `literal`) and refuses to bind it;
   `{{ size }}` stayed literal and `data-value="size"` did nothing. The RmlUi
   `pen` model therefore binds `size_px`; `PenService`, `host.pen.get()`'s
   `size` field and the Lua API are unchanged.
2. **Sample plugin manifest needs `commands.register`.** §8's Lua registers
   `ink.cycle_tip`, so its manifest permissions are `ui.register`,
   `commands.register`, `pen`.
3. **Chrome labels are ASCII** (`...`, `&lt;`, `Dock`, `Close`) because the
   LatoLatin sample subset has no `⋯`/`‹` glyphs; menu item labels are wrapped
   in `<span>` because RmlUi flex containers do not lay out bare text nodes.
   The kit range-slider skin centers its track/progress (6dp, `margin-top: 13dp`)
   and thumb (22dp, `margin-top: 5dp`) inside the 32dp input; the plan's
   original 4dp/18dp values with `margin-top: -7dp` rendered the slider above
   the row centre and were too small to drag on touch.
4. **Menu imagery** uses ASCII punctuation; icons remain descriptor metadata
   only in M1.
5. **Sheets and menus are structurally modal** (full-window scrim in the top
   z-layer) instead of `Show(ModalFlag::Modal)`: RmlUi 6.3 only lets a modal
   document interact with documents marked `SetFocusableFromModal`, which is
   protected. The sheet chrome doc sits at z-index 50, the panel doc at 51, the
   menu at 60; the scrim consumes all pointer input outside the panel.
6. **Event listeners are self-owned** (`CallbackListener::OnDetach` deletes
   itself). RmlUi's `EventDispatcher` calls `listener->OnDetach()` through an
   `ObserverPtr` without null-checking when a document is released, so an
   application-owned listener destroyed first crashes when a closed doc is
   finally released. The header doc is also focused once so RmlUi's document
   focus history never becomes empty when a focused overlay closes.
7. **`documents_loaded` counts plugin panel documents only** (host chrome docs
   are excluded); this matches the resize invariant (no panel doc reloads on
   resize/rotation while the provider is unchanged).
8. **`presenter_runs`** counts every `Present()` call, including the second
   pass after measurements or cache resolution.
9. **Top-level layout**: the workbench owns a host header row (44dp:
   screen title, hidden back button, header menu with registered commands).
   Panel menus and the command menu reuse one host `menu.rml` popup.
10. **Android**: `gradlew.bat assembleDebug` builds `app-debug.apk` and the APK
    contains `assets/ui`, `assets/core` and `assets/fonts`. On Android,
    `SdlFileInterface` passes relative asset paths straight to
    `SDL_IOFromFile` (APK asset fallback) and `ReadTextFile` reads until EOF
    instead of relying on `SDL_GetIOSize`. `notes_tests` is desktop-only
    (`if(NOT ANDROID)`). Verified on a Samsung Galaxy Tab S9 FE+ (SM-X610,
    Android 16, Mali-G68, 1600×2560 @ 340dpi, GLES 3.2): bundled core plugin
    loads from APK assets, SDL safe-area insets are applied (status/nav
    gesture/cutout margins), touch controls (tips, swatches, slider) and
    touch drawing work, panel menu → Float / Dock right works, FreeType text
    renders, force-stop/restart restores `layout.json` from app storage,
    rotation portrait↔landscape re-lays out the float without reload or
    crash, a narrow `wm size 900x2560` override collapses the right dock to a
    chip whose sheet opens/edits/closes by scrim and restores the right dock
    when the width returns, and the header command menu executes the Lua
    `pen.reset` command on-device. Physical S Pen pressure/hover was not
    exercised via adb.
11. **Platform safe area**: the workbench queries `SDL_GetWindowSafeArea` on
    viewport changes and handles `SDL_EVENT_WINDOW_SAFE_AREA_CHANGED`; full-window
    results are treated as zero insets. `SetSafeInsetsDp` overrides platform
    detection (useful for tests). `--keyboard-inset` is published on the root
    element and shrinks the usable area; M1 has no text input to drive it.
12. **Header commands and host chrome**: the host header's `...` button lists
    registered commands (`Reset pen`, plus the sample plugin's `Cycle tip`);
    `Escape` closes menu, then sheet, then quits; `C` clears the canvas only
    when RmlUi did not consume the key.
13. **Follow-up: pressure toggle and latency** (see `docs/latency.md`): the
    `pen` model gained `pressure_enabled` + `toggle_pressure` (and Lua
    `host.pen.set_pressure_enabled`), exposed as a `Pressure` pill in the core
    pen panel; when off, the Pen tip uses Ink's fixed-width `Marker()` family.
    The main loop is now event-driven with RmlUi's `GetNextUpdateDelay()` and
    caches the RmlUi UI in an offscreen layer on canvas-only frames; new
    `--swap-interval`, `--msaa`, `--predict`, `--wet-pad`/`--no-wet-pad`,
    `--unbuffered-pen` and extended `--perf-log` options support on-device A/B
    (Android forwards them via `am start --es app_args`). Android also requests
    the panel's highest refresh rate for its surface. A later Android pass
    added a thin Java stylus hook (`onNativeStylusEvent`, historical samples +
    real timestamps, no Kotlin) and a C++ front-buffered wet-ink overlay
    (`EGL_SINGLE_BUFFER` via `EGL_KHR_mutable_render_buffer`, unbuffered
    stylus dispatch while the pad owns a stroke, dirty-region `glFlush`
    presents, frame-swap handover); every Java/Android change and on-device
    measurements are in `docs/android-wet-pad.md` and `docs/latency.md` §2.5.
