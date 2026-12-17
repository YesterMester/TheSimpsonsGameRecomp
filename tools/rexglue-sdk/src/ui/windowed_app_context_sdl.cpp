#include <rex/ui/windowed_app_context_sdl.h>

#include <rex/ui/window_sdl.h>

namespace rex::ui {

SDLWindowedAppContext::SDLWindowedAppContext()
    : wake_event_(SDL_RegisterEvents(1)) {}

void SDLWindowedAppContext::NotifyUILoopOfPendingFunctions() {
  if (wake_event_ == 0) {
    return;
  }
  SDL_Event event{};
  event.type = wake_event_;
  SDL_PushEvent(&event);
}

void SDLWindowedAppContext::PlatformQuitFromUIThread() {
  NotifyUILoopOfPendingFunctions();
}

void SDLWindowedAppContext::RequestPaint() {
  NotifyUILoopOfPendingFunctions();
}

void SDLWindowedAppContext::RunMainLoop() {
  while (!HasQuitFromUIThread()) {
    SDL_Event event;
    if (SDL_WaitEventTimeout(&event, 16)) {
      do {
        if (event.type == SDL_EVENT_QUIT) {
          if (window_) {
            window_->RequestClose();
          }
          QuitFromUIThread();
          break;
        }
        if (window_) {
          window_->HandleEvent(event);
        }
      } while (!HasQuitFromUIThread() && SDL_PollEvent(&event));
    }
    ExecutePendingFunctionsFromUIThread();
    if (window_ && !HasQuitFromUIThread()) {
      window_->Paint();
    }
  }
  QuitFromUIThread();
}

}  // namespace rex::ui
