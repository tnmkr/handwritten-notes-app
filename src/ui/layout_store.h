#pragma once

#include <filesystem>
#include <string>
#include <unordered_map>

#include "ui/presenter.h"

// User-owned placement, persisted as layout.json. Presets only fill defaults
// for panels that are missing from a loaded layout.
struct WorkspaceLayout {
  int version = 1;
  std::string screen = "editor";
  std::unordered_map<std::string, PanelIntent> panels;  // panel id -> intent
  std::unordered_map<std::string, std::string>
      provider;  // panel id -> plugin id
};

// <SDL_GetPrefPath("handwritten-notes", "notes")>/layout.json
std::filesystem::path DefaultLayoutPath();

std::string SerializeLayout(const WorkspaceLayout& layout);
// Parses and validates; clamps values, drops unknown keys/entries. On parse or
// validation failure returns false and leaves `out` untouched.
bool ParseLayout(const std::string& json_text, WorkspaceLayout& out,
                 std::string* error = nullptr);

bool LoadLayoutFile(const std::filesystem::path& path, WorkspaceLayout& out,
                    std::string* error = nullptr);
// Writes atomically (temp file + rename) where supported.
bool SaveLayoutFile(const std::filesystem::path& path,
                    const WorkspaceLayout& layout,
                    std::string* error = nullptr);
