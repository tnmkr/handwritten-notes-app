#pragma once

#include <functional>
#include <string>
#include <vector>

// Command registry shared by C++ host commands and Lua plugin commands.
class CommandRegistry {
 public:
  struct Command {
    std::string id;
    std::string title;
    std::string icon;
    std::string plugin_id;
    std::function<void()> run;
  };

  // Returns false (and logs) if the id is empty or already registered.
  bool Register(Command command);
  // Removes every command owned by `plugin_id`; returns how many were removed.
  int UnregisterPlugin(const std::string& plugin_id);
  // Runs a registered command. Returns false if unknown or if the handler
  // throws/reports an error.
  bool Run(const std::string& id);

  const Command* Find(const std::string& id) const;
  const std::vector<Command>& commands() const { return commands_; }

 private:
  std::vector<Command> commands_;
};
