#include "ui/sdl_file_interface.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_iostream.h>
#include <RmlUi/Core/Log.h>

#include <algorithm>
#include <cstdio>
#include <vector>

namespace {

std::string NormalizeSlashes(std::string path) {
  std::replace(path.begin(), path.end(), '\\', '/');
  return path;
}

}  // namespace

SdlFileInterface::SdlFileInterface() {
#ifndef __ANDROID__
  const char* base = SDL_GetBasePath();
  if (base != nullptr) {
    asset_root_ = NormalizeSlashes(base);
    if (!asset_root_.empty() && asset_root_.back() != '/') asset_root_ += '/';
    asset_root_ += "assets/";
  } else {
    asset_root_ = "assets/";
  }
#endif
}

bool SdlFileInterface::IsAbsolutePath(const std::string& path) {
  if (path.empty()) return false;
  if (path[0] == '/' || path[0] == '\\') return true;
  if (path.size() >= 3 && ((path[0] >= 'A' && path[0] <= 'Z') ||
                           (path[0] >= 'a' && path[0] <= 'z')) &&
      path[1] == ':' && (path[2] == '/' || path[2] == '\\')) {
    return true;
  }
  return false;
}

std::string SdlFileInterface::AssetPath(const std::string& path) const {
#ifdef __ANDROID__
  return path;
#else
  if (path.empty() || IsAbsolutePath(path) || asset_root_.empty()) return path;
  std::string relative = path;
  while (relative.rfind("./", 0) == 0) relative.erase(0, 2);
  return asset_root_ + NormalizeSlashes(relative);
#endif
}

Rml::FileHandle SdlFileInterface::Open(const Rml::String& path) {
  const std::string resolved = AssetPath(path);
  SDL_IOStream* io = SDL_IOFromFile(resolved.c_str(), "rb");
  if (io == nullptr && resolved != path) {
    // Fall back to the raw path (e.g. a cwd-relative dev asset path).
    io = SDL_IOFromFile(path.c_str(), "rb");
  }
  if (io == nullptr) {
    Rml::Log::Message(Rml::Log::LT_WARNING, "SdlFileInterface: could not open %s: %s",
                      resolved.c_str(), SDL_GetError());
    return 0;
  }
  return reinterpret_cast<Rml::FileHandle>(io);
}

void SdlFileInterface::Close(Rml::FileHandle file) {
  if (file != 0) {
    SDL_CloseIO(reinterpret_cast<SDL_IOStream*>(file));
  }
}

size_t SdlFileInterface::Read(void* buffer, size_t size, Rml::FileHandle file) {
  if (file == 0) return 0;
  return SDL_ReadIO(reinterpret_cast<SDL_IOStream*>(file), buffer, size);
}

bool SdlFileInterface::Seek(Rml::FileHandle file, long offset, int origin) {
  if (file == 0) return false;
  SDL_IOWhence whence = SDL_IO_SEEK_SET;
  if (origin == SEEK_CUR) {
    whence = SDL_IO_SEEK_CUR;
  } else if (origin == SEEK_END) {
    whence = SDL_IO_SEEK_END;
  }
  return SDL_SeekIO(reinterpret_cast<SDL_IOStream*>(file),
                    static_cast<Sint64>(offset), whence) >= 0;
}

size_t SdlFileInterface::Tell(Rml::FileHandle file) {
  if (file == 0) return 0;
  const Sint64 pos = SDL_TellIO(reinterpret_cast<SDL_IOStream*>(file));
  return pos > 0 ? static_cast<size_t>(pos) : 0;
}

size_t SdlFileInterface::Length(Rml::FileHandle file) {
  if (file == 0) return 0;
  SDL_IOStream* io = reinterpret_cast<SDL_IOStream*>(file);
  const Sint64 saved = SDL_TellIO(io);
  if (SDL_SeekIO(io, 0, SDL_IO_SEEK_END) < 0) return 0;
  const Sint64 end = SDL_TellIO(io);
  SDL_SeekIO(io, saved >= 0 ? saved : 0, SDL_IO_SEEK_SET);
  return end > 0 ? static_cast<size_t>(end) : 0;
}

bool SdlFileInterface::ReadTextFile(const std::string& path,
                                    std::string& out) const {
  const std::string resolved = AssetPath(path);
  SDL_IOStream* io = SDL_IOFromFile(resolved.c_str(), "rb");
  if (io == nullptr && resolved != path) {
    io = SDL_IOFromFile(path.c_str(), "rb");
  }
  if (io == nullptr) return false;
  const Sint64 size = SDL_GetIOSize(io);
  if (size < 0) {
    SDL_CloseIO(io);
    return false;
  }
  out.resize(static_cast<size_t>(size));
  size_t total = 0;
  while (total < out.size()) {
    const size_t got =
        SDL_ReadIO(io, out.data() + total, out.size() - total);
    if (got == 0) break;
    total += got;
  }
  SDL_CloseIO(io);
  out.resize(total);
  return total == static_cast<size_t>(size);
}
