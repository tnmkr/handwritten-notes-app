#pragma once

#include <RmlUi/Core/FileInterface.h>

#include <string>

// Rml::FileInterface over SDL_IOFromFile. Relative paths are resolved against
// the executable's assets/ directory on desktop; on Android they are passed
// straight to SDL, which reads APK assets as a fallback. Absolute paths (dev
// plugin directories) are opened directly.
class SdlFileInterface final : public Rml::FileInterface {
 public:
  SdlFileInterface();

  Rml::FileHandle Open(const Rml::String& path) override;
  void Close(Rml::FileHandle file) override;
  size_t Read(void* buffer, size_t size, Rml::FileHandle file) override;
  bool Seek(Rml::FileHandle file, long offset, int origin) override;
  size_t Tell(Rml::FileHandle file) override;
  size_t Length(Rml::FileHandle file) override;

  // Resolves an asset-relative path (e.g. "core/ui/pen_panel.rml") to the path
  // handed to SDL. Absolute paths are returned unchanged.
  std::string AssetPath(const std::string& path) const;
  // Reads a whole text file through the same resolution rules.
  bool ReadTextFile(const std::string& path, std::string& out) const;

  const std::string& asset_root() const { return asset_root_; }
  static bool IsAbsolutePath(const std::string& path);

 private:
  std::string asset_root_;  // desktop: "<exe dir>/assets/"; Android: empty
};
