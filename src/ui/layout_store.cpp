#include "ui/layout_store.h"

#include <SDL3/SDL_filesystem.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <system_error>

namespace {

using nlohmann::json;

constexpr int kMaxStoredDp = 8192;

bool IsValidPanelId(const std::string& id) {
  if (id.empty() || id.size() > 128) return false;
  for (char c : id) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                    c == '.' || c == '_' || c == '-';
    if (!ok) return false;
  }
  return true;
}

int ClampInt(int v, int lo, int hi) { return std::clamp(v, lo, hi); }

int ReadInt(const json& obj, const char* key, int fallback) {
  const auto it = obj.find(key);
  if (it == obj.end()) return fallback;
  if (it->is_number_integer()) {
    const long long v = it->get<long long>();
    if (v < -kMaxStoredDp) return -kMaxStoredDp;
    if (v > kMaxStoredDp) return kMaxStoredDp;
    return static_cast<int>(v);
  }
  if (it->is_number_float()) {
    const double v = it->get<double>();
    if (!std::isfinite(v)) return fallback;
    if (v < -kMaxStoredDp) return -kMaxStoredDp;
    if (v > kMaxStoredDp) return kMaxStoredDp;
    return static_cast<int>(v);
  }
  return fallback;
}

DockEdge ParseDockEdge(const std::string& s, DockEdge fallback) {
  if (s == "left") return DockEdge::kLeft;
  if (s == "right") return DockEdge::kRight;
  if (s == "bottom") return DockEdge::kBottom;
  return fallback;
}

const char* DockEdgeName(DockEdge edge) {
  switch (edge) {
    case DockEdge::kLeft:
      return "left";
    case DockEdge::kRight:
      return "right";
    case DockEdge::kBottom:
      return "bottom";
  }
  return "bottom";
}

Anchor ParseAnchor(const std::string& s, Anchor fallback) {
  std::string normalized;
  normalized.reserve(s.size());
  for (char c : s) {
    if (c == '_' || c == '-' || c == ' ') continue;
    normalized.push_back(
        static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c));
  }
  if (normalized == "topleft") return Anchor::kTopLeft;
  if (normalized == "topright") return Anchor::kTopRight;
  if (normalized == "bottomleft") return Anchor::kBottomLeft;
  if (normalized == "bottomright") return Anchor::kBottomRight;
  return fallback;
}

const char* AnchorName(Anchor anchor) {
  switch (anchor) {
    case Anchor::kTopLeft:
      return "top_left";
    case Anchor::kTopRight:
      return "top_right";
    case Anchor::kBottomLeft:
      return "bottom_left";
    case Anchor::kBottomRight:
      return "bottom_right";
  }
  return "bottom_right";
}

}  // namespace

std::filesystem::path DefaultLayoutPath() {
  char* pref = SDL_GetPrefPath("handwritten-notes", "notes");
  if (pref == nullptr) return {};
  std::filesystem::path base(pref);
  SDL_free(pref);
  return base / "layout.json";
}

std::string SerializeLayout(const WorkspaceLayout& layout) {
  json root;
  root["version"] = 1;
  root["screen"] = layout.screen;

  json panels = json::object();
  for (const auto& [id, intent] : layout.panels) {
    json p = json::object();
    switch (intent.mode) {
      case PanelIntent::Mode::kHidden:
        p["mode"] = "hidden";
        break;
      case PanelIntent::Mode::kDocked:
        p["mode"] = "docked";
        break;
      case PanelIntent::Mode::kFloating:
        p["mode"] = "floating";
        break;
    }
    p["dock_edge"] = DockEdgeName(intent.dock_edge);
    p["dock_size_dp"] = std::max(0, intent.dock_size_dp);
    p["anchor"] = AnchorName(intent.anchor);
    p["dx_dp"] = std::max(0, intent.dx_dp);
    p["dy_dp"] = std::max(0, intent.dy_dp);
    p["width_dp"] = std::max(1, intent.width_dp);
    p["height_dp"] = std::max(0, intent.height_dp);
    panels[id] = std::move(p);
  }
  root["panels"] = std::move(panels);

  json provider = json::object();
  for (const auto& [id, plugin] : layout.provider) {
    provider[id] = plugin;
  }
  root["provider"] = std::move(provider);

  return root.dump(2) + "\n";
}

bool ParseLayout(const std::string& json_text, WorkspaceLayout& out,
                 std::string* error) {
  json root;
  try {
    root = json::parse(json_text);
  } catch (const std::exception& ex) {
    if (error) *error = std::string("invalid JSON: ") + ex.what();
    return false;
  }
  if (!root.is_object()) {
    if (error) *error = "layout root must be an object";
    return false;
  }
  const auto version_it = root.find("version");
  if (version_it == root.end() || !version_it->is_number_integer() ||
      version_it->get<int>() != 1) {
    if (error) *error = "unsupported or missing layout version";
    return false;
  }

  WorkspaceLayout parsed;
  parsed.version = 1;
  parsed.screen = "editor";
  if (const auto it = root.find("screen");
      it != root.end() && it->is_string()) {
    const std::string screen = it->get<std::string>();
    if (!screen.empty() && screen.size() <= 128) parsed.screen = screen;
  }

  if (const auto panels_it = root.find("panels");
      panels_it != root.end() && panels_it->is_object()) {
    for (const auto& [id, value] : panels_it->items()) {
      if (!IsValidPanelId(id) || !value.is_object()) continue;
      PanelIntent intent;
      const auto mode_it = value.find("mode");
      if (mode_it == value.end() || !mode_it->is_string()) continue;
      const std::string mode = mode_it->get<std::string>();
      if (mode == "hidden") {
        intent.mode = PanelIntent::Mode::kHidden;
      } else if (mode == "docked") {
        intent.mode = PanelIntent::Mode::kDocked;
      } else if (mode == "floating") {
        intent.mode = PanelIntent::Mode::kFloating;
      } else {
        continue;
      }
      if (const auto it = value.find("dock_edge");
          it != value.end() && it->is_string()) {
        intent.dock_edge =
            ParseDockEdge(it->get<std::string>(), DockEdge::kBottom);
      }
      intent.dock_size_dp =
          ClampInt(ReadInt(value, "dock_size_dp", 0), 0, kMaxStoredDp);
      if (const auto it = value.find("anchor");
          it != value.end() && it->is_string()) {
        intent.anchor =
            ParseAnchor(it->get<std::string>(), Anchor::kBottomRight);
      }
      intent.dx_dp = ClampInt(ReadInt(value, "dx_dp", 12), 0, kMaxStoredDp);
      intent.dy_dp = ClampInt(ReadInt(value, "dy_dp", 12), 0, kMaxStoredDp);
      intent.width_dp =
          ClampInt(ReadInt(value, "width_dp", 320), 1, kMaxStoredDp);
      intent.height_dp =
          ClampInt(ReadInt(value, "height_dp", 0), 0, kMaxStoredDp);
      parsed.panels.emplace(id, intent);
    }
  }

  if (const auto provider_it = root.find("provider");
      provider_it != root.end() && provider_it->is_object()) {
    for (const auto& [id, value] : provider_it->items()) {
      if (!IsValidPanelId(id) || !value.is_string()) continue;
      const std::string plugin = value.get<std::string>();
      if (plugin.empty() || plugin.size() > 128) continue;
      parsed.provider.emplace(id, plugin);
    }
  }

  out = std::move(parsed);
  return true;
}

bool LoadLayoutFile(const std::filesystem::path& path, WorkspaceLayout& out,
                    std::string* error) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    if (error) *error = "could not open " + path.string();
    return false;
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return ParseLayout(buffer.str(), out, error);
}

bool SaveLayoutFile(const std::filesystem::path& path,
                    const WorkspaceLayout& layout, std::string* error) {
  if (path.empty()) {
    if (error) *error = "empty layout path";
    return false;
  }
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
  }
  const std::string data = SerializeLayout(layout);
  const std::filesystem::path tmp = path.string() + ".tmp";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) {
      if (error) *error = "could not open temp layout file " + tmp.string();
      return false;
    }
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    out.flush();
    if (!out) {
      if (error) *error = "failed writing temp layout file " + tmp.string();
      return false;
    }
  }
  std::filesystem::rename(tmp, path, ec);
  if (ec) {
    // Some filesystems refuse to rename over an existing file; replace.
    std::error_code remove_ec;
    std::filesystem::remove(path, remove_ec);
    ec.clear();
    std::filesystem::rename(tmp, path, ec);
  }
  if (ec) {
    if (error) *error = "could not replace layout file: " + ec.message();
    std::error_code tmp_ec;
    std::filesystem::remove(tmp, tmp_ec);
    return false;
  }
  return true;
}
