#include "ui/ui_host.h"

#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Log.h>
#include <SDL3/SDL_log.h>

#include <algorithm>
#include <limits>

#include "ui/rmlui/RmlUi_Platform_SDL.h"
#include "ui/rmlui/RmlUi_Renderer_GL3.h"

namespace {

constexpr float kMinDpScale = 0.25f;

float SafeDisplayScale(SDL_Window* window) {
  const float scale = SDL_GetWindowDisplayScale(window);
  return scale > 0.0f ? std::max(scale, kMinDpScale) : 1.0f;
}

float SafePixelDensity(SDL_Window* window) {
  const float density = SDL_GetWindowPixelDensity(window);
  return density > 0.0f ? density : 1.0f;
}

}  // namespace

UiHost::UiHost(SDL_Window* window, int pixel_width, int pixel_height)
    : window_(window),
      width_px_(std::max(0, pixel_width)),
      height_px_(std::max(0, pixel_height)) {
  Rml::String gl_message;
  rmlgl_initialised_ = RmlGL3::Initialize(&gl_message);
  if (!rmlgl_initialised_) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "RmlGL3::Initialize failed: %s",
                 gl_message.c_str());
    return;
  }

  system_ = std::make_unique<SystemInterface_SDL>(window_);
  render_ = std::make_unique<RenderInterface_GL3>();
  if (!*render_) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "RmlUi GL3 render interface could not be created");
    return;
  }
  ime_ = std::make_unique<TextInputMethodEditor_SDL>();

  Rml::SetSystemInterface(system_.get());
  Rml::SetRenderInterface(render_.get());
  Rml::SetFileInterface(&file_interface_);
  Rml::SetTextInputHandler(ime_.get());

  if (!Rml::Initialise()) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Rml::Initialise failed");
    return;
  }
  rml_initialised_ = true;

  context_ = Rml::CreateContext(
      "main", Rml::Vector2i(std::max(1, width_px_), std::max(1, height_px_)));
  if (context_ == nullptr) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Rml::CreateContext failed");
    return;
  }

  render_->SetViewport(std::max(1, width_px_), std::max(1, height_px_));
  context_->SetDensityIndependentPixelRatio(SafeDisplayScale(window_));
  context_->SetDefaultScrollBehavior(Rml::ScrollBehavior::Smooth, 60.0f);

  if (!Rml::LoadFontFace("fonts/LatoLatin-Regular.ttf")) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "Failed to load LatoLatin-Regular");
  }
  if (!Rml::LoadFontFace("fonts/LatoLatin-Bold.ttf")) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to load LatoLatin-Bold");
  }

  SetDarkTheme(SDL_GetSystemTheme() == SDL_SYSTEM_THEME_DARK);
  SetPointerTheme(true);
}

UiHost::~UiHost() {
  if (context_ != nullptr) {
    Rml::RemoveContext("main");
    context_ = nullptr;
  }
  if (rml_initialised_) {
    Rml::Shutdown();
    rml_initialised_ = false;
  }
  ime_.reset();
  render_.reset();
  system_.reset();
  if (rmlgl_initialised_) {
    RmlGL3::Shutdown();
    rmlgl_initialised_ = false;
  }
}

float UiHost::dp_scale() const {
  if (context_ == nullptr) return 1.0f;
  const float ratio = context_->GetDensityIndependentPixelRatio();
  return ratio > 0.0f ? ratio : 1.0f;
}

float UiHost::pixel_density() const { return SafePixelDensity(window_); }

Rml::Element* UiHost::root_element() {
  return context_ != nullptr ? context_->GetRootElement() : nullptr;
}

void UiHost::SetDarkTheme(bool dark) {
  dark_ = dark;
  if (context_ != nullptr) context_->ActivateTheme("dark", dark_);
}

void UiHost::SetPointerTheme(bool mouse_pointer) {
  pointer_ = mouse_pointer;
  if (context_ != nullptr) context_->ActivateTheme("pointer", pointer_);
}

void UiHost::OnPixelSizeChanged(int pixel_width, int pixel_height) {
  width_px_ = std::max(0, pixel_width);
  height_px_ = std::max(0, pixel_height);
  if (render_ && *render_) {
    render_->SetViewport(std::max(1, width_px_), std::max(1, height_px_));
  }
  if (context_ != nullptr) {
    context_->SetDimensions(
        Rml::Vector2i(std::max(1, width_px_), std::max(1, height_px_)));
    context_->SetDensityIndependentPixelRatio(SafeDisplayScale(window_));
  }
}

bool UiHost::ProcessEvent(SDL_Event& event) {
  if (context_ == nullptr) return true;

  const float density = SafePixelDensity(window_);
  auto notify_hook = [&](float x, float y) {
    if (pointer_hook_) pointer_hook_(event.type, x * density, y * density);
  };

  switch (event.type) {
    case SDL_EVENT_MOUSE_MOTION:
      notify_hook(event.motion.x, event.motion.y);
      break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
      notify_hook(event.button.x, event.button.y);
      break;
    case SDL_EVENT_MOUSE_BUTTON_UP: {
      // Let RmlUi dispatch mouseup/click before any workbench commit runs.
      const bool propagating =
          RmlSDL::InputEventHandler(context_, window_, event);
      notify_hook(event.button.x, event.button.y);
      return propagating;
    }
    case SDL_EVENT_TEXT_EDITING:
      if (ime_) ime_->HandleEdit(event.edit);
      return true;
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_MOTION:
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_CANCELED:
      // Touch arrives as SDL's synthetic mouse events; ignore raw finger
      // events.
      return true;
    default:
      break;
  }

  return RmlSDL::InputEventHandler(context_, window_, event);
}

bool UiHost::SendSyntheticMouse(float window_x, float window_y,
                                Uint32 sdl_type) {
  if (context_ == nullptr) return true;
  const float density = SafePixelDensity(window_);
  const float px = window_x * density;
  const float py = window_y * density;
  const int mods = RmlSDL::GetKeyModifierState();
  const int button = RmlSDL::ConvertMouseButton(SDL_BUTTON_LEFT);

  if (sdl_type == SDL_EVENT_MOUSE_MOTION) {
    if (pointer_hook_) pointer_hook_(sdl_type, px, py);
    return context_->ProcessMouseMove(static_cast<int>(px),
                                      static_cast<int>(py), mods);
  }
  if (sdl_type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
    if (pointer_hook_) pointer_hook_(sdl_type, px, py);
    return context_->ProcessMouseButtonDown(button, mods);
  }
  if (sdl_type == SDL_EVENT_MOUSE_BUTTON_UP) {
    const bool result = context_->ProcessMouseButtonUp(button, mods);
    if (pointer_hook_) pointer_hook_(sdl_type, px, py);
    return result;
  }
  return true;
}

void UiHost::Update() {
  if (context_ != nullptr) context_->Update();
}

double UiHost::NextUpdateDelay() const {
  if (context_ == nullptr) return std::numeric_limits<double>::infinity();
  return context_->GetNextUpdateDelay();
}

void UiHost::Render() {
  if (context_ == nullptr || !render_) return;
  render_->SetLayerOutput(false);
  render_->BeginFrame();
  context_->Render();
  render_->EndFrame();
}

bool UiHost::RenderToLayer() {
  if (context_ == nullptr || !render_ || !*render_) return false;
  render_->SetLayerOutput(true);
  render_->BeginFrame();
  context_->Render();
  render_->EndFrame();
  if (render_->HasLayer()) return true;
  // Offscreen layer unavailable: leave the direct backbuffer path ready for
  // the caller's fallback Render() after the canvas.
  render_->SetLayerOutput(false);
  return false;
}

bool UiHost::CompositeLayer(int x, int y, int width, int height) {
  if (context_ == nullptr || !render_ || !*render_) return false;
  if (!render_->HasLayer()) return false;
  render_->CompositeLayer(x, y, width, height);
  return true;
}
