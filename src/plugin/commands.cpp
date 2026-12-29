#include "plugin/commands.h"

#include <SDL3/SDL_log.h>

#include <algorithm>
#include <exception>

bool CommandRegistry::Register(Command command) {
  if (command.id.empty() || !command.run) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[commands] refusing to register empty command id or handler");
    return false;
  }
  if (Find(command.id) != nullptr) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[commands] duplicate command id '%s' from plugin '%s'",
                 command.id.c_str(), command.plugin_id.c_str());
    return false;
  }
  commands_.push_back(std::move(command));
  return true;
}

int CommandRegistry::UnregisterPlugin(const std::string& plugin_id) {
  const auto before = commands_.size();
  std::erase_if(commands_,
                [&](const Command& c) { return c.plugin_id == plugin_id; });
  return static_cast<int>(before - commands_.size());
}

bool CommandRegistry::Run(const std::string& id) {
  const Command* command = Find(id);
  if (command == nullptr) {
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[commands] unknown command '%s'",
                id.c_str());
    return false;
  }
  try {
    command->run();
    return true;
  } catch (const std::exception& ex) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[commands] command '%s' threw: %s", id.c_str(), ex.what());
    return false;
  } catch (...) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[commands] command '%s' threw an unknown exception",
                 id.c_str());
    return false;
  }
}

const CommandRegistry::Command* CommandRegistry::Find(
    const std::string& id) const {
  for (const Command& c : commands_) {
    if (c.id == id) return &c;
  }
  return nullptr;
}
