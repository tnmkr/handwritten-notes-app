#include "plugin/plugin_host.h"

#include <SDL3/SDL_log.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <nlohmann/json.hpp>
#include <optional>
#include <sstream>
#include <utility>

#include "plugin/lua_api.h"
#include "ui/ui_host.h"
#include "ui/workbench.h"

namespace {

constexpr int kHookCount = 10000;
constexpr std::uint64_t kBundledInstructionBudget = 5000000;
constexpr std::uint64_t kThirdPartyInstructionBudget = 200000;

using nlohmann::json;

bool IsValidId(const std::string& id) {
  if (id.empty() || id.size() > 128) return false;
  for (char c : id) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                    c == '.' || c == '_' || c == '-';
    if (!ok) return false;
  }
  return true;
}

bool NormalizeRelative(const std::string& input, std::string& out) {
  if (input.empty() || input.size() > 512) return false;
  if (input.find('\\') != std::string::npos) return false;
  if (input[0] == '/') return false;
  if (input.size() >= 2 && input[1] == ':') return false;
  const std::filesystem::path path(input);
  if (path.is_absolute()) return false;
  for (const auto& part : path) {
    if (part == "..") return false;
  }
  const std::filesystem::path normalized = path.lexically_normal();
  const std::string generic = normalized.generic_string();
  if (generic.empty() || generic == ".") return false;
  out = generic;
  return true;
}

bool ParseManifest(const std::string& text, bool expect_bundled, Manifest& out,
                   std::string& error) {
  json root;
  try {
    root = json::parse(text);
  } catch (const std::exception& ex) {
    error = std::string("invalid JSON: ") + ex.what();
    return false;
  }
  if (!root.is_object()) {
    error = "manifest root must be an object";
    return false;
  }
  Manifest m;
  try {
    if (!root.contains("id") || !root["id"].is_string()) {
      error = "manifest.id is required";
      return false;
    }
    m.id = root["id"].get<std::string>();
    if (!IsValidId(m.id)) {
      error = "manifest.id must match [a-z0-9_.-]+";
      return false;
    }
    m.name = root.value("name", m.id);
    m.version = root.value("version", "0.0.0");
    if (!root.contains("ui_api") || !root["ui_api"].is_number_integer()) {
      error = "manifest.ui_api must be an integer";
      return false;
    }
    m.ui_api = root["ui_api"].get<int>();
    if (m.ui_api != 1) {
      error = "unsupported ui_api version " + std::to_string(m.ui_api) +
              " (expected 1)";
      return false;
    }
    m.bundled = root.value("bundled", false);
    if (expect_bundled && !m.bundled) {
      error = "bundled plugin manifest must set bundled=true";
      return false;
    }
    if (!expect_bundled && m.bundled) {
      error = "bundled=true is reserved for bundled plugins";
      return false;
    }
    if (!root.contains("entry") || !root["entry"].is_string()) {
      error = "manifest.entry is required";
      return false;
    }
    if (!NormalizeRelative(root["entry"].get<std::string>(), m.entry)) {
      error =
          "manifest.entry must be a relative path inside the plugin directory";
      return false;
    }
    if (const auto it = root.find("provides"); it != root.end()) {
      if (!it->is_array()) {
        error = "manifest.provides must be an array of strings";
        return false;
      }
      for (const auto& item : *it) {
        if (!item.is_string()) {
          error = "manifest.provides must be an array of strings";
          return false;
        }
        m.provides.push_back(item.get<std::string>());
      }
    }
    if (const auto it = root.find("permissions"); it != root.end()) {
      if (!it->is_array()) {
        error = "manifest.permissions must be an array of strings";
        return false;
      }
      for (const auto& item : *it) {
        if (!item.is_string()) {
          error = "manifest.permissions must be an array of strings";
          return false;
        }
        m.permissions.push_back(item.get<std::string>());
      }
    }
  } catch (const std::exception& ex) {
    error = std::string("invalid manifest field: ") + ex.what();
    return false;
  }
  out = std::move(m);
  return true;
}

int LuaTraceback(lua_State* L) {
  const char* message = lua_tostring(L, 1);
  if (message == nullptr) {
    if (lua_isnoneornil(L, 1)) {
      message = "(error object is not a string)";
    } else {
      luaL_tolstring(L, 1, nullptr);
      message = lua_tostring(L, -1);
    }
  }
  luaL_traceback(L, L, message, 1);
  return 1;
}

void InstructionHook(lua_State* L, lua_Debug* /*ar*/) {
  auto* plugin = *static_cast<PluginHost::Plugin**>(lua_getextraspace(L));
  if (plugin == nullptr) return;
  plugin->instructions_used += static_cast<std::uint64_t>(kHookCount);
  if (plugin->instructions_used > plugin->instruction_budget) {
    plugin->budget_exhausted = true;
    char message[96];
    std::snprintf(message, sizeof(message),
                  "instruction budget exceeded (%llu instructions)",
                  static_cast<unsigned long long>(plugin->instruction_budget));
    luaL_error(L, "%s", message);
  }
}

void LogPluginError(const PluginHost::Plugin& plugin, const std::string& what,
                    const std::string& error) {
  SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[%s] %s failed: %s",
               plugin.manifest.id.c_str(), what.c_str(), error.c_str());
}

}  // namespace

PluginHost::PluginHost(Workbench& workbench, UiHost& ui)
    : workbench_(workbench), ui_(ui) {}

PluginHost::~PluginHost() { UnloadAll(); }

PenService& PluginHost::pen() { return workbench_.pen(); }

const char* PluginHost::ApiVersion() { return "1.0"; }

bool PluginHost::HasPermission(const Plugin& plugin,
                               const std::string& capability) const {
  return std::find(plugin.manifest.permissions.begin(),
                   plugin.manifest.permissions.end(),
                   capability) != plugin.manifest.permissions.end();
}

bool PluginHost::ResolvePluginPath(const Plugin& plugin,
                                   const std::string& relative,
                                   std::string& out, std::string* error) const {
  std::string normalized;
  if (!NormalizeRelative(relative, normalized)) {
    if (error)
      *error = "path must stay inside the plugin directory: " + relative;
    return false;
  }
  if (plugin.bundled) {
    out = plugin.asset_dir + "/" + normalized;
    return true;
  }
  out = (plugin.dir / std::filesystem::path(normalized)).generic_string();
  return true;
}

bool PluginHost::InitLua(Plugin& plugin) {
  plugin.lua = std::make_unique<sol::state>();
  lua_State* L = plugin.lua->lua_state();
  *static_cast<Plugin**>(lua_getextraspace(L)) = &plugin;
  plugin.instruction_budget =
      plugin.bundled ? kBundledInstructionBudget : kThirdPartyInstructionBudget;
  plugin.instructions_used = 0;
  plugin.budget_exhausted = false;
  plugin.call_depth = 0;

  plugin.lua->open_libraries(sol::lib::base, sol::lib::table, sol::lib::string,
                             sol::lib::math, sol::lib::utf8);
  // No filesystem/process access from the sandbox: package (require), io, os
  // and debug are never opened; strip the base-library file loaders too.
  (*plugin.lua)["dofile"] = sol::nil;
  (*plugin.lua)["loadfile"] = sol::nil;

  BindHostApi(*plugin.lua, *this, plugin);
  lua_sethook(L, &InstructionHook, LUA_MASKCOUNT, kHookCount);
  return true;
}

bool PluginHost::ExecuteBundledChunk(Plugin& plugin,
                                     const std::string& chunk_name,
                                     const std::string& source) {
  const auto start = std::chrono::steady_clock::now();
  ++lua_calls_;
  if (plugin.call_depth == 0) {
    plugin.instructions_used = 0;
    plugin.budget_exhausted = false;
  }
  ++plugin.call_depth;

  lua_State* L = plugin.lua->lua_state();
  const int base = lua_gettop(L);
  bool ok = false;
  std::string error_text;

  lua_pushcfunction(L, &LuaTraceback);
  const std::string chunk_id = "@" + chunk_name;
  const int load_status =
      luaL_loadbufferx(L, source.data(), source.size(), chunk_id.c_str(), "t");
  if (load_status != LUA_OK) {
    const char* message = lua_tostring(L, -1);
    error_text = message != nullptr ? message : "failed to load chunk";
    lua_settop(L, base);
  } else {
    const int call_status = lua_pcall(L, 0, 0, base + 1);
    if (call_status != LUA_OK) {
      const char* message = lua_tostring(L, -1);
      error_text = message != nullptr ? message : "runtime error";
    } else {
      ok = true;
    }
    lua_settop(L, base);
  }

  --plugin.call_depth;
  lua_time_ms_ += std::chrono::duration<double, std::milli>(
                      std::chrono::steady_clock::now() - start)
                      .count();
  if (!ok) LogPluginError(plugin, chunk_name, error_text);
  return ok;
}

bool PluginHost::InvokeProtected(
    Plugin& plugin, const std::string& what,
    const std::function<sol::protected_function_result()>& call) {
  const auto start = std::chrono::steady_clock::now();
  ++lua_calls_;
  if (plugin.call_depth == 0) {
    plugin.instructions_used = 0;
    plugin.budget_exhausted = false;
  }
  ++plugin.call_depth;

  bool ok = false;
  std::string error_text;
  try {
    sol::protected_function_result result = call();
    if (result.valid()) {
      ok = true;
    } else {
      sol::error error = result;
      error_text = error.what();
    }
  } catch (const std::exception& ex) {
    error_text = ex.what();
  } catch (...) {
    error_text = "unknown Lua error";
  }

  --plugin.call_depth;
  lua_time_ms_ += std::chrono::duration<double, std::milli>(
                      std::chrono::steady_clock::now() - start)
                      .count();
  if (!ok) LogPluginError(plugin, what, error_text);
  return ok;
}

bool PluginHost::RegisterLuaCommand(Plugin& plugin, const std::string& id,
                                    const std::string& title,
                                    const std::string& icon,
                                    sol::protected_function fn) {
  auto holder = std::make_shared<sol::protected_function>(std::move(fn));
  Plugin* plugin_ptr = &plugin;
  const std::string what = "command " + id;
  CommandRegistry::Command command;
  command.id = id;
  command.title = title.empty() ? id : title;
  command.icon = icon;
  command.plugin_id = plugin.manifest.id;
  command.run = [this, plugin_ptr, holder, what]() {
    if (plugin_ptr->unloaded) return;
    InvokeProtected(*plugin_ptr, what, [&]() { return (*holder)(); });
  };
  return workbench_.commands().Register(std::move(command));
}

void PluginHost::UnloadPlugin(const std::string& id) {
  const auto it = plugins_.find(id);
  if (it == plugins_.end()) return;
  Plugin& plugin = *it->second;
  plugin.unloaded = true;
  // Remove host registrations while the Lua state is still alive, then drop
  // the state (which owns the closures held by commands/subscribers).
  workbench_.UnregisterPlugin(id);
  workbench_.commands().UnregisterPlugin(id);
  for (const PenService::Subscription subscription : plugin.pen_subscriptions) {
    pen().Unsubscribe(subscription);
  }
  plugin.pen_subscriptions.clear();
  std::erase(loaded_order_, &plugin);
  plugins_.erase(it);
}

void PluginHost::UnloadAll() {
  std::vector<std::string> ids;
  ids.reserve(plugins_.size());
  for (const auto& [id, plugin] : plugins_) ids.push_back(id);
  for (const std::string& id : ids) UnloadPlugin(id);
}

bool PluginHost::LoadBundled(const std::string& asset_dir_in) {
  std::string asset_dir;
  if (!NormalizeRelative(asset_dir_in, asset_dir) ||
      asset_dir.find('/') != std::string::npos) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[plugin] invalid bundled asset directory '%s'",
                 asset_dir_in.c_str());
    return false;
  }
  const std::string manifest_path = asset_dir + "/manifest.json";
  std::string manifest_text;
  if (!ui_.files().ReadTextFile(manifest_path, manifest_text)) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[plugin] bundled manifest not found: %s",
                 manifest_path.c_str());
    return false;
  }
  Manifest manifest;
  std::string error;
  if (!ParseManifest(manifest_text, /*expect_bundled=*/true, manifest, error)) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[plugin] invalid manifest %s: %s", manifest_path.c_str(),
                 error.c_str());
    return false;
  }
  if (plugins_.contains(manifest.id)) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[plugin] duplicate plugin id '%s'", manifest.id.c_str());
    return false;
  }

  auto plugin = std::make_unique<Plugin>();
  plugin->manifest = manifest;
  plugin->bundled = true;
  plugin->asset_dir = asset_dir;
  if (!InitLua(*plugin)) return false;

  std::string entry_path;
  std::string source;
  bool ok = ResolvePluginPath(*plugin, manifest.entry, entry_path, &error) &&
            ui_.files().ReadTextFile(entry_path, source);
  if (!ok) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[plugin] %s: could not read entry %s", manifest.id.c_str(),
                 manifest.entry.c_str());
  } else {
    ok = ExecuteBundledChunk(*plugin, entry_path, source);
  }

  if (!ok) {
    plugin->unloaded = true;
    workbench_.UnregisterPlugin(manifest.id);
    workbench_.commands().UnregisterPlugin(manifest.id);
    for (const auto subscription : plugin->pen_subscriptions) {
      pen().Unsubscribe(subscription);
    }
    plugin->pen_subscriptions.clear();
    plugin->lua.reset();
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[plugin] bundled plugin '%s' disabled after load failure",
                 manifest.id.c_str());
    return false;
  }

  const std::string id = manifest.id;
  Plugin* raw = plugin.get();
  plugins_.emplace(id, std::move(plugin));
  loaded_order_.push_back(raw);
  SDL_Log("[plugin] loaded bundled %s (%s v%s, %zu permissions)", id.c_str(),
          raw->manifest.name.c_str(), raw->manifest.version.c_str(),
          raw->manifest.permissions.size());
  return true;
}

bool PluginHost::LoadDir(const std::filesystem::path& dir_in) {
  std::error_code ec;
  std::filesystem::path dir = std::filesystem::absolute(dir_in, ec);
  if (ec) dir = dir_in;
  dir = dir.lexically_normal();
  if (!std::filesystem::is_directory(dir, ec)) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[plugin] plugin directory not found: %s",
                 dir.generic_string().c_str());
    return false;
  }

  std::ifstream manifest_file(dir / "manifest.json", std::ios::binary);
  if (!manifest_file) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[plugin] manifest.json missing in %s",
                 dir.generic_string().c_str());
    return false;
  }
  std::ostringstream buffer;
  buffer << manifest_file.rdbuf();

  Manifest manifest;
  std::string error;
  if (!ParseManifest(buffer.str(), /*expect_bundled=*/false, manifest, error)) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[plugin] invalid manifest in %s: %s",
                 dir.generic_string().c_str(), error.c_str());
    return false;
  }
  if (plugins_.contains(manifest.id)) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[plugin] duplicate plugin id '%s'", manifest.id.c_str());
    return false;
  }

  auto plugin = std::make_unique<Plugin>();
  plugin->manifest = manifest;
  plugin->bundled = false;
  plugin->dir = dir;
  if (!InitLua(*plugin)) return false;

  std::string entry_rel;
  if (!NormalizeRelative(manifest.entry, entry_rel)) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[plugin] %s: invalid entry path", manifest.id.c_str());
    return false;
  }
  const std::filesystem::path entry_path =
      dir / std::filesystem::path(entry_rel);
  const std::string entry_string = entry_path.generic_string();
  const bool ok = InvokeProtected(*plugin, "load " + entry_string, [&]() {
    return plugin->lua->safe_script_file(entry_string,
                                         sol::script_pass_on_error);
  });
  if (!ok) {
    plugin->unloaded = true;
    workbench_.UnregisterPlugin(manifest.id);
    workbench_.commands().UnregisterPlugin(manifest.id);
    for (const auto subscription : plugin->pen_subscriptions) {
      pen().Unsubscribe(subscription);
    }
    plugin->pen_subscriptions.clear();
    plugin->lua.reset();
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[plugin] plugin '%s' disabled after load failure",
                 manifest.id.c_str());
    return false;
  }

  const std::string id = manifest.id;
  Plugin* raw = plugin.get();
  plugins_.emplace(id, std::move(plugin));
  loaded_order_.push_back(raw);
  SDL_Log("[plugin] loaded dev plugin %s from %s", id.c_str(),
          dir.generic_string().c_str());
  return true;
}
