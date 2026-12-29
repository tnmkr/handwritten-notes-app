#pragma once

#include <sol/sol.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "app/pen_service.h"

class UiHost;
class Workbench;

struct Manifest {
  std::string id;
  std::string name;
  std::string version;
  int ui_api = 0;
  bool bundled = false;
  std::string entry;
  std::vector<std::string> provides;
  std::vector<std::string> permissions;
};

// Loads plugins (bundled or desktop directories), owns one sandboxed Lua state
// per plugin, checks capabilities and invokes Lua only through protected calls
// with an instruction budget.
class PluginHost {
 public:
  struct Plugin {
    Manifest manifest;
    bool bundled = false;
    std::filesystem::path dir;  // desktop dev plugin directory
    std::string asset_dir;      // bundled asset root, e.g. "core"
    std::unique_ptr<sol::state> lua;
    std::uint64_t instructions_used = 0;
    std::uint64_t instruction_budget = 200000;
    bool budget_exhausted = false;
    int call_depth = 0;
    std::vector<PenService::Subscription> pen_subscriptions;
    bool unloaded = false;
  };

  PluginHost(Workbench& workbench, UiHost& ui);
  ~PluginHost();
  PluginHost(const PluginHost&) = delete;
  PluginHost& operator=(const PluginHost&) = delete;

  // Reads assets/<asset_dir>/manifest.json through the host file interface.
  bool LoadBundled(const std::string& asset_dir = "core");
  // Desktop dev plugin directory (--plugin).
  bool LoadDir(const std::filesystem::path& dir);
  void UnloadAll();

  Workbench& workbench() { return workbench_; }
  UiHost& ui() { return ui_; }
  PenService& pen();
  const Workbench& workbench() const { return workbench_; }

  std::uint64_t lua_calls() const { return lua_calls_; }
  double lua_time_ms() const { return lua_time_ms_; }
  const std::vector<Plugin*>& loaded_plugins() const { return loaded_order_; }

  bool HasPermission(const Plugin& plugin, const std::string& capability) const;
  // Resolves a plugin-relative asset path inside the plugin root. Returns
  // false (and an error message) if the path is absolute or escapes the root.
  bool ResolvePluginPath(const Plugin& plugin, const std::string& relative,
                         std::string& out, std::string* error = nullptr) const;
  bool RegisterLuaCommand(Plugin& plugin, const std::string& id,
                          const std::string& title, const std::string& icon,
                          sol::protected_function fn);
  // Runs a Lua callable inside a protected call, accounting budget and time.
  bool InvokeProtected(Plugin& plugin, const std::string& what,
                       const std::function<sol::protected_function_result()>& call);

  static const char* ApiVersion();

 private:
  bool LoadPlugin(std::unique_ptr<Plugin> plugin);
  bool InitLua(Plugin& plugin);
  bool ExecuteBundledChunk(Plugin& plugin, const std::string& chunk_name,
                           const std::string& source);
  void UnloadPlugin(const std::string& id);

  Workbench& workbench_;
  UiHost& ui_;
  std::unordered_map<std::string, std::unique_ptr<Plugin>> plugins_;
  std::vector<Plugin*> loaded_order_;
  std::uint64_t lua_calls_ = 0;
  double lua_time_ms_ = 0.0;
};
