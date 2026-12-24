#include <rex/ui/window_sdl.h>

#include <algorithm>
#include <cmath>

#include <rex/cvar.h>
#include <rex/graphics/video_mode_util.h>
#include <rex/logging.h>
#include <rex/ui/surface_mac.h>
#include <rex/ui/windowed_app_context_sdl.h>

REXCVAR_DECLARE(int32_t, window_width);
REXCVAR_DECLARE(int32_t, window_height);
REXCVAR_DECLARE(int32_t, video_mode_width);
REXCVAR_DECLARE(int32_t, video_mode_height);

namespace rex::ui {

namespace {

uint32_t ResolveWindowWidth(uint32_t requested_width) {
  if (REXCVAR_GET(window_width) > 0) {
    return uint32_t(REXCVAR_GET(window_width));
  }
  if (!rex::cvar::HasNonDefaultValue("window_width")) {
    if (rex::cvar::HasNonDefaultValue("video_mode_width") && REXCVAR_GET(video_mode_width) > 0) {
      return uint32_t(std::clamp(REXCVAR_GET(video_mode_width), 1, 8192));
    }
    int32_t preset_width = 0;
    int32_t preset_height = 0;
    if (rex::graphics::video_mode_util::TryGetResolutionPresetFromCVar(preset_width,
                                                                       preset_height)) {
      return uint32_t(std::clamp(preset_width, 1, 8192));
    }
  }
  return requested_width;
}

uint32_t ResolveWindowHeight(uint32_t requested_height) {
  if (REXCVAR_GET(window_height) > 0) {
    return uint32_t(REXCVAR_GET(window_height));
  }
  if (!rex::cvar::HasNonDefaultValue("window_height")) {
    if (rex::cvar::HasNonDefaultValue("video_mode_height") && REXCVAR_GET(video_mode_height) > 0) {
      return uint32_t(std::clamp(REXCVAR_GET(video_mode_height), 1, 8192));
    }
    int32_t preset_width = 0;
    int32_t preset_height = 0;
    if (rex::graphics::video_mode_util::TryGetResolutionPresetFromCVar(preset_width,
                                                                       preset_height)) {
      return uint32_t(std::clamp(preset_height, 1, 8192));
    }
  }
  return requested_height;
}

VirtualKey TranslateSdlScancode(SDL_Scancode scancode) {
  if (scancode >= SDL_SCANCODE_A && scancode <= SDL_SCANCODE_Z) {
    return static_cast<VirtualKey>(uint16_t(VirtualKey::kA) + (scancode - SDL_SCANCODE_A));
  }
  if (scancode >= SDL_SCANCODE_1 && scancode <= SDL_SCANCODE_9) {
    return static_cast<VirtualKey>(uint16_t(VirtualKey::k1) + (scancode - SDL_SCANCODE_1));
  }
  if (scancode == SDL_SCANCODE_0) {
    return VirtualKey::k0;
  }
  if (scancode >= SDL_SCANCODE_F1 && scancode <= SDL_SCANCODE_F12) {
    return static_cast<VirtualKey>(uint16_t(VirtualKey::kF1) + (scancode - SDL_SCANCODE_F1));
  }
  switch (scancode) {
    case SDL_SCANCODE_RETURN:
    case SDL_SCANCODE_KP_ENTER:
      return VirtualKey::kReturn;
    case SDL_SCANCODE_ESCAPE:
      return VirtualKey::kEscape;
    case SDL_SCANCODE_BACKSPACE:
      return VirtualKey::kBack;
    case SDL_SCANCODE_TAB:
      return VirtualKey::kTab;
    case SDL_SCANCODE_SPACE:
      return VirtualKey::kSpace;
    case SDL_SCANCODE_MINUS:
      return VirtualKey::kOemMinus;
    case SDL_SCANCODE_EQUALS:
      return VirtualKey::kOemPlus;
    case SDL_SCANCODE_LEFTBRACKET:
      return VirtualKey::kOem4;
    case SDL_SCANCODE_RIGHTBRACKET:
      return VirtualKey::kOem6;
    case SDL_SCANCODE_BACKSLASH:
      return VirtualKey::kOem5;
    case SDL_SCANCODE_SEMICOLON:
      return VirtualKey::kOem1;
    case SDL_SCANCODE_APOSTROPHE:
      return VirtualKey::kOem7;
    case SDL_SCANCODE_GRAVE:
      return VirtualKey::kOem3;
    case SDL_SCANCODE_COMMA:
      return VirtualKey::kOemComma;
    case SDL_SCANCODE_PERIOD:
      return VirtualKey::kOemPeriod;
    case SDL_SCANCODE_SLASH:
      return VirtualKey::kOem2;
    case SDL_SCANCODE_CAPSLOCK:
      return VirtualKey::kCapital;
    case SDL_SCANCODE_INSERT:
      return VirtualKey::kInsert;
    case SDL_SCANCODE_HOME:
      return VirtualKey::kHome;
    case SDL_SCANCODE_PAGEUP:
      return VirtualKey::kPrior;
    case SDL_SCANCODE_DELETE:
      return VirtualKey::kDelete;
    case SDL_SCANCODE_END:
      return VirtualKey::kEnd;
    case SDL_SCANCODE_PAGEDOWN:
      return VirtualKey::kNext;
    case SDL_SCANCODE_RIGHT:
      return VirtualKey::kRight;
    case SDL_SCANCODE_LEFT:
      return VirtualKey::kLeft;
    case SDL_SCANCODE_DOWN:
      return VirtualKey::kDown;
    case SDL_SCANCODE_UP:
      return VirtualKey::kUp;
    case SDL_SCANCODE_LCTRL:
      return VirtualKey::kLControl;
    case SDL_SCANCODE_RCTRL:
      return VirtualKey::kRControl;
    case SDL_SCANCODE_LSHIFT:
      return VirtualKey::kLShift;
    case SDL_SCANCODE_RSHIFT:
      return VirtualKey::kRShift;
    case SDL_SCANCODE_LALT:
      return VirtualKey::kLMenu;
    case SDL_SCANCODE_RALT:
      return VirtualKey::kRMenu;
    case SDL_SCANCODE_LGUI:
      return VirtualKey::kLWin;
    case SDL_SCANCODE_RGUI:
      return VirtualKey::kRWin;
    case SDL_SCANCODE_KP_0:
      return VirtualKey::kNumpad0;
    case SDL_SCANCODE_KP_1:
      return VirtualKey::kNumpad1;
    case SDL_SCANCODE_KP_2:
      return VirtualKey::kNumpad2;
    case SDL_SCANCODE_KP_3:
      return VirtualKey::kNumpad3;
    case SDL_SCANCODE_KP_4:
      return VirtualKey::kNumpad4;
    case SDL_SCANCODE_KP_5:
      return VirtualKey::kNumpad5;
    case SDL_SCANCODE_KP_6:
      return VirtualKey::kNumpad6;
    case SDL_SCANCODE_KP_7:
      return VirtualKey::kNumpad7;
    case SDL_SCANCODE_KP_8:
      return VirtualKey::kNumpad8;
    case SDL_SCANCODE_KP_9:
      return VirtualKey::kNumpad9;
    case SDL_SCANCODE_KP_DIVIDE:
      return VirtualKey::kDivide;
    case SDL_SCANCODE_KP_MULTIPLY:
      return VirtualKey::kMultiply;
    case SDL_SCANCODE_KP_MINUS:
      return VirtualKey::kSubtract;
    case SDL_SCANCODE_KP_PLUS:
      return VirtualKey::kAdd;
    case SDL_SCANCODE_KP_PERIOD:
      return VirtualKey::kDecimal;
    default:
      return VirtualKey::kNone;
  }
}

MouseEvent::Button TranslateSdlMouseButton(uint8_t button) {
  switch (button) {
    case SDL_BUTTON_LEFT:
      return MouseEvent::Button::kLeft;
    case SDL_BUTTON_RIGHT:
      return MouseEvent::Button::kRight;
    case SDL_BUTTON_MIDDLE:
      return MouseEvent::Button::kMiddle;
    case SDL_BUTTON_X1:
      return MouseEvent::Button::kX1;
    case SDL_BUTTON_X2:
      return MouseEvent::Button::kX2;
    default:
      return MouseEvent::Button::kNone;
  }
}

}  // namespace

std::unique_ptr<Window> Window::Create(WindowedAppContext& app_context,
                                       const std::string_view title, uint32_t width,
                                       uint32_t height) {
  return std::make_unique<SDLWindow>(app_context, title, width, height);
}

std::unique_ptr<MenuItem> MenuItem::Create(Type type, const std::string& text,
                                           const std::string& hotkey,
                                           std::function<void()> callback) {
  return std::unique_ptr<MenuItem>(new MenuItem(type, text, hotkey, std::move(callback)));
}

SDLWindow::~SDLWindow() {
  EnterDestructor();
  static_cast<SDLWindowedAppContext&>(app_context()).SetWindow(nullptr);
  if (metal_view_) {
    SDL_Metal_DestroyView(metal_view_);
    metal_view_ = nullptr;
  }
  if (sdl_window_) {
    SDL_DestroyWindow(sdl_window_);
    sdl_window_ = nullptr;
  }
}

bool SDLWindow::OpenImpl() {
  SDL_WindowFlags flags =
      SDL_WINDOW_METAL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
  if (IsFullscreen()) {
    flags |= SDL_WINDOW_FULLSCREEN;
  }
  int w = std::max(320, int(ResolveWindowWidth(GetDesiredLogicalWidth())));
  int h = std::max(240, int(ResolveWindowHeight(GetDesiredLogicalHeight())));
  if (!IsFullscreen()) {
    SDL_DisplayID display = SDL_GetPrimaryDisplay();
    SDL_Rect usable{};
    if (display && SDL_GetDisplayUsableBounds(display, &usable) && usable.w > 0 && usable.h > 0) {
      if (w > usable.w || h > usable.h) {
        double scale = std::min(double(usable.w) / double(w), double(usable.h) / double(h));
        w = std::max(320, int(std::floor(double(w) * scale)));
        h = std::max(240, int(std::floor(double(h) * scale)));
      }
    }
  }
  sdl_window_ = SDL_CreateWindow(GetTitle().c_str(), w, h, flags);
  if (!sdl_window_) {
    REXLOG_ERROR("macOS SDLWindow: failed to create window: {}", SDL_GetError());
    return false;
  }
  metal_view_ = SDL_Metal_CreateView(sdl_window_);
  if (!metal_view_) {
    REXLOG_ERROR("macOS SDLWindow: failed to create Metal view: {}", SDL_GetError());
    SDL_DestroyWindow(sdl_window_);
    sdl_window_ = nullptr;
    return false;
  }

  static_cast<SDLWindowedAppContext&>(app_context()).SetWindow(this);
  WindowDestructionReceiver receiver(this);
  UpdateSize(receiver);
  if (receiver.IsWindowDestroyedOrClosed()) {
    return true;
  }
  OnFocusUpdate(true, receiver);
  UpdateCursorState();
  return true;
}

void SDLWindow::RequestCloseImpl() {
  if (sdl_window_) {
    SDL_HideWindow(sdl_window_);
  }
  WindowDestructionReceiver receiver(this);
  OnBeforeClose(receiver);
  if (receiver.IsWindowDestroyed()) {
    return;
  }
  if (metal_view_) {
    SDL_Metal_DestroyView(metal_view_);
    metal_view_ = nullptr;
  }
  if (sdl_window_) {
    SDL_DestroyWindow(sdl_window_);
    sdl_window_ = nullptr;
  }
  OnAfterClose();
}

void SDLWindow::ApplyNewTitle() {
  if (sdl_window_) {
    SDL_SetWindowTitle(sdl_window_, GetTitle().c_str());
  }
}

void SDLWindow::ApplyNewFullscreen() {
  if (sdl_window_) {
    SDL_SetWindowFullscreen(sdl_window_, IsFullscreen());
  }
}

void SDLWindow::ApplyNewMouseCapture() {
  mouse_captured_ = true;
  UpdateCursorState();
}

void SDLWindow::ApplyNewMouseRelease() {
  mouse_captured_ = false;
  UpdateCursorState();
}

void SDLWindow::ApplyNewCursorVisibility(CursorVisibility /*old_cursor_visibility*/) {
  UpdateCursorState();
}

void SDLWindow::FocusImpl() {
  if (sdl_window_) {
    SDL_RaiseWindow(sdl_window_);
  }
}

uint32_t SDLWindow::GetLatestDpiImpl() const {
  if (!sdl_window_) {
    return GetMediumDpi();
  }
  float scale = SDL_GetWindowDisplayScale(sdl_window_);
  if (scale <= 0.0f) {
    return GetMediumDpi();
  }
  return static_cast<uint32_t>(std::lround(scale * GetMediumDpi()));
}

void SDLWindow::UpdateCursorState() {
  if (!sdl_window_) {
    return;
  }
  SDL_SetWindowRelativeMouseMode(sdl_window_, mouse_captured_);
  if (mouse_captured_ || GetCursorVisibility() == CursorVisibility::kHidden) {
    SDL_HideCursor();
  } else {
    SDL_ShowCursor();
  }
}

void SDLWindow::UpdateSize(WindowDestructionReceiver& receiver) {
  if (!sdl_window_) {
    return;
  }
  int pw = 0, ph = 0;
  SDL_GetWindowSizeInPixels(sdl_window_, &pw, &ph);
  if (pw > 0 && ph > 0) {
    OnActualSizeUpdate(static_cast<uint32_t>(pw), static_cast<uint32_t>(ph), receiver);
  }
}

std::unique_ptr<Surface> SDLWindow::CreateSurfaceImpl(Surface::TypeFlags allowed_types) {
  if (!(allowed_types & Surface::kTypeFlag_MacMetalLayer) || !sdl_window_ || !metal_view_) {
    return nullptr;
  }
  void* layer = SDL_Metal_GetLayer(metal_view_);
  if (!layer) {
    return nullptr;
  }
  return std::make_unique<MacMetalLayerSurface>(sdl_window_, layer);
}

void SDLWindow::RequestPaintImpl() {
  static_cast<SDLWindowedAppContext&>(app_context()).RequestPaint();
}

void SDLWindow::HandleEvent(const SDL_Event& event) {
  WindowDestructionReceiver receiver(this);
  switch (event.type) {
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
      RequestClose();
      break;
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
      UpdateSize(receiver);
      if (!receiver.IsWindowDestroyedOrClosed()) {
        RequestPaint();
      }
      break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
      OnFocusUpdate(true, receiver);
      break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
      OnFocusUpdate(false, receiver);
      break;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: {
      VirtualKey vk = TranslateSdlScancode(event.key.scancode);
      if (vk == VirtualKey::kNone) {
        break;
      }
      SDL_Keymod mod = event.key.mod;
      KeyEvent ke(this, vk, event.key.repeat ? 1 : 0, event.key.repeat != 0,
                  (mod & SDL_KMOD_SHIFT) != 0, (mod & SDL_KMOD_CTRL) != 0,
                  (mod & SDL_KMOD_ALT) != 0, (mod & SDL_KMOD_GUI) != 0);
      if (event.type == SDL_EVENT_KEY_DOWN) {
        OnKeyDown(ke, receiver);
      } else {
        OnKeyUp(ke, receiver);
      }
      break;
    }
    case SDL_EVENT_MOUSE_MOTION: {
      float scale = sdl_window_ ? SDL_GetWindowPixelDensity(sdl_window_) : 1.0f;
      if (mouse_captured_) {
        MouseEvent me(this, MouseEvent::Button::kNone,
                      static_cast<int32_t>(std::lround(event.motion.xrel * scale)),
                      static_cast<int32_t>(std::lround(event.motion.yrel * scale)));
        OnMouseRelativeMove(me, receiver);
      } else {
        MouseEvent me(this, MouseEvent::Button::kNone,
                      static_cast<int32_t>(std::lround(event.motion.x * scale)),
                      static_cast<int32_t>(std::lround(event.motion.y * scale)));
        OnMouseMove(me, receiver);
      }
      break;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
      MouseEvent::Button btn = TranslateSdlMouseButton(event.button.button);
      if (btn == MouseEvent::Button::kNone) {
        break;
      }
      float scale = sdl_window_ ? SDL_GetWindowPixelDensity(sdl_window_) : 1.0f;
      MouseEvent me(this, btn, static_cast<int32_t>(std::lround(event.button.x * scale)),
                    static_cast<int32_t>(std::lround(event.button.y * scale)));
      if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        OnMouseDown(me, receiver);
      } else {
        OnMouseUp(me, receiver);
      }
      break;
    }
    case SDL_EVENT_MOUSE_WHEEL: {
      float scale = sdl_window_ ? SDL_GetWindowPixelDensity(sdl_window_) : 1.0f;
      MouseEvent me(this, MouseEvent::Button::kNone,
                    static_cast<int32_t>(std::lround(event.wheel.mouse_x * scale)),
                    static_cast<int32_t>(std::lround(event.wheel.mouse_y * scale)),
                    static_cast<int32_t>(std::lround(event.wheel.x * MouseEvent::kScrollPerDetent)),
                    static_cast<int32_t>(std::lround(event.wheel.y * MouseEvent::kScrollPerDetent)));
      OnMouseWheel(me, receiver);
      break;
    }
    default:
      break;
  }
}

}  // namespace rex::ui
