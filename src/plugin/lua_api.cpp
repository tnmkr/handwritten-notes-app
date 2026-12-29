#include "plugin/lua_api.h"

#include <SDL3/SDL_log.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "plugin/plugin_host.h"
#include "ui/ui_host.h"
#include "ui/workbench.h"

namespace {

bool IsValidId(const std::string& id) {
  if (id.empty() || id.size() > 128) return false;
  for (char c : id) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                    c == '.' || c == '_' || c == '-';
    if (!ok) return false;
  }
  return true;
}

int ClampHint(int value, int fallback) {
  if (value <= 0) return fallback;
  return std::clamp(value, 1, 4096);
}

std::string ArgToString(lua_State* L, int index) {
  size_t length = 0;
  const char* text = luaL_tolstring(L, index, &length);
  std::string result =
      text != nullptr ? std::string(text, length) : std::string();
  lua_pop(L, 1);
  return result;
}

std::string FormatLuaArgs(sol::variadic_args args) {
  lua_State* L = args.lua_state();
  const int count = static_cast<int>(args.size());
  if (count <= 0) return {};
  const int first = args[0].stack_index();
  const std::string format = ArgToString(L, first);
  if (count == 1) return format;

  std::string out;
  int next_arg = 1;
  for (size_t i = 0; i < format.size(); ++i) {
    const char c = format[i];
    if (c != '%' || i + 1 >= format.size()) {
      out.push_back(c);
      continue;
    }
    if (format[i + 1] == '%') {
      out.push_back('%');
      ++i;
      continue;
    }
    size_t j = i + 1;
    while (j < format.size() &&
           (std::strchr("-+ #0", format[j]) != nullptr ||
            std::isdigit(static_cast<unsigned char>(format[j])) ||
            format[j] == '.')) {
      ++j;
    }
    if (j >= format.size()) {
      out.append(format.substr(i));
      break;
    }
    const char spec = format[j];
    if (next_arg >= count) {
      out.append(format.substr(i, j - i + 1));
      i = j;
      continue;
    }
    const int arg_index = first + next_arg;
    if (spec == 'd' || spec == 'i') {
      char buffer[64];
      const std::string cfmt = "%" + format.substr(i + 1, j - i - 1) + "lld";
      std::snprintf(buffer, sizeof(buffer), cfmt.c_str(),
                    static_cast<long long>(lua_tointeger(L, arg_index)));
      out += buffer;
      ++next_arg;
    } else if (spec == 'u' || spec == 'x' || spec == 'X' || spec == 'o') {
      char buffer[64];
      const std::string cfmt =
          "%" + format.substr(i + 1, j - i - 1) + "ll" + spec;
      std::snprintf(
          buffer, sizeof(buffer), cfmt.c_str(),
          static_cast<unsigned long long>(lua_tointeger(L, arg_index)));
      out += buffer;
      ++next_arg;
    } else if (spec == 'f' || spec == 'F' || spec == 'e' || spec == 'E' ||
               spec == 'g' || spec == 'G') {
      char buffer[128];
      const std::string cfmt = "%" + format.substr(i + 1, j - i - 1) + spec;
      std::snprintf(buffer, sizeof(buffer), cfmt.c_str(),
                    lua_tonumber(L, arg_index));
      out += buffer;
      ++next_arg;
    } else if (spec == 's') {
      out += ArgToString(L, arg_index);
      ++next_arg;
    } else if (spec == 'c') {
      out.push_back(static_cast<char>(lua_tointeger(L, arg_index)));
      ++next_arg;
    } else {
      out.push_back('%');
      out.push_back(spec);
      ++next_arg;
    }
    i = j;
  }
  return out;
}

std::optional<Anchor> ParseAnchorString(const std::string& raw) {
  std::string normalized;
  normalized.reserve(raw.size());
  for (char c : raw) {
    if (c == '_' || c == '-' || c == ' ') continue;
    normalized.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (normalized == "topleft") return Anchor::kTopLeft;
  if (normalized == "topright") return Anchor::kTopRight;
  if (normalized == "bottomleft") return Anchor::kBottomLeft;
  if (normalized == "bottomright") return Anchor::kBottomRight;
  return std::nullopt;
}

}  // namespace

void BindHostApi(sol::state& lua, PluginHost& host,
                 PluginHost::Plugin& plugin) {
  lua_State* L = lua.lua_state();
  const std::string plugin_id = plugin.manifest.id;

  auto require = [&](const char* capability) -> bool {
    if (host.HasPermission(plugin, capability)) return true;
    luaL_error(L, "plugin '%s' lacks capability '%s'", plugin_id.c_str(),
               capability);
    return false;
  };

  sol::table host_tbl = lua.create_named_table("host");

  // ---- host.app ------------------------------------------------------------
  sol::table app = lua.create_table();
  host_tbl["app"] = app;
  app.set_function("version",
                   []() { return std::string(PluginHost::ApiVersion()); });

  // ---- host.log ------------------------------------------------------------
  sol::table log = lua.create_table();
  host_tbl["log"] = log;
  log.set_function("info", [plugin_id](sol::variadic_args args) {
    const std::string message = FormatLuaArgs(args);
    SDL_Log("[%s] %s", plugin_id.c_str(), message.c_str());
  });
  log.set_function("warn", [plugin_id](sol::variadic_args args) {
    const std::string message = FormatLuaArgs(args);
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[%s] %s", plugin_id.c_str(),
                message.c_str());
  });
  log.set_function("error", [plugin_id](sol::variadic_args args) {
    const std::string message = FormatLuaArgs(args);
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[%s] %s", plugin_id.c_str(),
                 message.c_str());
  });

  // ---- host.ui -------------------------------------------------------------
  sol::table ui = lua.create_table();
  host_tbl["ui"] = ui;
  ui.set_function("register_panel", [&host, &plugin, L, require](sol::table t) {
    if (!require("ui.register")) return;
    auto fail = [L](const std::string& message) {
      luaL_error(L, "register_panel: %s", message.c_str());
    };
    sol::optional<std::string> id = t["id"];
    sol::optional<std::string> title = t["title"];
    sol::optional<std::string> rml = t["rml"];
    if (!id || !IsValidId(*id)) {
      fail("id is required and must match [a-z0-9_.-]+");
      return;
    }
    if (!title || title->empty()) {
      fail("title is required");
      return;
    }
    if (!rml) {
      fail("rml is required");
      return;
    }
    PanelDescriptor desc;
    desc.id = *id;
    desc.title = *title;
    std::string error;
    if (!host.ResolvePluginPath(plugin, *rml, desc.rml_path, &error)) {
      fail(error);
      return;
    }
    if (sol::optional<std::string> icon = t["icon"]) desc.icon = *icon;
    if (sol::optional<sol::table> rcss = t["rcss"]) {
      for (const auto& kv : *rcss) {
        sol::object value = kv.second;
        if (value.get_type() != sol::type::string) {
          fail("rcss must be an array of strings");
          return;
        }
        std::string resolved;
        if (!host.ResolvePluginPath(plugin, value.as<std::string>(), resolved,
                                    &error)) {
          fail(error);
          return;
        }
        desc.rcss_paths.push_back(std::move(resolved));
      }
    }
    if (sol::optional<sol::table> size = t["size"]) {
      if (sol::optional<int> v = (*size)["min_width"]) {
        desc.hints.min_width_dp = ClampHint(*v, desc.hints.min_width_dp);
      }
      if (sol::optional<int> v = (*size)["min_height"]) {
        desc.hints.min_height_dp = ClampHint(*v, desc.hints.min_height_dp);
      }
      if (sol::optional<int> v = (*size)["preferred_width"]) {
        desc.hints.preferred_width_dp =
            ClampHint(*v, desc.hints.preferred_width_dp);
      }
    }
    desc.allow_pen_model = host.HasPermission(plugin, "pen");
    host.workbench().RegisterPanel(plugin.manifest.id, plugin.bundled,
                                   std::move(desc));
  });

  ui.set_function(
      "register_screen", [&host, &plugin, L, require](sol::table t) {
        if (!require("ui.register")) return;
        sol::optional<std::string> id = t["id"];
        sol::optional<std::string> title = t["title"];
        sol::optional<std::string> main = t["main"];
        if (!id || !IsValidId(*id)) {
          luaL_error(
              L, "register_screen: id is required and must match [a-z0-9_.-]+");
          return;
        }
        if (!title || title->empty()) {
          luaL_error(L, "register_screen: title is required");
          return;
        }
        const std::string main_mode = main.value_or("canvas");
        if (main_mode != "canvas") {
          luaL_error(
              L, "register_screen: only main = \"canvas\" is supported in M1");
          return;
        }
        ScreenDescriptor desc;
        desc.id = *id;
        desc.title = *title;
        desc.main = main_mode;
        host.workbench().RegisterScreen(plugin.manifest.id, std::move(desc));
      });

  sol::table layout = lua.create_table();
  host_tbl["layout"] = layout;
  layout.set_function(
      "register_preset", [&host, &plugin, L, require](sol::table t) {
        if (!require("ui.register")) return;
        auto fail = [L](const std::string& message) {
          luaL_error(L, "register_preset: %s", message.c_str());
        };
        sol::optional<std::string> id = t["id"];
        sol::optional<std::string> screen = t["screen"];
        if (!id || !IsValidId(*id)) {
          fail("id is required and must match [a-z0-9_.-]+");
          return;
        }
        if (!screen || screen->empty()) {
          fail("screen is required");
          return;
        }
        sol::optional<sol::table> panels = t["panels"];
        if (!panels) {
          fail("panels array is required");
          return;
        }
        PresetDescriptor preset;
        preset.id = *id;
        preset.screen = *screen;
        for (const auto& kv : *panels) {
          sol::object entry_obj = kv.second;
          if (entry_obj.get_type() != sol::type::table) {
            fail("each panels entry must be a table");
            return;
          }
          sol::table entry = entry_obj.as<sol::table>();
          sol::optional<std::string> panel_id = entry["id"];
          if (!panel_id || panel_id->empty()) {
            fail("panel id is required");
            return;
          }
          PresetPanel preset_panel;
          preset_panel.id = *panel_id;
          if (sol::optional<sol::table> flt = entry["float"]) {
            PanelIntent intent;
            intent.mode = PanelIntent::Mode::kFloating;
            intent.anchor = Anchor::kBottomRight;
            intent.dx_dp = 12;
            intent.dy_dp = 12;
            intent.width_dp = 320;
            intent.height_dp = 0;
            if (sol::optional<std::string> anchor = (*flt)["anchor"]) {
              const auto parsed = ParseAnchorString(*anchor);
              if (!parsed) {
                fail(
                    "float.anchor must be "
                    "top_left/top_right/bottom_left/bottom_right");
                return;
              }
              intent.anchor = *parsed;
            }
            if (sol::optional<int> v = (*flt)["dx"]) {
              intent.dx_dp = std::clamp(*v, 0, 8192);
            }
            if (sol::optional<int> v = (*flt)["dy"]) {
              intent.dy_dp = std::clamp(*v, 0, 8192);
            }
            if (sol::optional<int> v = (*flt)["width"]) {
              intent.width_dp = ClampHint(*v, 320);
            }
            if (sol::optional<int> v = (*flt)["height"]) {
              intent.height_dp = std::clamp(*v, 0, 8192);
            }
            preset_panel.intent = intent;
          } else {
            sol::optional<std::string> dock = entry["dock"];
            const std::string dock_name = dock.value_or("bottom");
            PanelIntent intent;
            intent.mode = PanelIntent::Mode::kDocked;
            if (dock_name == "left") {
              intent.dock_edge = DockEdge::kLeft;
            } else if (dock_name == "right") {
              intent.dock_edge = DockEdge::kRight;
            } else if (dock_name == "bottom") {
              intent.dock_edge = DockEdge::kBottom;
            } else {
              fail("dock must be \"left\", \"right\" or \"bottom\"");
              return;
            }
            sol::object size_obj = entry["size"];
            if (size_obj.get_type() != sol::type::none &&
                size_obj.get_type() != sol::type::lua_nil) {
              if (size_obj.get_type() == sol::type::number) {
                intent.dock_size_dp = std::clamp(
                    static_cast<int>(size_obj.as<double>()), 0, 8192);
              } else if (size_obj.get_type() == sol::type::string &&
                         size_obj.as<std::string>() == "auto") {
                intent.dock_size_dp = 0;
              } else {
                fail("size must be \"auto\" or a number");
                return;
              }
            }
            preset_panel.intent = intent;
          }
          preset.panels.push_back(std::move(preset_panel));
        }
        host.workbench().RegisterPreset(plugin.manifest.id, std::move(preset));
      });

  // ---- host.commands -------------------------------------------------------
  sol::table commands = lua.create_table();
  host_tbl["commands"] = commands;
  commands.set_function("register", [&host, &plugin, L, require](sol::table t) {
    if (!require("commands.register")) return;
    sol::optional<std::string> id = t["id"];
    if (!id || !IsValidId(*id)) {
      luaL_error(
          L, "commands.register: id is required and must match [a-z0-9_.-]+");
      return;
    }
    sol::optional<std::string> title = t["title"];
    sol::optional<std::string> icon = t["icon"];
    sol::object run_obj = t["run"];
    if (run_obj.get_type() != sol::type::function) {
      luaL_error(L, "commands.register: run must be a function");
      return;
    }
    sol::protected_function fn = run_obj.as<sol::protected_function>();
    if (!host.RegisterLuaCommand(plugin, *id, title.value_or(*id),
                                 icon.value_or(""), std::move(fn))) {
      luaL_error(L, "commands.register: command '%s' is already registered",
                 id->c_str());
      return;
    }
  });
  commands.set_function("run", [&host, L](const std::string& id) {
    const bool ok = host.workbench().commands().Run(id);
    if (!ok) {
      SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                  "[commands] host.commands.run('%s') failed", id.c_str());
    }
    (void)L;
    return ok;
  });

  // ---- host.pen ------------------------------------------------------------
  sol::table pen = lua.create_table();
  host_tbl["pen"] = pen;
  pen.set_function("get", [&host, &plugin, L, require]() -> sol::object {
    if (!require("pen")) return sol::nil;
    const PenService::State state = host.pen().state();
    return plugin.lua->create_table_with(
        "size", state.size, "color_index", state.color_index, "tip",
        static_cast<int>(state.tip), "pressure_enabled",
        state.pressure_enabled);
  });
  pen.set_function("limits", [&plugin, L, require]() -> sol::object {
    if (!require("pen")) return sol::nil;
    return plugin.lua->create_table_with("size_min", kMinPenSize, "size_max",
                                         kMaxPenSize, "palette_size",
                                         static_cast<int>(kPalette.size()));
  });
  pen.set_function("set_size", [&host, L, require](int px) {
    if (!require("pen")) return;
    host.pen().SetSize(px);
  });
  pen.set_function("set_color_index", [&host, L, require](int index) {
    if (!require("pen")) return;
    host.pen().SetColorIndex(index);
  });
  pen.set_function("set_tip", [&host, L, require](int tip) {
    if (!require("pen")) return;
    host.pen().SetTip(static_cast<PenTip>(tip));
  });
  pen.set_function("set_pressure_enabled", [&host, L, require](bool enabled) {
    if (!require("pen")) return;
    host.pen().SetPressureEnabled(enabled);
  });
  pen.set_function("reset", [&host, L, require]() {
    if (!require("pen")) return;
    host.pen().Reset();
  });
  pen.set_function(
      "subscribe",
      [&host, &plugin, L,
       require](sol::protected_function fn) -> std::uint64_t {
        if (!require("pen")) return 0;
        auto holder = std::make_shared<sol::protected_function>(std::move(fn));
        auto id_state = std::make_shared<PenService::Subscription>(0);
        auto active = std::make_shared<bool>(true);
        PluginHost* host_ptr = &host;
        PluginHost::Plugin* plugin_ptr = &plugin;
        const PenService::Subscription subscription = host.pen().Subscribe(
            [host_ptr, plugin_ptr, holder, id_state, active](
                const PenService::State&, const PenService::State& after) {
              if (!*active || plugin_ptr->unloaded) return;
              const bool ok = host_ptr->InvokeProtected(
                  *plugin_ptr, "pen.subscribe callback", [&]() {
                    sol::table state = plugin_ptr->lua->create_table_with(
                        "size", after.size, "color_index", after.color_index,
                        "tip", static_cast<int>(after.tip), "pressure_enabled",
                        after.pressure_enabled);
                    return (*holder)(state);
                  });
              if (!ok) {
                *active = false;
                host_ptr->pen().Unsubscribe(*id_state);
                auto& subscriptions = plugin_ptr->pen_subscriptions;
                std::erase(subscriptions, *id_state);
              }
            });
        *id_state = subscription;
        plugin.pen_subscriptions.push_back(subscription);
        return subscription;
      });
}
