#pragma once

#include <SDL3/SDL.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/Types.h>

#include <functional>
#include <memory>
#include <string>

#include "ui/sdl_file_interface.h"

class SystemInterface_SDL;
class RenderInterface_GL3;
class TextInputMethodEditor_SDL;

// RmlUi lifecycle: GL3 render interface, SDL system interface, file interface,
// fonts, one context, event feeding, synthetic mouse for stylus/touch and
// update/render frame entry points.
class UiHost {
 public:
  // Called for pointer events before/after RmlUi sees them (px = framebuffer
  // pixel coordinates, matching RmlUi context coordinates).
  using PointerHook = std::function<void(Uint32 sdl_type, float px, float py)>;

  UiHost(SDL_Window* window, int pixel_width, int pixel_height);
  ~UiHost();
  UiHost(const UiHost&) = delete;
  UiHost& operator=(const UiHost&) = delete;

  bool ok() const { return context_ != nullptr; }
  Rml::Context& context() { return *context_; }
  SDL_Window* window() const { return window_; }
  int render_width() const { return width_px_; }
  int render_height() const { return height_px_; }
  float dp_scale() const;
  float pixel_density() const;

  SdlFileInterface& files() { return file_interface_; }
  const SdlFileInterface& files() const { return file_interface_; }

  // Feeds an SDL event to RmlUi. Returns true if the event is still
  // propagating (not consumed by UI), false if UI/workbench handled it.
  bool ProcessEvent(SDL_Event& event);
  // Synthetic mouse in window logical coordinates, used for stylus samples and
  // hover sync before presses. Returns true when not interacting with UI.
  bool SendSyntheticMouse(float window_x, float window_y, Uint32 sdl_type);

  void OnPixelSizeChanged(int pixel_width, int pixel_height);
  void SetDarkTheme(bool dark);
  void SetPointerTheme(bool mouse_pointer);
  void SetPointerHook(PointerHook hook) { pointer_hook_ = std::move(hook); }
  void Update();
  // Renders RmlUi directly onto the current framebuffer (classic path).
  void Render();
  // Renders RmlUi into the cached offscreen UI layer (premultiplied alpha).
  // Returns false when the layer is unavailable; the caller then draws the UI
  // with Render() after the canvas instead.
  bool RenderToLayer();
  // Blits the cached UI layer over the current framebuffer into the pixel rect
  // (GL bottom-left origin). Returns false when there is no valid layer.
  bool CompositeLayer(int x, int y, int width, int height);
  // Seconds until RmlUi wants Update()/Render() again for animations,
  // transitions, smooth scrolling or blinking cursors. Infinity means "wait
  // for input". Only meaningful after Update().
  double NextUpdateDelay() const;
  Rml::Element* root_element();

 private:
  SDL_Window* window_ = nullptr;
  int width_px_ = 0;
  int height_px_ = 0;

  std::unique_ptr<SystemInterface_SDL> system_;
  std::unique_ptr<RenderInterface_GL3> render_;
  std::unique_ptr<TextInputMethodEditor_SDL> ime_;
  SdlFileInterface file_interface_;
  Rml::Context* context_ = nullptr;
  bool rml_initialised_ = false;
  bool rmlgl_initialised_ = false;
  bool dark_ = false;
  bool pointer_ = true;
  PointerHook pointer_hook_;
};
