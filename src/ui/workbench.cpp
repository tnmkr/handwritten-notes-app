#include "ui/workbench.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Factory.h>
#include <RmlUi/Core/Log.h>
#include <RmlUi/Core/StyleSheetContainer.h>
#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "app/pen_service.h"
#include "ui/host_models.h"
#include "ui/ui_host.h"

namespace {

constexpr int kHeaderHeightDp = 44;
constexpr int kSheetHeaderDp = 44;
constexpr int kSheetMaxWidthDp = 560;
constexpr int kChipMaxWidthDp = 180;
constexpr int kChipGapDp = 8;
constexpr int kChipMarginDp = 8;
constexpr int kMenuWidthDp = 208;
constexpr int kMenuMarginDp = 8;

// Document z-index layers. Floats intentionally share one z-index between the
// panel doc and its chrome doc so PullToFront(panel) + PullToFront(chrome)
// keeps each floating pair contiguous above older floats.
constexpr int kZHeader = 10;
constexpr int kZDockPanel = 20;
constexpr int kZDockChrome = 21;
constexpr int kZChip = 30;
constexpr int kZFloat = 40;
constexpr int kZSheetChrome = 50;
constexpr int kZSheetPanel = 51;
constexpr int kZMenu = 60;

constexpr const char* kDockFrameAsset = "ui/chrome/dock_frame.rml";
constexpr const char* kFloatFrameAsset = "ui/chrome/float_frame.rml";
constexpr const char* kChipAsset = "ui/chrome/chip.rml";
constexpr const char* kSheetFrameAsset = "ui/chrome/sheet_frame.rml";
constexpr const char* kMenuAsset = "ui/chrome/menu.rml";
constexpr const char* kHeaderAsset = "ui/chrome/screen_header.rml";

std::string Px(int v) { return std::to_string(v) + "px"; }

std::string EscapeRml(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 8);
  for (char c : text) {
    switch (c) {
      case '&':
        out += "&amp;";
        break;
      case '<':
        out += "&lt;";
        break;
      case '>':
        out += "&gt;";
        break;
      case '"':
        out += "&quot;";
        break;
      case '\'':
        out += "&#39;";
        break;
      default:
        out.push_back(c);
        break;
    }
  }
  return out;
}

std::string BoxClassForWidthDp(int width_dp) {
  if (width_dp < 200) return "box-xs";
  if (width_dp < 300) return "box-s";
  if (width_dp < 480) return "box-m";
  return "box-l";
}

bool IsButtonElement(const Rml::Element* element) {
  return element != nullptr && element->GetTagName() == "button";
}

}  // namespace

// Self-owned event listener: RmlUi calls OnDetach() when the element (or its
// document) is destroyed, at which point the listener deletes itself. This
// keeps listener lifetime >= element lifetime even though documents are
// unloaded deferred by RmlUi, and avoids RmlUi calling through an expired
// observer pointer from EventDispatcher's destructor.
struct CallbackListener final : Rml::EventListener {
  explicit CallbackListener(std::function<void(Rml::Event&)> callback)
      : callback(std::move(callback)) {}
  void ProcessEvent(Rml::Event& event) override {
    if (callback) callback(event);
  }
  void OnDetach(Rml::Element* /*element*/) override { delete this; }
  std::function<void(Rml::Event&)> callback;
};

struct Workbench::Impl {
  struct MountedPanel {
    std::string panel_id;
    const PanelDescriptor* provider = nullptr;
    Rml::ElementDocument* doc = nullptr;
    bool doc_visible = false;
    bool doc_modal = false;
    bool in_sheet = false;  // we set overflow-y:auto for sheet scrolling

    // Applied document geometry (px).
    bool has_applied_doc = false;
    Recti applied_doc;
    bool applied_auto_height = false;
    std::string box_class;
    int applied_z = 0;

    // Cache for presenter auto-height measurement.
    bool measured_valid = false;
    int measured_height_px = 0;
    int measured_width_px = 0;
    std::string measured_box_class;
    const PanelDescriptor* measured_provider = nullptr;
    float measured_dp_scale = 0.0f;

    // Cache for sheet content measurement.
    bool sheet_measured_valid = false;
    int sheet_measured_height_px = 0;
    int sheet_measured_width_px = 0;
    std::string sheet_measured_box_class;
    const PanelDescriptor* sheet_measured_provider = nullptr;
    float sheet_measured_dp_scale = 0.0f;

    Placement placement;
    bool has_placement = false;

    Rml::ElementDocument* dock_chrome = nullptr;
    Rml::ElementDocument* float_chrome = nullptr;
    Rml::ElementDocument* chip_doc = nullptr;

    bool has_applied_chrome = false;
    Recti applied_chrome;
    bool has_applied_dock_edge = false;
    DockEdge applied_dock_edge = DockEdge::kBottom;
    bool has_applied_chip_rect = false;
    Recti applied_chip_rect;
  };

  struct DragState {
    enum class Kind { kMoveFloat, kResizeFloat, kResizeDock };
    Kind kind = Kind::kMoveFloat;
    std::string panel_id;
    float start_mouse_px = 0.0f;
    float start_mouse_py = 0.0f;
    DpRect start_frame;
    DpRect start_stage;
    DpRect live_frame;
    DpRect live_stage;
    DpRect area;
    DockEdge dock_edge = DockEdge::kBottom;
    PanelHints hints;
    PanelIntent base_intent;
    bool moved = false;
  };

  struct MenuEntry {
    std::string label;
    std::function<void()> action;
  };

  Impl(Workbench& workbench, UiHost& ui_host, PenService& pen_service)
      : wb_(workbench), ui_(ui_host), pen_(pen_service) {}

  ~Impl() {
    // Documents are owned by the RmlUi context and torn down with UiHost
    // right after us; don't Close() focused docs here (RmlUi's UnloadDocument
    // refocuses the previous document from its history, which may be empty at
    // shutdown). Listener observer pointers are nulled automatically when our
    // callback objects are destroyed.
    ui_.SetPointerHook({});
  }

  // --- small utilities ------------------------------------------------------
  MountedPanel* FindMounted(const std::string& id) {
    auto it = mounted_.find(id);
    return it == mounted_.end() ? nullptr : it->second.get();
  }
  const MountedPanel* FindMounted(const std::string& id) const {
    auto it = mounted_.find(id);
    return it == mounted_.end() ? nullptr : it->second.get();
  }

  bool IsPanelOrdered(const std::string& id) const {
    return std::find(panel_order_.begin(), panel_order_.end(), id) !=
           panel_order_.end();
  }
  void EnsurePanelOrdered(const std::string& id) {
    if (!IsPanelOrdered(id)) panel_order_.push_back(id);
  }

  void MarkDirty() { dirty_ = true; }

  DpRect ContentAreaDp() const {
    DpRect area = usable_dp_;
    const int header = HeaderHeightDp();
    const int inset = std::clamp(header, 0, std::max(0, area.h));
    area.y += inset;
    area.h = std::max(0, area.h - inset);
    return area;
  }

  int HeaderHeightDp() const { return header_shown_ ? kHeaderHeightDp : 0; }

  static DpRect ClientFromFrame(const DpRect& frame, int chrome_top) {
    return {frame.x, frame.y + chrome_top, frame.w,
            std::max(0, frame.h - chrome_top)};
  }

  Recti ToPx(const DpRect& r) const {
    const float ratio = ui_.dp_scale();
    return {static_cast<int>(std::lround(r.x * ratio)),
            static_cast<int>(std::lround(r.y * ratio)),
            static_cast<int>(std::lround(r.w * ratio)),
            static_cast<int>(std::lround(r.h * ratio))};
  }

  static void SetDocBox(Rml::Element* element, const Recti& r,
                        bool auto_height) {
    element->SetProperty("position", "absolute");
    element->SetProperty("left", Px(r.x));
    element->SetProperty("top", Px(r.y));
    element->SetProperty("width", Px(r.w));
    element->SetProperty("height", auto_height ? std::string("auto") : Px(r.h));
  }

  void CloseDoc(Rml::ElementDocument*& doc) {
    if (doc != nullptr) {
      doc->Close();
      doc = nullptr;
    }
  }

  const ScreenDescriptor* FindScreen(const std::string& id) const {
    for (const auto& s : screens_) {
      if (s->id == id) return s.get();
    }
    return nullptr;
  }

  const PresetDescriptor* FindPresetForScreen(const std::string& screen) const {
    for (const auto& p : presets_) {
      if (p->screen == screen) return p.get();
    }
    return nullptr;
  }

  // --- stylesheet injection -------------------------------------------------
  void LoadBaseStyles() {
    auto tokens = Rml::Factory::InstanceStyleSheetFile("ui/tokens.rcss");
    auto kit = Rml::Factory::InstanceStyleSheetFile("ui/kit.rcss");
    if (!tokens) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                   "[workbench] could not load ui/tokens.rcss");
    }
    if (!kit) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                   "[workbench] could not load ui/kit.rcss");
    }
    if (tokens && kit) {
      base_ = tokens->CombineStyleSheetContainer(*kit);
    } else if (tokens) {
      base_ = std::move(tokens);
    } else if (kit) {
      base_ = std::move(kit);
    }
  }

  void ApplyBaseStyle(Rml::ElementDocument* doc) {
    if (doc == nullptr || !base_) return;
    const Rml::StyleSheetContainer* own = doc->GetStyleSheetContainer();
    if (own != nullptr) {
      auto combined = base_->CombineStyleSheetContainer(*own);
      doc->SetStyleSheetContainer(std::move(combined));
    } else {
      Rml::SharedPtr<Rml::StyleSheetContainer> base_copy = base_;
      doc->SetStyleSheetContainer(std::move(base_copy));
    }
  }

  Rml::ElementDocument* LoadHostDoc(const std::string& asset_path) {
    Rml::ElementDocument* doc = ui_.context().LoadDocument(asset_path);
    if (doc == nullptr) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                   "[workbench] failed to load host document %s",
                   asset_path.c_str());
      return nullptr;
    }
    ApplyBaseStyle(doc);
    doc->SetProperty("position", "absolute");
    return doc;
  }

  Rml::ElementDocument* CreateChromeDoc(const std::string& asset_path, int z) {
    Rml::ElementDocument* doc = LoadHostDoc(asset_path);
    if (doc == nullptr) return nullptr;
    doc->SetProperty("z-index", std::to_string(z));
    doc->Show(Rml::ModalFlag::None, Rml::FocusFlag::None);
    return doc;
  }

  void SetElementText(Rml::ElementDocument* doc, const char* element_id,
                      const std::string& text) {
    if (doc == nullptr) return;
    if (Rml::Element* element = doc->GetElementById(element_id)) {
      element->SetInnerRML(EscapeRml(text));
    }
  }

  template <typename Fn>
  void AddHostListener(Rml::Element* element, const char* event, Fn&& fn) {
    if (element == nullptr) return;
    auto* listener = new CallbackListener(
        std::function<void(Rml::Event&)>(std::forward<Fn>(fn)));
    element->AddEventListener(event, listener);
  }

  template <typename Fn>
  void AddPanelListener(MountedPanel& /*mp*/, Rml::Element* element,
                        const char* event, Fn&& fn) {
    AddHostListener(element, event, std::forward<Fn>(fn));
  }

  // --- environment / header -------------------------------------------------
  void ApplyRootProperties() {
    Rml::Element* root = ui_.root_element();
    if (root == nullptr) return;
    const int values[5] = {safe_top_dp_, safe_right_dp_, safe_bottom_dp_,
                           safe_left_dp_, keyboard_inset_dp_};
    static const char* kNames[5] = {"--safe-top", "--safe-right",
                                    "--safe-bottom", "--safe-left",
                                    "--keyboard-inset"};
    for (int i = 0; i < 5; ++i) {
      if (applied_env_[i] == values[i]) continue;
      root->SetProperty(kNames[i], std::to_string(values[i]) + "dp");
      applied_env_[i] = values[i];
    }
  }

  DpRect ComputeUsableDp() const {
    const float ratio = ui_.dp_scale();
    const int win_w = static_cast<int>(
        std::floor(ui_.render_width() / std::max(0.01f, ratio)));
    const int win_h = static_cast<int>(
        std::floor(ui_.render_height() / std::max(0.01f, ratio)));
    DpRect usable;
    usable.x = std::min(safe_left_dp_, std::max(0, win_w));
    usable.y = std::min(safe_top_dp_, std::max(0, win_h));
    usable.w = std::max(0, win_w - safe_left_dp_ - safe_right_dp_);
    usable.h = std::max(
        0, win_h - safe_top_dp_ - safe_bottom_dp_ - keyboard_inset_dp_);
    return usable;
  }

  void EnsureHeaderDoc() {
    if (header_doc_ != nullptr) return;
    header_doc_ = LoadHostDoc(kHeaderAsset);
    if (header_doc_ == nullptr) return;
    header_doc_->SetProperty("z-index", std::to_string(kZHeader));
    if (Rml::Element* back = header_doc_->GetElementById("back-button")) {
      back->SetProperty("display", "none");
      AddHostListener(back, "click", [this](Rml::Event&) { HandleBack(); });
    }
    if (Rml::Element* menu = header_doc_->GetElementById("menu-button")) {
      AddHostListener(menu, "click",
                      [this](Rml::Event& e) { OpenCommandsMenu(e); });
    }
    // Focus the header once so RmlUi's document focus history always has a
    // background document to restore when a focused overlay is closed.
    header_doc_->Show(Rml::ModalFlag::None, Rml::FocusFlag::Document);
    header_visible_ = true;
    has_applied_header_rect_ = false;
    applied_header_title_.clear();
  }

  void RefreshPlatformSafeArea() {
    if (insets_overridden_) return;
    const int full_w = std::max(1, ui_.render_width());
    const int full_h = std::max(1, ui_.render_height());
    int window_w = 0;
    int window_h = 0;
    SDL_GetWindowSize(ui_.window(), &window_w, &window_h);
    SDL_Rect safe{};
    int left = 0, top = 0, right = 0, bottom = 0;
    const bool has_safe_area = SDL_GetWindowSafeArea(ui_.window(), &safe);
    // SDL returns the full window rect when no platform safe area applies.
    // Compare against both pixel and logical window sizes so high-density
    // platforms that report logical units do not produce bogus insets.
    const bool full_rect = safe.w > 0 && safe.h > 0 && safe.x == 0 &&
                           safe.y == 0 &&
                           ((safe.w == full_w && safe.h == full_h) ||
                            (safe.w == window_w && safe.h == window_h));
    if (has_safe_area && safe.w > 0 && safe.h > 0 && !full_rect) {
      // SDL reports the safe rect in window pixel coordinates; the workbench
      // consumes insets in dp.
      const float ratio = ui_.dp_scale();
      left = static_cast<int>(std::lround(std::max(0, safe.x) / ratio));
      top = static_cast<int>(std::lround(std::max(0, safe.y) / ratio));
      right = static_cast<int>(
          std::lround(std::max(0, full_w - (safe.x + safe.w)) / ratio));
      bottom = static_cast<int>(
          std::lround(std::max(0, full_h - (safe.y + safe.h)) / ratio));
    }
    safe_left_dp_ = left;
    safe_right_dp_ = right;
    safe_top_dp_ = top;
    safe_bottom_dp_ = bottom;
  }

  void UpdateEnvironmentAndHeader() {
    RefreshPlatformSafeArea();
    usable_dp_ = ComputeUsableDp();
    ApplyRootProperties();
    EnsureHeaderDoc();

    const ScreenDescriptor* screen = FindScreen(wb_.active_screen_);
    header_shown_ = !wb_.active_screen_.empty() && header_doc_ != nullptr;
    if (header_doc_ == nullptr) return;

    if (!header_shown_) {
      if (header_visible_) {
        header_doc_->Hide();
        header_visible_ = false;
      }
      return;
    }

    const float ratio = ui_.dp_scale();
    const Recti header_rect{
        static_cast<int>(std::lround(usable_dp_.x * ratio)),
        static_cast<int>(std::lround(usable_dp_.y * ratio)),
        static_cast<int>(std::lround(usable_dp_.w * ratio)),
        static_cast<int>(std::lround(kHeaderHeightDp * ratio))};
    if (!has_applied_header_rect_ || !(applied_header_rect_ == header_rect)) {
      SetDocBox(header_doc_, header_rect, false);
      applied_header_rect_ = header_rect;
      has_applied_header_rect_ = true;
      geometry_changed_ = true;
    }
    const std::string title =
        screen != nullptr ? screen->title : std::string("Handwritten Notes");
    if (title != applied_header_title_) {
      SetElementText(header_doc_, "title", title);
      applied_header_title_ = title;
    }
    if (!header_visible_) {
      header_doc_->Show(Rml::ModalFlag::None, Rml::FocusFlag::Document);
      header_visible_ = true;
    }
  }

  // --- registries / providers ----------------------------------------------
  void RegisterPanel(std::string plugin_id, bool bundled,
                     PanelDescriptor desc) {
    if (desc.id.empty() || desc.rml_path.empty()) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                   "[workbench] plugin '%s' registered a panel without id/rml",
                   plugin_id.c_str());
      return;
    }
    desc.plugin_id = std::move(plugin_id);
    desc.bundled = bundled;
    SDL_Log("[workbench] panel '%s' registered by '%s' (%s)", desc.id.c_str(),
            desc.plugin_id.c_str(), desc.rml_path.c_str());
    panels_.push_back(std::make_unique<PanelDescriptor>(std::move(desc)));
    failed_panels_.erase(panels_.back()->id);
    MarkDirty();
  }

  void RegisterScreen(std::string plugin_id, ScreenDescriptor desc) {
    if (desc.id.empty()) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                   "[workbench] plugin '%s' registered a screen without id",
                   plugin_id.c_str());
      return;
    }
    desc.plugin_id = std::move(plugin_id);
    SDL_Log("[workbench] screen '%s' registered by '%s' (main=%s)",
            desc.id.c_str(), desc.plugin_id.c_str(), desc.main.c_str());
    screens_.push_back(std::make_unique<ScreenDescriptor>(std::move(desc)));
    if (screens_.back()->id == wb_.active_screen_) MarkDirty();
  }

  void RegisterPreset(std::string plugin_id, PresetDescriptor desc) {
    desc.plugin_id = std::move(plugin_id);
    const std::string screen = desc.screen;
    const std::string id = desc.id;
    presets_.push_back(std::make_unique<PresetDescriptor>(std::move(desc)));
    SDL_Log("[workbench] preset '%s' registered for screen '%s'", id.c_str(),
            screen.c_str());
    if (!wb_.active_screen_.empty() && screen == wb_.active_screen_) {
      if (FillPresetDefaults()) SaveLayout();
      MarkDirty();
    }
  }

  void UnregisterPlugin(const std::string& plugin_id) {
    std::vector<std::string> to_unmount;
    for (const auto& [id, mp] : mounted_) {
      if (mp->provider != nullptr && mp->provider->plugin_id == plugin_id) {
        to_unmount.push_back(id);
      }
    }
    for (const std::string& id : to_unmount) UnmountPanel(id);

    std::erase_if(panels_, [&](const std::unique_ptr<PanelDescriptor>& d) {
      return d != nullptr && d->plugin_id == plugin_id;
    });
    std::erase_if(presets_, [&](const std::unique_ptr<PresetDescriptor>& p) {
      return p != nullptr && p->plugin_id == plugin_id;
    });
    failed_panels_.clear();
    MarkDirty();
  }

  const PanelDescriptor* FindProvider(const std::string& panel_id,
                                      const std::string& plugin_id) const {
    for (const auto& d : panels_) {
      if (d->id == panel_id && d->plugin_id == plugin_id) return d.get();
    }
    return nullptr;
  }

  const PanelDescriptor* ResolveProvider(const std::string& panel_id) const {
    if (const auto it = cli_overrides_.find(panel_id);
        it != cli_overrides_.end()) {
      if (const PanelDescriptor* d = FindProvider(panel_id, it->second)) {
        return d;
      }
    }
    if (const auto it = wb_.layout_.provider.find(panel_id);
        it != wb_.layout_.provider.end()) {
      if (const PanelDescriptor* d = FindProvider(panel_id, it->second)) {
        return d;
      }
    }
    const PanelDescriptor* first = nullptr;
    for (const auto& d : panels_) {
      if (d->id != panel_id) continue;
      if (d->bundled) return d.get();
      if (first == nullptr) first = d.get();
    }
    return first;
  }

  // --- layout / presets -----------------------------------------------------
  void SaveLayout() {
    if (layout_path_.empty()) return;
    std::string error;
    if (!SaveLayoutFile(layout_path_, wb_.layout_, &error)) {
      SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                  "[workbench] failed to save layout: %s", error.c_str());
    }
  }

  bool FillPresetDefaults() {
    const PresetDescriptor* preset = FindPresetForScreen(wb_.active_screen_);
    if (preset == nullptr) return false;
    bool changed = false;
    for (const PresetPanel& panel : preset->panels) {
      if (wb_.layout_.panels.contains(panel.id)) continue;
      wb_.layout_.panels.emplace(panel.id, panel.intent);
      EnsurePanelOrdered(panel.id);
      changed = true;
    }
    return changed;
  }

  std::vector<std::string> OrderedPanelIds() const {
    std::vector<std::string> out;
    out.reserve(wb_.layout_.panels.size());
    std::unordered_set<std::string> seen;
    for (const std::string& id : panel_order_) {
      if (wb_.layout_.panels.contains(id) && seen.insert(id).second) {
        out.push_back(id);
      }
    }
    std::vector<std::string> extras;
    for (const auto& [id, unused] : wb_.layout_.panels) {
      if (!seen.contains(id)) extras.push_back(id);
    }
    std::sort(extras.begin(), extras.end());
    out.insert(out.end(), extras.begin(), extras.end());
    return out;
  }

  void LoadLayout(bool reset) {
    UnmountAll();
    CloseMenu();
    CloseDoc(menu_doc_);
    menu_open_ = false;
    menu_actions_.clear();
    menu_items_el_ = nullptr;
    menu_card_el_ = nullptr;

    layout_path_ = DefaultLayoutPath();
    wb_.layout_ = WorkspaceLayout{};
    wb_.layout_.screen.clear();
    panel_order_.clear();
    failed_panels_.clear();
    last_dock_edge_.clear();
    last_dock_size_.clear();

    if (reset) {
      if (!layout_path_.empty()) {
        std::error_code ec;
        std::filesystem::remove(layout_path_, ec);
        SDL_Log("[workbench] layout reset (removed %s)",
                layout_path_.string().c_str());
      }
    } else if (!layout_path_.empty()) {
      WorkspaceLayout loaded;
      std::string error;
      if (LoadLayoutFile(layout_path_, loaded, &error)) {
        wb_.layout_ = std::move(loaded);
        SDL_Log("[workbench] loaded layout from %s",
                layout_path_.string().c_str());
      } else {
        std::error_code ec;
        if (std::filesystem::exists(layout_path_, ec)) {
          SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                      "[workbench] ignoring invalid layout.json: %s",
                      error.c_str());
        }
      }
    }

    std::vector<std::string> loaded_ids;
    for (const auto& [id, unused] : wb_.layout_.panels) {
      loaded_ids.push_back(id);
    }
    std::sort(loaded_ids.begin(), loaded_ids.end());
    panel_order_ = std::move(loaded_ids);
    if (wb_.layout_.version != 1) wb_.layout_.version = 1;
  }

  void SetScreen(std::string screen_id) {
    wb_.active_screen_ = screen_id;
    wb_.layout_.screen = screen_id;
    EnsureHeaderDoc();
    if (FindScreen(screen_id) == nullptr) {
      SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                  "[workbench] screen '%s' is not registered",
                  screen_id.c_str());
    }
    if (FillPresetDefaults()) SaveLayout();
    MarkDirty();
  }

  void CommitPanelIntent(const std::string& panel_id, PanelIntent intent) {
    const auto it = wb_.layout_.panels.find(panel_id);
    const PanelIntent previous =
        it != wb_.layout_.panels.end() ? it->second : PanelIntent{};
    if (previous.mode == PanelIntent::Mode::kDocked &&
        intent.mode == PanelIntent::Mode::kFloating) {
      last_dock_edge_[panel_id] = previous.dock_edge;
      last_dock_size_[panel_id] = previous.dock_size_dp;
    }
    if (it != wb_.layout_.panels.end() && it->second == intent) return;
    wb_.layout_.panels[panel_id] = intent;
    EnsurePanelOrdered(panel_id);
    SaveLayout();
    MarkDirty();
  }

  void ResetPanelIntent(const std::string& panel_id) {
    PanelIntent intent;
    intent.mode = PanelIntent::Mode::kDocked;
    intent.dock_edge = DockEdge::kBottom;
    intent.dock_size_dp = 0;
    if (const PresetDescriptor* preset =
            FindPresetForScreen(wb_.active_screen_)) {
      for (const PresetPanel& panel : preset->panels) {
        if (panel.id == panel_id) {
          intent = panel.intent;
          break;
        }
      }
    }
    last_dock_edge_.erase(panel_id);
    last_dock_size_.erase(panel_id);
    CommitPanelIntent(panel_id, intent);
  }

  // --- mounting -------------------------------------------------------------
  Rml::ElementDocument* LoadPanelDocument(const PanelDescriptor& desc) {
    Rml::ElementDocument* doc = ui_.context().LoadDocument(desc.rml_path);
    if (doc == nullptr) return nullptr;
    if (const Rml::Variant* attr = doc->GetAttribute("data-model")) {
      const Rml::String model = attr->Get<Rml::String>();
      if (!model.empty()) {
        const bool allowed = desc.allow_pen_model && model == "pen";
        if (!allowed) {
          SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                       "[workbench] panel '%s' from '%s' requested data-model "
                       "'%s' without permission",
                       desc.id.c_str(), desc.plugin_id.c_str(), model.c_str());
          doc->Close();
          return nullptr;
        }
      }
    }
    ApplyBaseStyle(doc);
    doc->SetProperty("position", "absolute");
    return doc;
  }

  bool MountPanel(const std::string& panel_id,
                  const PanelDescriptor* provider) {
    Rml::ElementDocument* doc = LoadPanelDocument(*provider);
    if (doc == nullptr) {
      SDL_LogError(
          SDL_LOG_CATEGORY_APPLICATION,
          "[workbench] failed to load panel '%s' from plugin '%s' (%s)",
          panel_id.c_str(), provider->plugin_id.c_str(),
          provider->rml_path.c_str());
      return false;
    }
    auto mp = std::make_unique<MountedPanel>();
    mp->panel_id = panel_id;
    mp->provider = provider;
    mp->doc = doc;
    AddPanelListener(*mp, doc, "mousedown", [this, panel_id](Rml::Event&) {
      OnPanelMousedown(panel_id);
    });
    doc->Show(Rml::ModalFlag::None, Rml::FocusFlag::None);
    mp->doc_visible = true;
    mp->doc_modal = false;
    mounted_[panel_id] = std::move(mp);
    ++wb_.documents_loaded_;
    SDL_Log("[workbench] mounted panel '%s' (%s)", panel_id.c_str(),
            provider->plugin_id.c_str());
    return true;
  }

  void UnmountPanel(const std::string& panel_id) {
    auto it = mounted_.find(panel_id);
    if (it == mounted_.end()) return;
    MountedPanel& mp = *it->second;
    if (drag_.has_value() && drag_->panel_id == panel_id) drag_.reset();
    if (sheet_open_panel_ == panel_id) sheet_open_panel_.clear();
    CloseDoc(mp.doc);
    CloseDoc(mp.dock_chrome);
    CloseDoc(mp.float_chrome);
    CloseDoc(mp.chip_doc);
    mounted_.erase(it);
    geometry_changed_ = true;
  }

  void UnmountAll() {
    std::vector<std::string> ids;
    for (const auto& [id, mp] : mounted_) ids.push_back(id);
    for (const std::string& id : ids) UnmountPanel(id);
  }

  void SyncMounts() {
    const std::vector<std::string> ids = OrderedPanelIds();
    const std::unordered_set<std::string> desired(ids.begin(), ids.end());

    std::vector<std::string> stale;
    for (const auto& [id, mp] : mounted_) {
      if (!desired.contains(id)) stale.push_back(id);
    }
    for (const std::string& id : stale) UnmountPanel(id);

    for (const std::string& id : ids) {
      const auto intent_it = wb_.layout_.panels.find(id);
      if (intent_it == wb_.layout_.panels.end() ||
          intent_it->second.mode == PanelIntent::Mode::kHidden) {
        if (FindMounted(id) != nullptr) UnmountPanel(id);
        continue;
      }
      const PanelDescriptor* provider = ResolveProvider(id);
      if (provider == nullptr) {
        if (FindMounted(id) != nullptr) UnmountPanel(id);
        continue;
      }
      MountedPanel* mp = FindMounted(id);
      if (mp != nullptr && mp->provider != provider) {
        UnmountPanel(id);
        mp = nullptr;
      }
      if (mp == nullptr) {
        const auto fail_it = failed_panels_.find(id);
        if (fail_it != failed_panels_.end() && fail_it->second == provider) {
          continue;  // already logged; retry on provider/layout changes
        }
        if (!MountPanel(id, provider)) {
          failed_panels_[id] = provider;
        } else {
          failed_panels_.erase(id);
        }
      }
    }
  }

  // --- presenter / measurement ---------------------------------------------
  std::vector<PanelRequest> BuildRequests() {
    std::vector<PanelRequest> requests;
    for (const std::string& id : OrderedPanelIds()) {
      const MountedPanel* mp = FindMounted(id);
      const auto intent_it = wb_.layout_.panels.find(id);
      if (mp == nullptr || intent_it == wb_.layout_.panels.end()) continue;
      PanelRequest req;
      req.panel_id = id;
      req.intent = intent_it->second;
      req.hints = mp->provider->hints;
      req.auto_height_dp = 0;
      requests.push_back(std::move(req));
    }
    return requests;
  }

  PresentResult PresentRequests(const std::vector<PanelRequest>& requests) {
    ++wb_.presenter_runs_;
    return Present(requests, usable_dp_, HeaderHeightDp());
  }

  int AutoHeightDpFor(const MountedPanel& mp) const {
    const float ratio = ui_.dp_scale();
    return std::max(1,
                    static_cast<int>(std::ceil(mp.measured_height_px / ratio)));
  }

  bool ResolveCachedMeasurements(std::vector<PanelRequest>& requests,
                                 const PresentResult& result) const {
    bool any = false;
    const float ratio = ui_.dp_scale();
    for (size_t i = 0; i < requests.size() && i < result.placements.size();
         ++i) {
      const Placement& p = result.placements[i];
      if (!p.needs_measure || p.measure_width_dp <= 0) continue;
      const MountedPanel* mp = FindMounted(requests[i].panel_id);
      if (mp == nullptr || !mp->measured_valid) continue;
      if (mp->measured_provider != mp->provider) continue;
      if (std::fabs(mp->measured_dp_scale - ratio) > 1e-4f) continue;
      const int width_px =
          static_cast<int>(std::lround(p.measure_width_dp * ratio));
      const std::string box = BoxClassForWidthDp(p.measure_width_dp);
      if (mp->measured_width_px != width_px || mp->measured_box_class != box) {
        continue;
      }
      requests[i].auto_height_dp = AutoHeightDpFor(*mp);
      any = true;
    }
    return any;
  }

  bool ApplyDocGeometry(MountedPanel& mp, const Recti& rect, bool auto_height,
                        const std::string& box_class, int z) {
    if (mp.doc == nullptr) return false;
    bool changed = false;
    Recti stored = rect;
    if (auto_height) stored.h = 0;
    const bool rect_same = mp.has_applied_doc && mp.applied_doc.x == stored.x &&
                           mp.applied_doc.y == stored.y &&
                           mp.applied_doc.w == stored.w &&
                           mp.applied_auto_height == auto_height &&
                           (auto_height || mp.applied_doc.h == stored.h);
    if (!rect_same) {
      SetDocBox(mp.doc, stored, auto_height);
      mp.applied_doc = stored;
      mp.applied_auto_height = auto_height;
      mp.has_applied_doc = true;
      changed = true;
    }
    if (mp.box_class != box_class) {
      if (!mp.box_class.empty()) mp.doc->SetClass(mp.box_class, false);
      mp.doc->SetClass(box_class, true);
      mp.box_class = box_class;
      changed = true;
    }
    if (mp.applied_z != z) {
      mp.doc->SetProperty("z-index", std::to_string(z));
      mp.applied_z = z;
      changed = true;
    }
    if (changed) geometry_changed_ = true;
    return changed;
  }

  void EnsureDocShown(MountedPanel& mp, bool visible, bool /*modal*/) {
    if (mp.doc == nullptr) return;
    if (visible) {
      if (!mp.doc_visible || mp.doc_modal) {
        mp.doc->Show(Rml::ModalFlag::None, Rml::FocusFlag::None);
        mp.doc_visible = true;
        mp.doc_modal = false;
        geometry_changed_ = true;
      }
    } else {
      if (mp.doc_visible) {
        mp.doc->Hide();
        mp.doc_visible = false;
        mp.doc_modal = false;
        geometry_changed_ = true;
      }
      if (mp.in_sheet) {
        mp.doc->RemoveProperty("overflow-y");
        mp.in_sheet = false;
      }
    }
  }

  void ApplyChromeBox(Rml::ElementDocument* doc, const Recti& rect,
                      bool& has_applied, Recti& applied) {
    if (doc == nullptr) return;
    if (has_applied && applied == rect) return;
    SetDocBox(doc, rect, false);
    applied = rect;
    has_applied = true;
    geometry_changed_ = true;
  }

  void EnsureDockChrome(MountedPanel& mp) {
    if (mp.dock_chrome != nullptr) return;
    mp.dock_chrome = CreateChromeDoc(kDockFrameAsset, kZDockChrome);
    mp.has_applied_chrome = false;
    mp.applied_chrome = {};
    mp.has_applied_dock_edge = false;
    if (mp.dock_chrome == nullptr) return;
    SetElementText(mp.dock_chrome, "title", mp.provider->title);
    const std::string id = mp.panel_id;
    AddPanelListener(mp, mp.dock_chrome->GetElementById("menu-button"), "click",
                     [this, id](Rml::Event& e) { OpenPanelMenu(id, e); });
    AddPanelListener(mp, mp.dock_chrome->GetElementById("resize-grip"),
                     "mousedown",
                     [this, id](Rml::Event& e) { OnResizeMousedown(id, e); });
  }

  void EnsureFloatChrome(MountedPanel& mp) {
    if (mp.float_chrome != nullptr) return;
    mp.float_chrome = CreateChromeDoc(kFloatFrameAsset, kZFloat);
    mp.has_applied_chrome = false;
    mp.applied_chrome = {};
    if (mp.float_chrome == nullptr) return;
    SetElementText(mp.float_chrome, "title", mp.provider->title);
    const std::string id = mp.panel_id;
    AddPanelListener(
        mp, mp.float_chrome->GetElementById("drag-header"), "mousedown",
        [this, id](Rml::Event& e) { OnFloatHeaderMousedown(id, e); });
    AddPanelListener(mp, mp.float_chrome->GetElementById("dock-button"),
                     "click", [this, id](Rml::Event&) { OnFloatDock(id); });
    AddPanelListener(mp, mp.float_chrome->GetElementById("menu-button"),
                     "click",
                     [this, id](Rml::Event& e) { OpenPanelMenu(id, e); });
    AddPanelListener(mp, mp.float_chrome->GetElementById("resize-grip"),
                     "mousedown",
                     [this, id](Rml::Event& e) { OnResizeMousedown(id, e); });
  }

  void EnsureChipDoc(MountedPanel& mp) {
    if (mp.chip_doc != nullptr) return;
    mp.chip_doc = CreateChromeDoc(kChipAsset, kZChip);
    mp.has_applied_chip_rect = false;
    mp.applied_chip_rect = {};
    if (mp.chip_doc == nullptr) return;
    SetElementText(mp.chip_doc, "title", mp.provider->title);
    const std::string id = mp.panel_id;
    AddPanelListener(mp, mp.chip_doc, "click",
                     [this, id](Rml::Event&) { OpenSheet(id); });
  }

  void ApplyPlacements(const PresentResult& result,
                       const std::vector<PanelRequest>& requests,
                       bool final_pass) {
    struct ChipPlace {
      MountedPanel* mp = nullptr;
    };
    std::vector<ChipPlace> chips;

    for (size_t i = 0; i < requests.size() && i < result.placements.size();
         ++i) {
      MountedPanel* mp = FindMounted(requests[i].panel_id);
      if (mp == nullptr) continue;
      const Placement& placement = result.placements[i];

      if (!final_pass && placement.needs_measure) {
        const int width_dp = std::max(1, placement.measure_width_dp);
        const int width_px =
            static_cast<int>(std::lround(width_dp * ui_.dp_scale()));
        EnsureDocShown(*mp, true, false);
        ApplyDocGeometry(*mp, {0, 0, width_px, 0}, true,
                         BoxClassForWidthDp(width_dp), kZDockPanel);
        continue;
      }

      mp->placement = placement;
      mp->has_placement = true;

      switch (placement.kind) {
        case PresentationKind::kHidden: {
          EnsureDocShown(*mp, false, false);
          CloseDoc(mp->dock_chrome);
          CloseDoc(mp->float_chrome);
          CloseDoc(mp->chip_doc);
          mp->has_applied_chrome = false;
          mp->has_applied_chip_rect = false;
          break;
        }
        case PresentationKind::kDocked: {
          EnsureDocShown(*mp, true, false);
          const Recti frame = ToPx(placement.frame);
          const Recti client = ToPx(placement.client);
          CloseDoc(mp->float_chrome);
          CloseDoc(mp->chip_doc);
          mp->has_applied_chip_rect = false;
          EnsureDockChrome(*mp);
          if (mp->dock_chrome != nullptr) {
            if (!mp->has_applied_dock_edge ||
                mp->applied_dock_edge != placement.edge) {
              mp->dock_chrome->SetClass("dock-left",
                                        placement.edge == DockEdge::kLeft);
              mp->dock_chrome->SetClass("dock-right",
                                        placement.edge == DockEdge::kRight);
              mp->dock_chrome->SetClass("dock-bottom",
                                        placement.edge == DockEdge::kBottom);
              mp->applied_dock_edge = placement.edge;
              mp->has_applied_dock_edge = true;
              geometry_changed_ = true;
            }
            ApplyChromeBox(mp->dock_chrome, frame, mp->has_applied_chrome,
                           mp->applied_chrome);
          }
          ApplyDocGeometry(*mp, client, false,
                           BoxClassForWidthDp(placement.client.w), kZDockPanel);
          break;
        }
        case PresentationKind::kFloating: {
          const bool was_float =
              mp->has_applied_doc && mp->float_chrome != nullptr;
          EnsureDocShown(*mp, true, false);
          const Recti frame = ToPx(placement.frame);
          const Recti client = ToPx(placement.client);
          CloseDoc(mp->dock_chrome);
          CloseDoc(mp->chip_doc);
          mp->has_applied_chip_rect = false;
          const bool had_chrome = mp->float_chrome != nullptr;
          EnsureFloatChrome(*mp);
          ApplyDocGeometry(*mp, client, false,
                           BoxClassForWidthDp(placement.client.w), kZFloat);
          ApplyChromeBox(mp->float_chrome, frame, mp->has_applied_chrome,
                         mp->applied_chrome);
          if (!had_chrome || !was_float) RaiseFloat(mp->panel_id);
          break;
        }
        case PresentationKind::kChip: {
          EnsureDocShown(*mp, false, false);
          CloseDoc(mp->dock_chrome);
          CloseDoc(mp->float_chrome);
          mp->has_applied_chrome = false;
          if (final_pass) {
            EnsureChipDoc(*mp);
            if (mp->chip_doc != nullptr) chips.push_back({mp});
          } else {
            CloseDoc(mp->chip_doc);
            mp->has_applied_chip_rect = false;
          }
          break;
        }
      }
    }

    if (!final_pass) return;

    stage_dp_ = result.stage;
    wb_.stage_rect_px_ = ToPx(result.stage);

    // Lay out the chip rail inside the stage's trailing top edge.
    const DpRect stage = result.stage;
    const int available_w = std::max(0, stage.w - 2 * kChipMarginDp);
    const int chip_w_dp = std::min(kChipMaxWidthDp, available_w);
    const int chip_x_dp = stage.x + stage.w - kChipMarginDp - chip_w_dp;
    for (size_t i = 0; i < chips.size(); ++i) {
      MountedPanel& mp = *chips[i].mp;
      const int chip_y_dp = stage.y + kChipMarginDp +
                            static_cast<int>(i) * (kChipDp + kChipGapDp);
      const DpRect chip_dp{chip_x_dp, chip_y_dp, chip_w_dp, kChipDp};
      ApplyChromeBox(mp.chip_doc, ToPx(chip_dp), mp.has_applied_chip_rect,
                     mp.applied_chip_rect);
    }
  }

  bool ReadMeasurements(const std::vector<PanelRequest>& requests,
                        const PresentResult& result) {
    bool any = false;
    const float ratio = ui_.dp_scale();
    for (size_t i = 0; i < requests.size() && i < result.placements.size();
         ++i) {
      const Placement& p = result.placements[i];
      if (!p.needs_measure || p.measure_width_dp <= 0) continue;
      MountedPanel* mp = FindMounted(requests[i].panel_id);
      if (mp == nullptr || mp->doc == nullptr || !mp->doc_visible) continue;
      const int width_px =
          static_cast<int>(std::lround(p.measure_width_dp * ratio));
      const std::string box = BoxClassForWidthDp(p.measure_width_dp);
      const float height = mp->doc->GetOffsetHeight();
      ++wb_.measures_;
      if (!(height > 0.5f)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[workbench] panel '%s' measured zero height at %dpx",
                    mp->panel_id.c_str(), width_px);
        continue;
      }
      mp->measured_valid = true;
      mp->measured_height_px =
          std::max(1, static_cast<int>(std::lround(std::ceil(height))));
      mp->measured_width_px = width_px;
      mp->measured_box_class = box;
      mp->measured_provider = mp->provider;
      mp->measured_dp_scale = ratio;
      any = true;
    }
    return any;
  }

  // --- panel chrome actions -------------------------------------------------
  void RaiseFloat(const std::string& panel_id) {
    MountedPanel* mp = FindMounted(panel_id);
    if (mp == nullptr || mp->placement.kind != PresentationKind::kFloating) {
      return;
    }
    if (mp->doc != nullptr) mp->doc->PullToFront();
    if (mp->float_chrome != nullptr) mp->float_chrome->PullToFront();
  }

  void OnPanelMousedown(const std::string& panel_id) {
    MountedPanel* mp = FindMounted(panel_id);
    if (mp != nullptr && mp->placement.kind == PresentationKind::kFloating) {
      RaiseFloat(panel_id);
    }
  }

  PanelIntent MakeDockIntent(DockEdge edge) const {
    PanelIntent intent;
    intent.mode = PanelIntent::Mode::kDocked;
    intent.dock_edge = edge;
    intent.dock_size_dp = 0;
    return intent;
  }

  PanelIntent MakeFloatIntent(const std::string& panel_id) const {
    const auto it = wb_.layout_.panels.find(panel_id);
    if (it != wb_.layout_.panels.end() &&
        it->second.mode == PanelIntent::Mode::kFloating) {
      return it->second;
    }
    PanelIntent intent;
    intent.mode = PanelIntent::Mode::kFloating;
    intent.anchor = Anchor::kBottomRight;
    intent.dx_dp = 12;
    intent.dy_dp = 12;
    intent.height_dp = 0;
    int width = 320;
    if (const PanelDescriptor* p = ResolveProvider(panel_id)) {
      width = std::max(p->hints.min_width_dp, p->hints.preferred_width_dp);
    }
    if (it != wb_.layout_.panels.end() &&
        it->second.mode == PanelIntent::Mode::kDocked) {
      const PanelIntent& prev = it->second;
      if (prev.dock_edge == DockEdge::kLeft)
        intent.anchor = Anchor::kBottomLeft;
      if (prev.dock_edge != DockEdge::kBottom && prev.dock_size_dp > 0) {
        width = prev.dock_size_dp;
      }
    }
    intent.width_dp = std::max(1, width);
    return intent;
  }

  void OnFloatDock(const std::string& panel_id) {
    PanelIntent intent = MakeDockIntent(DockEdge::kBottom);
    if (const auto it = last_dock_edge_.find(panel_id);
        it != last_dock_edge_.end()) {
      intent.dock_edge = it->second;
    }
    if (const auto it = last_dock_size_.find(panel_id);
        it != last_dock_size_.end()) {
      intent.dock_size_dp = it->second;
    }
    CommitPanelIntent(panel_id, intent);
  }

  // --- menu -----------------------------------------------------------------
  bool EnsureMenuDoc() {
    if (menu_doc_ != nullptr) return true;
    menu_doc_ = LoadHostDoc(kMenuAsset);
    if (menu_doc_ == nullptr) return false;
    menu_doc_->SetProperty("z-index", std::to_string(kZMenu));
    menu_items_el_ = menu_doc_->GetElementById("menu-items");
    menu_card_el_ = menu_doc_->GetElementById("menu-card");
    Rml::Element* backdrop = menu_doc_->GetElementById("menu-backdrop");
    if (menu_items_el_ == nullptr || menu_card_el_ == nullptr ||
        backdrop == nullptr) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                   "[workbench] menu.rml is missing required elements");
      CloseDoc(menu_doc_);
      menu_items_el_ = nullptr;
      menu_card_el_ = nullptr;
      return false;
    }
    AddHostListener(menu_items_el_, "click",
                    [this](Rml::Event& e) { OnMenuItemClicked(e); });
    AddHostListener(backdrop, "mousedown",
                    [this](Rml::Event&) { CloseMenu(); });
    return true;
  }

  void OpenMenu(const std::string& title, const std::vector<MenuEntry>& entries,
                float mouse_x_px, float mouse_y_px) {
    if (!EnsureMenuDoc()) return;
    if (menu_open_) CloseMenu();

    SetElementText(menu_doc_, "menu-title", title);
    menu_items_el_->SetInnerRML("");
    menu_actions_.clear();
    if (entries.empty()) {
      Rml::ElementPtr empty = menu_doc_->CreateElement("div");
      empty->SetClass("menu-empty", true);
      empty->SetInnerRML("Nothing available");
      menu_items_el_->AppendChild(std::move(empty));
    }
    for (const MenuEntry& entry : entries) {
      Rml::ElementPtr button = menu_doc_->CreateElement("button");
      button->SetClass("menu-item", true);
      // RmlUi flex containers only lay out element children, not bare text
      // nodes, so the label lives in a span.
      button->SetInnerRML("<span>" + EscapeRml(entry.label) + "</span>");
      Rml::Element* raw = menu_items_el_->AppendChild(std::move(button));
      menu_actions_[raw] = entry.action;
    }

    const int win_w = std::max(1, ui_.render_width());
    const int win_h = std::max(1, ui_.render_height());
    const float ratio = ui_.dp_scale();
    SetDocBox(menu_doc_, {0, 0, win_w, win_h}, false);

    const int card_w = static_cast<int>(std::lround(kMenuWidthDp * ratio));
    const int margin = static_cast<int>(std::lround(kMenuMarginDp * ratio));
    const int row_h = static_cast<int>(std::lround(40 * ratio));
    const int extra_h =
        static_cast<int>(std::lround((entries.empty() ? 62 : 38) * ratio));
    const int card_h = extra_h + static_cast<int>(entries.size()) * row_h;
    int x = static_cast<int>(std::lround(mouse_x_px + 4 * ratio));
    int y = static_cast<int>(std::lround(mouse_y_px + 4 * ratio));
    if (x + card_w > win_w - margin)
      x = static_cast<int>(std::lround(mouse_x_px)) - card_w;
    if (x < margin) x = margin;
    if (y + card_h > win_h - margin) y = win_h - card_h - margin;
    if (y < margin) y = margin;
    menu_card_el_->SetProperty("left", Px(x));
    menu_card_el_->SetProperty("top", Px(y));

    menu_doc_->Show(Rml::ModalFlag::None, Rml::FocusFlag::Document);
    menu_doc_->PullToFront();
    menu_open_ = true;
  }

  void CloseMenu() {
    if (!menu_open_ || menu_doc_ == nullptr) return;
    menu_open_ = false;
    menu_doc_->Hide();
    menu_actions_.clear();
    if (menu_items_el_ != nullptr) menu_items_el_->SetInnerRML("");
  }

  void OpenPanelMenu(const std::string& panel_id, Rml::Event& event) {
    const MountedPanel* mp = FindMounted(panel_id);
    const std::string title = mp != nullptr && mp->provider != nullptr
                                  ? mp->provider->title
                                  : panel_id;
    const float mx = event.GetParameter<float>("mouse_x", 0.0f);
    const float my = event.GetParameter<float>("mouse_y", 0.0f);
    std::vector<MenuEntry> entries;
    entries.push_back({"Float", [this, panel_id] {
                         CommitPanelIntent(panel_id, MakeFloatIntent(panel_id));
                       }});
    entries.push_back({"Dock left", [this, panel_id] {
                         CommitPanelIntent(panel_id,
                                           MakeDockIntent(DockEdge::kLeft));
                       }});
    entries.push_back({"Dock right", [this, panel_id] {
                         CommitPanelIntent(panel_id,
                                           MakeDockIntent(DockEdge::kRight));
                       }});
    entries.push_back({"Dock bottom", [this, panel_id] {
                         CommitPanelIntent(panel_id,
                                           MakeDockIntent(DockEdge::kBottom));
                       }});
    entries.push_back(
        {"Reset", [this, panel_id] { ResetPanelIntent(panel_id); }});
    OpenMenu(title, entries, mx, my);
  }

  void OpenCommandsMenu(Rml::Event& event) {
    std::vector<MenuEntry> entries;
    for (const CommandRegistry::Command& command : wb_.commands_.commands()) {
      const std::string id = command.id;
      entries.push_back({command.title, [this, id] { wb_.commands_.Run(id); }});
    }
    const float mx = event.GetParameter<float>("mouse_x", 0.0f);
    const float my = event.GetParameter<float>("mouse_y", 0.0f);
    OpenMenu("Commands", entries, mx, my);
  }

  void OnMenuItemClicked(Rml::Event& event) {
    Rml::Element* element = event.GetTargetElement();
    while (element != nullptr && element != menu_items_el_) {
      if (IsButtonElement(element)) break;
      element = element->GetParentNode();
    }
    if (element == nullptr || element == menu_items_el_) return;
    const auto it = menu_actions_.find(element);
    if (it == menu_actions_.end()) return;
    std::function<void()> action =
        it->second;  // copy: CloseMenu clears the map
    CloseMenu();
    if (action) action();
  }

  // --- sheet ----------------------------------------------------------------
  void OpenSheet(const std::string& panel_id) {
    MountedPanel* mp = FindMounted(panel_id);
    if (mp == nullptr || !mp->has_placement ||
        mp->placement.kind != PresentationKind::kChip) {
      return;
    }
    if (!sheet_open_panel_.empty() && sheet_open_panel_ != panel_id) {
      // Only one sheet can be open; the caller closed the previous one.
      sheet_open_panel_.clear();
    }
    sheet_open_panel_ = panel_id;
    MarkDirty();
  }

  void RequestCloseSheet() {
    if (sheet_open_panel_.empty()) return;
    sheet_open_panel_.clear();
    MarkDirty();
  }

  void CloseSheetChrome() {
    CloseDoc(sheet_chrome_);
    sheet_card_el_ = nullptr;
    sheet_chrome_modal_ = false;
    has_sheet_chrome_rect_ = false;
    sheet_chrome_rect_ = {};
    has_sheet_card_rect_ = false;
    sheet_card_rect_ = {};
    applied_sheet_title_.clear();
  }

  template <typename Fn>
  void AddSheetListener(Rml::Element* element, const char* event, Fn&& fn) {
    AddHostListener(element, event, std::forward<Fn>(fn));
  }

  bool EnsureSheetChrome() {
    if (sheet_chrome_ != nullptr) return true;
    sheet_chrome_ = LoadHostDoc(kSheetFrameAsset);
    if (sheet_chrome_ == nullptr) return false;
    sheet_chrome_->SetProperty("z-index", std::to_string(kZSheetChrome));
    sheet_card_el_ = sheet_chrome_->GetElementById("sheet-card");
    if (sheet_card_el_ == nullptr) {
      SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                   "[workbench] sheet_frame.rml is missing #sheet-card");
      CloseSheetChrome();
      return false;
    }
    AddSheetListener(sheet_chrome_->GetElementById("scrim"), "click",
                     [this](Rml::Event&) { RequestCloseSheet(); });
    AddSheetListener(sheet_chrome_->GetElementById("close-button"), "click",
                     [this](Rml::Event&) { RequestCloseSheet(); });
    has_sheet_chrome_rect_ = false;
    has_sheet_card_rect_ = false;
    applied_sheet_title_.clear();
    return true;
  }

  void EnsureSheetOverflow(MountedPanel& mp) {
    if (!mp.in_sheet && mp.doc != nullptr) {
      mp.doc->SetProperty("overflow-y", "auto");
      mp.in_sheet = true;
    }
  }

  void UpdateSheet(const PresentResult& result,
                   const std::vector<PanelRequest>& requests) {
    if (sheet_open_panel_.empty()) {
      if (sheet_chrome_ != nullptr) CloseSheetChrome();
      return;
    }
    MountedPanel* mp = FindMounted(sheet_open_panel_);
    if (mp == nullptr) {
      sheet_open_panel_.clear();
      if (sheet_chrome_ != nullptr) CloseSheetChrome();
      return;
    }

    // If the panel's stored intent can be presented for real again (window
    // grew), drop the modal sheet and let the dock/float restore.
    const Placement* placement = nullptr;
    for (size_t i = 0; i < requests.size() && i < result.placements.size();
         ++i) {
      if (requests[i].panel_id == sheet_open_panel_) {
        placement = &result.placements[i];
        break;
      }
    }
    if (placement == nullptr || placement->kind != PresentationKind::kChip) {
      sheet_open_panel_.clear();
      if (sheet_chrome_ != nullptr) CloseSheetChrome();
      return;
    }

    DpRect area = ContentAreaDp();
    if (area.w <= 0 || area.h <= 0) {
      sheet_open_panel_.clear();
      if (sheet_chrome_ != nullptr) CloseSheetChrome();
      return;
    }

    const float ratio = ui_.dp_scale();
    const int card_w_dp = std::min(area.w, kSheetMaxWidthDp);
    const int card_w_px = static_cast<int>(std::lround(card_w_dp * ratio));
    const std::string box = BoxClassForWidthDp(card_w_dp);

    const bool cache_ok =
        mp->sheet_measured_valid &&
        mp->sheet_measured_provider == mp->provider &&
        mp->sheet_measured_width_px == card_w_px &&
        mp->sheet_measured_box_class == box &&
        std::fabs(mp->sheet_measured_dp_scale - ratio) <= 1e-4f;
    if (!cache_ok) {
      // Measure content at the sheet card width.
      EnsureDocShown(*mp, true, false);
      if (mp->in_sheet) {
        mp->doc->RemoveProperty("overflow-y");
        mp->in_sheet = false;
      }
      ApplyDocGeometry(*mp, {0, 0, card_w_px, 0}, true, box, kZDockPanel);
      ui_.Update();
      geometry_changed_ = false;
      ++wb_.measures_;
      const float measured = mp->doc->GetOffsetHeight();
      if (!(measured > 0.5f)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[workbench] sheet content for '%s' measured zero height",
                    mp->panel_id.c_str());
        sheet_open_panel_.clear();
        if (sheet_chrome_ != nullptr) CloseSheetChrome();
        return;
      }
      mp->sheet_measured_valid = true;
      mp->sheet_measured_height_px =
          std::max(1, static_cast<int>(std::lround(std::ceil(measured))));
      mp->sheet_measured_width_px = card_w_px;
      mp->sheet_measured_box_class = box;
      mp->sheet_measured_provider = mp->provider;
      mp->sheet_measured_dp_scale = ratio;
    }

    const int measured_dp =
        static_cast<int>(std::ceil(mp->sheet_measured_height_px / ratio));
    const int window_h_dp = static_cast<int>(
        std::floor(ui_.render_height() / std::max(0.01f, ratio)));
    const int max_card_h_dp = std::max(
        kSheetHeaderDp,
        std::min(area.h, static_cast<int>(std::floor(0.85 * window_h_dp))));
    const int card_h_dp =
        std::clamp(kSheetHeaderDp + measured_dp, kSheetHeaderDp, max_card_h_dp);

    DpRect card_dp;
    card_dp.w = card_w_dp;
    card_dp.h = card_h_dp;
    card_dp.x = area.x + (area.w - card_w_dp) / 2;
    card_dp.y = area.y + area.h - card_h_dp;
    const Recti card_px = ToPx(card_dp);
    const int header_px = static_cast<int>(std::lround(kSheetHeaderDp * ratio));
    Recti client_px;
    client_px.x = card_px.x;
    client_px.y = card_px.y + header_px;
    client_px.w = card_px.w;
    client_px.h = std::max(1, card_px.h - header_px);

    if (!EnsureSheetChrome()) {
      sheet_open_panel_.clear();
      return;
    }

    const int win_w = std::max(1, ui_.render_width());
    const int win_h = std::max(1, ui_.render_height());
    const Recti chrome_rect{0, 0, win_w, win_h};
    if (!has_sheet_chrome_rect_ || !(sheet_chrome_rect_ == chrome_rect)) {
      SetDocBox(sheet_chrome_, chrome_rect, false);
      sheet_chrome_rect_ = chrome_rect;
      has_sheet_chrome_rect_ = true;
      geometry_changed_ = true;
    }
    if (!has_sheet_card_rect_ || !(sheet_card_rect_ == card_px)) {
      SetDocBox(sheet_card_el_, card_px, false);
      sheet_card_rect_ = card_px;
      has_sheet_card_rect_ = true;
      geometry_changed_ = true;
    }
    if (applied_sheet_title_ != mp->provider->title) {
      SetElementText(sheet_chrome_, "title", mp->provider->title);
      applied_sheet_title_ = mp->provider->title;
    }

    // The scrim consumes every pointer event not handled by the panel document
    // above it, so the sheet behaves modally without RmlUi's modal-document
    // flag (which would restrict hit-testing to a single document).
    if (!sheet_chrome_modal_) {
      sheet_chrome_->Show(Rml::ModalFlag::None, Rml::FocusFlag::Document);
      sheet_chrome_modal_ = true;
    }
    sheet_chrome_->PullToFront();

    // Panel document sits above the sheet chrome document, filling the card's
    // client area. Its z-index layer keeps it above the scrim.
    EnsureSheetOverflow(*mp);
    if (!mp->doc_visible || mp->doc_modal) {
      mp->doc->Show(Rml::ModalFlag::None, Rml::FocusFlag::None);
      mp->doc_visible = true;
      mp->doc_modal = false;
    }
    mp->doc->PullToFront();
    ApplyDocGeometry(*mp, client_px, false, box, kZSheetPanel);
  }

  // --- drag / resize --------------------------------------------------------
  bool BeginDrag(DragState::Kind kind, const std::string& panel_id,
                 float mouse_x_px, float mouse_y_px, DockEdge edge,
                 const PanelHints& hints, const PanelIntent& intent) {
    if (drag_.has_value()) return false;
    MountedPanel* mp = FindMounted(panel_id);
    if (mp == nullptr || !mp->has_placement) return false;
    const Placement& p = mp->placement;
    if (kind == DragState::Kind::kResizeDock &&
        p.kind != PresentationKind::kDocked) {
      return false;
    }
    if (kind != DragState::Kind::kResizeDock &&
        p.kind != PresentationKind::kFloating) {
      return false;
    }

    DragState state;
    state.kind = kind;
    state.panel_id = panel_id;
    state.start_mouse_px = mouse_x_px;
    state.start_mouse_py = mouse_y_px;
    state.start_frame = p.frame;
    state.live_frame = p.frame;
    state.start_stage = stage_dp_;
    state.live_stage = stage_dp_;
    state.area = ContentAreaDp();
    state.dock_edge = edge;
    state.hints = hints;
    state.base_intent = intent;
    drag_ = std::move(state);
    return true;
  }

  void OnFloatHeaderMousedown(const std::string& panel_id, Rml::Event& event) {
    if (event.GetParameter<int>("button", 0) != 0) return;
    Rml::Element* target = event.GetTargetElement();
    for (Rml::Element* el = target; el != nullptr; el = el->GetParentNode()) {
      if (IsButtonElement(el)) return;
      if (el->GetId() == "drag-header") break;
    }
    const MountedPanel* mp = FindMounted(panel_id);
    if (mp == nullptr) return;
    RaiseFloat(panel_id);
    BeginDrag(DragState::Kind::kMoveFloat, panel_id,
              event.GetParameter<float>("mouse_x", 0.0f),
              event.GetParameter<float>("mouse_y", 0.0f), DockEdge::kBottom,
              mp->provider->hints, wb_.layout_.panels[panel_id]);
  }

  void OnResizeMousedown(const std::string& panel_id, Rml::Event& event) {
    if (event.GetParameter<int>("button", 0) != 0) return;
    MountedPanel* mp = FindMounted(panel_id);
    if (mp == nullptr || !mp->has_placement) return;
    const auto intent_it = wb_.layout_.panels.find(panel_id);
    if (intent_it == wb_.layout_.panels.end()) return;
    if (mp->placement.kind == PresentationKind::kFloating) {
      BeginDrag(DragState::Kind::kResizeFloat, panel_id,
                event.GetParameter<float>("mouse_x", 0.0f),
                event.GetParameter<float>("mouse_y", 0.0f), DockEdge::kBottom,
                mp->provider->hints, intent_it->second);
    } else if (mp->placement.kind == PresentationKind::kDocked) {
      RaiseFloat(panel_id);  // no-op for docks; keeps symmetric intent
      BeginDrag(DragState::Kind::kResizeDock, panel_id,
                event.GetParameter<float>("mouse_x", 0.0f),
                event.GetParameter<float>("mouse_y", 0.0f), mp->placement.edge,
                mp->provider->hints, intent_it->second);
    }
  }

  void OnPointerHook(Uint32 sdl_type, float px, float py) {
    if (!drag_.has_value()) return;
    if (sdl_type == SDL_EVENT_MOUSE_MOTION) {
      UpdateDrag(px, py);
    } else if (sdl_type == SDL_EVENT_MOUSE_BUTTON_UP) {
      FinishDrag();
    }
  }

  void UpdateDrag(float px, float py) {
    DragState& d = *drag_;
    const float ratio = ui_.dp_scale();
    const int dx =
        static_cast<int>(std::lround((px - d.start_mouse_px) / ratio));
    const int dy =
        static_cast<int>(std::lround((py - d.start_mouse_py) / ratio));
    DpRect frame = d.start_frame;
    DpRect stage = d.start_stage;

    switch (d.kind) {
      case DragState::Kind::kMoveFloat: {
        const int min_x = d.area.x + kFloatingMarginDp;
        const int max_x =
            std::max(min_x, d.area.x + d.area.w - kFloatingMarginDp - frame.w);
        const int min_y = d.area.y + kFloatingMarginDp;
        const int max_y =
            std::max(min_y, d.area.y + d.area.h - kFloatingMarginDp - frame.h);
        frame.x = std::clamp(d.start_frame.x + dx, min_x, max_x);
        frame.y = std::clamp(d.start_frame.y + dy, min_y, max_y);
        break;
      }
      case DragState::Kind::kResizeFloat: {
        const int min_w = std::max(d.hints.min_width_dp, kMinFloatWDp);
        const int max_w = std::max(min_w, d.area.w - 2 * kFloatingMarginDp);
        const int min_h = d.hints.min_height_dp + kFloatHeaderDp;
        const int max_h = std::max(min_h, d.area.h - 2 * kFloatingMarginDp);
        frame.w = std::clamp(d.start_frame.w + dx, min_w, max_w);
        frame.h = std::clamp(d.start_frame.h + dy, min_h, max_h);
        const int min_x = d.area.x + kFloatingMarginDp;
        const int max_x =
            std::max(min_x, d.area.x + d.area.w - kFloatingMarginDp - frame.w);
        const int min_y = d.area.y + kFloatingMarginDp;
        const int max_y =
            std::max(min_y, d.area.y + d.area.h - kFloatingMarginDp - frame.h);
        frame.x = std::clamp(d.start_frame.x, min_x, max_x);
        frame.y = std::clamp(d.start_frame.y, min_y, max_y);
        break;
      }
      case DragState::Kind::kResizeDock: {
        if (d.dock_edge == DockEdge::kBottom) {
          const int min_h = d.hints.min_height_dp + kDockStripDp;
          const int max_h =
              d.start_frame.h + std::max(0, d.start_stage.h - kMainMinHDp);
          const int new_h =
              std::clamp(d.start_frame.h - dy, min_h, std::max(min_h, max_h));
          frame.h = new_h;
          frame.y = d.start_frame.y + d.start_frame.h - new_h;
          stage.h = d.start_stage.h - (new_h - d.start_frame.h);
        } else if (d.dock_edge == DockEdge::kLeft) {
          const int min_w = std::max(d.hints.min_width_dp, 1);
          const int max_w =
              d.start_frame.w + std::max(0, d.start_stage.w - kMainMinWDp);
          const int new_w =
              std::clamp(d.start_frame.w + dx, min_w, std::max(min_w, max_w));
          frame.w = new_w;
          const int delta = new_w - d.start_frame.w;
          stage.x = d.start_stage.x + delta;
          stage.w = d.start_stage.w - delta;
        } else {
          // Right dock: the inner (resizable) edge is the left edge, so moving
          // the pointer right shrinks the dock and moves the edge with it.
          const int min_w = std::max(d.hints.min_width_dp, 1);
          const int max_w =
              d.start_frame.w + std::max(0, d.start_stage.w - kMainMinWDp);
          const int new_w =
              std::clamp(d.start_frame.w - dx, min_w, std::max(min_w, max_w));
          frame.w = new_w;
          const int delta = new_w - d.start_frame.w;
          frame.x = d.start_frame.x - delta;
          stage.w = d.start_stage.w - delta;
        }
        break;
      }
    }

    if (frame == d.live_frame && stage == d.live_stage) return;
    d.live_frame = frame;
    d.live_stage = stage;
    d.moved = true;
    ApplyLiveDragGeometry(d);
  }

  void ApplyLiveDragGeometry(const DragState& d) {
    MountedPanel* mp = FindMounted(d.panel_id);
    if (mp == nullptr) return;
    const float ratio = ui_.dp_scale();
    if (d.kind == DragState::Kind::kResizeDock) {
      const DpRect client = ClientFromFrame(d.live_frame, kDockStripDp);
      ApplyDocGeometry(*mp, ToPx(client), false, BoxClassForWidthDp(client.w),
                       kZDockPanel);
      ApplyChromeBox(mp->dock_chrome, ToPx(d.live_frame),
                     mp->has_applied_chrome, mp->applied_chrome);
      stage_dp_ = d.live_stage;
      wb_.stage_rect_px_ = ToPx(d.live_stage);
    } else {
      const DpRect client = ClientFromFrame(d.live_frame, kFloatHeaderDp);
      ApplyDocGeometry(*mp, ToPx(client), false, BoxClassForWidthDp(client.w),
                       kZFloat);
      ApplyChromeBox(mp->float_chrome, ToPx(d.live_frame),
                     mp->has_applied_chrome, mp->applied_chrome);
    }
  }

  void FinishDrag() {
    DragState d = *drag_;
    drag_.reset();
    if (!d.moved) return;

    PanelIntent intent = d.base_intent;
    if (d.kind == DragState::Kind::kResizeDock) {
      intent.mode = PanelIntent::Mode::kDocked;
      intent.dock_edge = d.dock_edge;
      intent.dock_size_dp =
          d.dock_edge == DockEdge::kBottom ? d.live_frame.h : d.live_frame.w;
    } else {
      intent.mode = PanelIntent::Mode::kFloating;
      const bool left_anchor =
          (d.live_frame.x + d.live_frame.w / 2) < (d.area.x + d.area.w / 2);
      const bool top_anchor =
          (d.live_frame.y + d.live_frame.h / 2) < (d.area.y + d.area.h / 2);
      if (top_anchor) {
        intent.anchor = left_anchor ? Anchor::kTopLeft : Anchor::kTopRight;
      } else {
        intent.anchor =
            left_anchor ? Anchor::kBottomLeft : Anchor::kBottomRight;
      }
      intent.dx_dp = left_anchor ? d.live_frame.x - d.area.x
                                 : (d.area.x + d.area.w) -
                                       (d.live_frame.x + d.live_frame.w);
      intent.dy_dp = top_anchor ? d.live_frame.y - d.area.y
                                : (d.area.y + d.area.h) -
                                      (d.live_frame.y + d.live_frame.h);
      intent.dx_dp = std::max(0, intent.dx_dp);
      intent.dy_dp = std::max(0, intent.dy_dp);
      if (d.kind == DragState::Kind::kResizeFloat) {
        intent.width_dp = d.live_frame.w;
        intent.height_dp = d.live_frame.h;
      } else {
        intent.width_dp = d.base_intent.width_dp > 0 ? d.base_intent.width_dp
                                                     : d.live_frame.w;
        intent.height_dp = d.base_intent.height_dp;
      }
    }
    CommitPanelIntent(d.panel_id, intent);
  }

  bool HandleBack() {
    if (menu_open_) {
      CloseMenu();
      return true;
    }
    if (!sheet_open_panel_.empty()) {
      RequestCloseSheet();
      return true;
    }
    return false;
  }

  // True when any UI surface can draw on top of the stage rect, so the cached
  // UI layer must be composited over the whole window. Docked panels, the
  // header and chips live outside the stage; floating panels, menus, sheets
  // and drag previews do not.
  bool ChromeOverlapsStage() const {
    if (menu_open_) return true;
    if (!sheet_open_panel_.empty()) return true;
    if (drag_.has_value()) return true;
    for (const auto& [id, panel] : mounted_) {
      if (panel && panel->has_placement &&
          panel->placement.kind == PresentationKind::kFloating) {
        return true;
      }
    }
    return false;
  }

  // --- frame ----------------------------------------------------------------
  void Update() {
    const auto start = std::chrono::steady_clock::now();
    if (dirty_) {
      dirty_ = false;
      UpdateEnvironmentAndHeader();
      SyncMounts();

      std::vector<PanelRequest> requests = BuildRequests();
      PresentResult result = PresentRequests(requests);
      if (ResolveCachedMeasurements(requests, result)) {
        result = PresentRequests(requests);
      }

      bool needs_measure = false;
      for (const Placement& p : result.placements) {
        if (p.needs_measure) needs_measure = true;
      }

      ApplyPlacements(result, requests, /*final_pass=*/!needs_measure);

      if (needs_measure) {
        ui_.Update();
        geometry_changed_ = false;
        const bool measured = ReadMeasurements(requests, result);
        if (measured && ResolveCachedMeasurements(requests, result)) {
          result = PresentRequests(requests);
        }
        ApplyPlacements(result, requests, /*final_pass=*/true);
      }

      // Flush normal placement geometry before laying out any sheet.
      if (geometry_changed_) {
        ui_.Update();
        geometry_changed_ = false;
      }

      UpdateSheet(result, requests);

      if (geometry_changed_) {
        ui_.Update();
        geometry_changed_ = false;
      } else {
        // On-demand rendering may not produce another frame to flush RmlUi
        // data bindings (e.g. a command changed the pen model while closing a
        // menu), so always leave the dirty pass with an update.
        ui_.Update();
      }
    } else if (geometry_changed_) {
      ui_.Update();
      geometry_changed_ = false;
    } else {
      ui_.Update();
    }
    const auto end = std::chrono::steady_clock::now();
    wb_.last_update_ms_ =
        std::chrono::duration<double, std::milli>(end - start).count();
  }

  // --- data ----------------------------------------------------------------
  Workbench& wb_;
  UiHost& ui_;
  PenService& pen_;
  Rml::SharedPtr<Rml::StyleSheetContainer> base_;

  std::vector<std::unique_ptr<PanelDescriptor>> panels_;
  std::vector<std::unique_ptr<ScreenDescriptor>> screens_;
  std::vector<std::unique_ptr<PresetDescriptor>> presets_;
  std::unordered_map<std::string, const PanelDescriptor*> failed_panels_;
  std::unordered_map<std::string, std::string> cli_overrides_;
  std::unordered_map<std::string, DockEdge> last_dock_edge_;
  std::unordered_map<std::string, int> last_dock_size_;
  std::vector<std::string> panel_order_;
  std::filesystem::path layout_path_;

  std::unordered_map<std::string, std::unique_ptr<MountedPanel>> mounted_;
  bool dirty_ = true;
  bool geometry_changed_ = false;

  int safe_top_dp_ = 0;
  int safe_right_dp_ = 0;
  int safe_bottom_dp_ = 0;
  int safe_left_dp_ = 0;
  int keyboard_inset_dp_ = 0;
  bool insets_overridden_ = false;
  int applied_env_[5] = {-1, -1, -1, -1, -1};
  DpRect usable_dp_{};
  DpRect stage_dp_{};
  bool header_shown_ = false;
  bool header_visible_ = false;

  Rml::ElementDocument* header_doc_ = nullptr;
  Recti applied_header_rect_{};
  bool has_applied_header_rect_ = false;
  std::string applied_header_title_;

  Rml::ElementDocument* menu_doc_ = nullptr;
  Rml::Element* menu_items_el_ = nullptr;
  Rml::Element* menu_card_el_ = nullptr;
  bool menu_open_ = false;
  std::unordered_map<Rml::Element*, std::function<void()>> menu_actions_;

  std::string sheet_open_panel_;
  Rml::ElementDocument* sheet_chrome_ = nullptr;
  Rml::Element* sheet_card_el_ = nullptr;
  bool sheet_chrome_modal_ = false;
  bool has_sheet_chrome_rect_ = false;
  Recti sheet_chrome_rect_{};
  bool has_sheet_card_rect_ = false;
  Recti sheet_card_rect_{};
  std::string applied_sheet_title_;

  std::optional<DragState> drag_;
};

// --- Workbench public forwarding --------------------------------------------

Workbench::Workbench(UiHost& ui, PenService& pen)
    : impl_(std::make_unique<Impl>(*this, ui, pen)) {
  BindPenModel(ui.context(), pen);
  impl_->LoadBaseStyles();
  ui.SetPointerHook([impl = impl_.get()](Uint32 type, float px, float py) {
    impl->OnPointerHook(type, px, py);
  });
  MarkDirty();
}

Workbench::~Workbench() = default;

void Workbench::RegisterPanel(std::string plugin_id, bool bundled,
                              PanelDescriptor desc) {
  impl_->RegisterPanel(std::move(plugin_id), bundled, std::move(desc));
}

void Workbench::RegisterScreen(std::string plugin_id, ScreenDescriptor desc) {
  impl_->RegisterScreen(std::move(plugin_id), std::move(desc));
}

void Workbench::RegisterPreset(std::string plugin_id, PresetDescriptor desc) {
  impl_->RegisterPreset(std::move(plugin_id), std::move(desc));
}

void Workbench::UnregisterPlugin(const std::string& plugin_id) {
  impl_->UnregisterPlugin(plugin_id);
}

void Workbench::LoadLayout(bool reset) { impl_->LoadLayout(reset); }

void Workbench::SetProviderOverride(const std::string& panel_id,
                                    const std::string& plugin_id) {
  impl_->cli_overrides_[panel_id] = plugin_id;
  impl_->failed_panels_.erase(panel_id);
  impl_->MarkDirty();
}

void Workbench::ApplyProviderOverrides() {
  impl_->failed_panels_.clear();
  impl_->MarkDirty();
}

void Workbench::SetScreen(const std::string& screen_id) {
  impl_->SetScreen(screen_id);
}

void Workbench::Update() { impl_->Update(); }

void Workbench::Render() { impl_->ui_.Render(); }

void Workbench::MarkDirty() { impl_->MarkDirty(); }

bool Workbench::NeedsUpdate() const {
  return impl_->dirty_ || impl_->geometry_changed_;
}

bool Workbench::ChromeOverlapsStage() const {
  return impl_->ChromeOverlapsStage();
}

void Workbench::OnViewportChanged() {
  impl_->CloseMenu();
  impl_->MarkDirty();
}

void Workbench::SetPanelIntent(const std::string& panel_id,
                               PanelIntent intent) {
  impl_->CommitPanelIntent(panel_id, intent);
}

void Workbench::ResetPanelIntent(const std::string& panel_id) {
  impl_->ResetPanelIntent(panel_id);
}

bool Workbench::HandleBack() { return impl_->HandleBack(); }

void Workbench::SetSafeInsetsDp(int top, int right, int bottom, int left) {
  impl_->insets_overridden_ = true;
  impl_->safe_top_dp_ = std::max(0, top);
  impl_->safe_right_dp_ = std::max(0, right);
  impl_->safe_bottom_dp_ = std::max(0, bottom);
  impl_->safe_left_dp_ = std::max(0, left);
  impl_->MarkDirty();
}

void Workbench::SetKeyboardInsetDp(int bottom) {
  impl_->keyboard_inset_dp_ = std::max(0, bottom);
  impl_->MarkDirty();
}

PenService& Workbench::pen() { return impl_->pen_; }

PresentationKind Workbench::presented_kind(const std::string& panel_id) const {
  const Impl::MountedPanel* mp = impl_->FindMounted(panel_id);
  if (mp == nullptr || !mp->has_placement) return PresentationKind::kHidden;
  return mp->placement.kind;
}

Rml::ElementDocument* Workbench::panel_document(
    const std::string& panel_id) const {
  const Impl::MountedPanel* mp = impl_->FindMounted(panel_id);
  return mp != nullptr ? mp->doc : nullptr;
}

bool Workbench::menu_open() const { return impl_->menu_open_; }
