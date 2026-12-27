#pragma once

#include <SDL3/SDL.h>
#include <SDL3/SDL_metal.h>
#include <rex/ui/window.h>

namespace rex::ui {

class SDLWindow final : public Window {
 public:
  SDLWindow(WindowedAppContext& context, std::string_view title, uint32_t width, uint32_t height)
      : Window(context, title, width, height) {}
  ~SDLWindow() override;

  bool ReportsRelativeMouseMotion() const override { return true; }
  void HandleEvent(const SDL_Event& event);
  void Paint() { OnPaint(); }

 protected:
  bool OpenImpl() override;
  void RequestCloseImpl() override;
  void ApplyNewTitle() override;
  void ApplyNewFullscreen() override;
  void ApplyNewMouseCapture() override;
  void ApplyNewMouseRelease() override;
  void ApplyNewCursorVisibility(CursorVisibility old_cursor_visibility) override;
  void FocusImpl() override;
  uint32_t GetLatestDpiImpl() const override;
  std::unique_ptr<Surface> CreateSurfaceImpl(Surface::TypeFlags allowed_types) override;
  void RequestPaintImpl() override;

 private:
  void UpdateSize(WindowDestructionReceiver& receiver);
  void UpdateCursorState();

  SDL_Window* sdl_window_ = nullptr;
  SDL_MetalView metal_view_ = nullptr;
  bool mouse_captured_ = false;
};

}  // namespace rex::ui
