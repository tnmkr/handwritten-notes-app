#pragma once

#include <sol/sol.hpp>

#include "plugin/plugin_host.h"

// Binds the global `host` table for one plugin. Function calls are checked
// against that plugin's manifest permissions.
void BindHostApi(sol::state& lua, PluginHost& host, PluginHost::Plugin& plugin);
