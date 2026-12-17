#pragma once

#include <atomic>
#include <SDL3/SDL.h>
#include <rex/ui/windowed_app_context.h>

namespace rex::ui {

class SDLWindow;

class SDLWindowedAppContext final : public WindowedAppContext {
 public:
  SDLWindowedAppContext();
  ~SDLWindowedAppContext() override = default;

  void SetWindow(SDLWindow* window) { window_ = window; }
  void RequestPaint();
  void RunMainLoop();

  void NotifyUILoopOfPendingFunctions() override;
  void PlatformQuitFromUIThread() override;

 private:
  uint32_t wake_event_ = 0;
  std::atomic<bool> paint_requested_{false};
  SDLWindow* window_ = nullptr;
};

}  // namespace rex::ui
