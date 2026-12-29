#pragma once

#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/Types.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "plugin/commands.h"
#include "ui/layout_store.h"
#include "ui/presenter.h"
#include "ui/rect.h"

class UiHost;
class PenService;

struct PanelDescriptor {
  std::string id;
  std::string plugin_id;
  std::string title;
  std::string icon;
  std::string rml_path;                 // resolved load path
  std::vector<std::string> rcss_paths;  // resolved (informational/validation)
  PanelHints hints;
  bool allow_pen_model = false;  // plugin has the `pen` capability
  bool bundled = false;
};

struct ScreenDescriptor {
  std::string id;
  std::string plugin_id;
  std::string title;
  std::string main;  // "canvas" in M1
  std::string rml_path;
};

struct PresetPanel {
  std::string id;
  PanelIntent intent;
};

struct PresetDescriptor {
  std::string id;
  std::string plugin_id;
  std::string screen;
  std::vector<PresetPanel> panels;
};

// Presentation owner: registries, containers/chrome, measuring/clamping,
// workspace layout, canvas stage and environment. All product content comes
// from plugins through RmlUi documents.
class Workbench {
 public:
  // Registers the `pen` data model and loads base stylesheets. Does not load
  // the layout; call LoadLayout() before SetScreen().
  Workbench(UiHost& ui, PenService& pen);
  ~Workbench();
  Workbench(const Workbench&) = delete;
  Workbench& operator=(const Workbench&) = delete;

  // Registries, called by PluginHost after capability checks.
  void RegisterPanel(std::string plugin_id, bool bundled, PanelDescriptor desc);
  void RegisterScreen(std::string plugin_id, ScreenDescriptor desc);
  void RegisterPreset(std::string plugin_id, PresetDescriptor desc);
  void UnregisterPlugin(const std::string& plugin_id);
  CommandRegistry& commands() { return commands_; }
  const CommandRegistry& commands() const { return commands_; }
  PenService& pen();

  // Layout and screen lifecycle.
  void LoadLayout(bool reset = false);
  void SetProviderOverride(const std::string& panel_id,
                           const std::string& plugin_id);
  void ApplyProviderOverrides();
  void SetScreen(const std::string& screen_id);
  const std::string& screen_id() const { return active_screen_; }

  // Frame entry points.
  void Update();
  void Render();
  // True when workbench state changed since the last Update() (MarkDirty or
  // layout changes) and Update() must run before the next Render().
  bool NeedsUpdate() const;
  // True when UI chrome (menu, sheet, drag preview, floating panel) may draw
  // over the stage, so canvas frames must composite the full UI layer.
  bool ChromeOverlapsStage() const;
  Recti stage_rect_px() const { return stage_rect_px_; }
  void MarkDirty();
  void OnViewportChanged();
  void OnPointerStateChanged() { OnViewportChanged(); }

  // User placement and workbench chrome actions.
  void SetPanelIntent(const std::string& panel_id, PanelIntent intent);
  void ResetPanelIntent(const std::string& panel_id);
  bool HandleBack();

  // Environment (dp). Safe insets shrink the usable area; keyboard inset
  // shrinks it from the bottom and is published as --keyboard-inset.
  void SetSafeInsetsDp(int top, int right, int bottom, int left);
  void SetKeyboardInsetDp(int bottom);

  // Perf counters.
  double last_update_ms() const { return last_update_ms_; }
  std::uint64_t presenter_runs() const { return presenter_runs_; }
  std::uint64_t measures() const { return measures_; }
  std::uint64_t documents_loaded() const { return documents_loaded_; }

  // Introspection (tests/diagnostics).
  const WorkspaceLayout& layout() const { return layout_; }
  PresentationKind presented_kind(const std::string& panel_id) const;
  Rml::ElementDocument* panel_document(const std::string& panel_id) const;
  bool menu_open() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  CommandRegistry commands_;
  WorkspaceLayout layout_;
  std::string active_screen_;
  std::uint64_t presenter_runs_ = 0;
  std::uint64_t measures_ = 0;
  std::uint64_t documents_loaded_ = 0;
  double last_update_ms_ = 0.0;
  Recti stage_rect_px_;
};
