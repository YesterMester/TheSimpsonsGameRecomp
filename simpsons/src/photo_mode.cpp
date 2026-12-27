// Photo mode extras: photos at the render resolution and filters.
//
// A photo is the picture the game last presented (the guest output, at the
// render resolution: 2560x1440 at 2x), saved as a PNG in the user data
// folder's "photos". F10 (bind_photo_capture) takes one at any time, D-pad
// down in the photo mode. A notice on screen is cleared first and the picture
// taken a few frames later, so no notice is in the photo.
//
// The filters (photo_filter: the one the photo mode starts with) are drawn by
// the swap's post-processing (rex/graphics/screen_filter.h) only while the
// photo mode is on, and so are in its photos. D-pad left and right, or F11
// (bind_photo_filter), change the filter until the game is closed.

#include "photo_mode.h"

#include "game_ui.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <fmt/format.h>

#include <SDL3/SDL_surface.h>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/graphics/graphics_system.h>
#include <rex/graphics/screen_filter.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/ui/keybinds.h>
#include <rex/ui/presenter.h>

REXCVAR_DEFINE_STRING(photo_filter, "none", "Camera",
                      "Filter of the photo mode: none, bw (black and white), sepia, vintage, noir, "
                      "vivid or comic")
    .allowed({"none", "bw", "sepia", "vintage", "noir", "vivid", "comic"});

namespace photo_mode {
namespace {

namespace fs = std::filesystem;

// In the order of rex::graphics::ScreenFilter.
constexpr std::array<const char*, 7> kFilterNames = {"none",  "bw",    "sepia", "vintage",
                                                     "noir",  "vivid", "comic"};
constexpr std::array<const char*, 7> kFilterLabels = {
    "No filter", "Black and white", "Sepia", "Vintage", "Noir", "Vivid", "Comic"};
static_assert(kFilterNames.size() == size_t(rex::graphics::ScreenFilter::kCount));

constexpr uint16_t kPadDown = 0x0002, kPadLeft = 0x0004, kPadRight = 0x0008;

rex::Runtime* g_runtime = nullptr;
// Filter changes asked for by the key (UI thread), applied by Tick.
std::atomic<int> g_filter_steps{0};
std::mutex g_photo_mutex;
std::thread g_photo_thread;
std::atomic<bool> g_photo_busy{false};

uint32_t FilterIndex(const std::string& name) {
  for (uint32_t i = 0; i < kFilterNames.size(); ++i) {
    if (name == kFilterNames[i]) {
      return i;
    }
  }
  return 0;
}

// "Simpsons 2026-11-16 14-30-05.png", or with " (2)" and up if taken.
fs::path PhotoPath(const fs::path& folder) {
  const std::time_t now = std::time(nullptr);
  std::tm local{};
#if defined(_WIN32)
  localtime_s(&local, &now);
#else
  localtime_r(&now, &local);
#endif
  char stamp[32];
  std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H-%M-%S", &local);
  fs::path path = folder / fmt::format("Simpsons {}.png", stamp);
  std::error_code error;
  for (int i = 2; fs::exists(path, error) && i < 100; ++i) {
    path = folder / fmt::format("Simpsons {} ({}).png", stamp, i);
  }
  return path;
}

void SavePhoto() {
  // Clear a notice, then let a few frames be shown without it (30 a second
  // while the photo mode pauses the game).
  game_ui::Notify("");
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  auto* graphics = dynamic_cast<rex::graphics::GraphicsSystem*>(g_runtime->graphics_system());
  rex::ui::RawImage image;
  if (!graphics || !graphics->presenter() || !graphics->presenter()->CaptureGuestOutput(image) ||
      !image.width || !image.height) {
    REXLOG_WARN("[photo] no picture to save");
    game_ui::Notify("The photo could not be taken");
    return;
  }
  // RGB, without the guest output's alpha.
  std::vector<uint8_t> rgb(size_t(image.width) * image.height * 3);
  for (uint32_t y = 0; y < image.height; ++y) {
    const uint8_t* source = image.data.data() + size_t(image.stride) * y;
    uint8_t* destination = rgb.data() + size_t(image.width) * 3 * y;
    for (uint32_t x = 0; x < image.width; ++x) {
      destination[x * 3 + 0] = source[x * 4 + 0];
      destination[x * 3 + 1] = source[x * 4 + 1];
      destination[x * 3 + 2] = source[x * 4 + 2];
    }
  }
  const fs::path folder = g_runtime->user_data_root() / "photos";
  std::error_code error;
  fs::create_directories(folder, error);
  const fs::path path = PhotoPath(folder);
  SDL_Surface* surface = SDL_CreateSurfaceFrom(int(image.width), int(image.height),
                                               SDL_PIXELFORMAT_RGB24, rgb.data(),
                                               int(image.width) * 3);
  const bool saved = surface && SDL_SavePNG(surface, rex::path_to_utf8(path).c_str());
  if (surface) {
    SDL_DestroySurface(surface);
  }
  if (!saved) {
    REXLOG_WARN("[photo] could not write {}", rex::path_to_utf8(path));
    game_ui::Notify("The photo could not be saved");
    return;
  }
  REXLOG_INFO("[photo] {}x{} saved to {}", image.width, image.height, rex::path_to_utf8(path));
  game_ui::Notify(fmt::format("Photo saved ({}x{})", image.width, image.height));
}

}  // namespace

void Init(rex::Runtime* runtime) {
  g_runtime = runtime;
  rex::ui::RegisterBind("bind_photo_capture", "F10",
                        "Take a photo at the render resolution (photo mode: also D-pad down)",
                        [] { TakePhoto(); });
  rex::ui::RegisterBind("bind_photo_filter", "F11",
                        "Next photo mode filter (also D-pad left and right)",
                        [] { g_filter_steps.fetch_add(1, std::memory_order_relaxed); });
}

void Shutdown() {
  rex::ui::UnregisterBind("bind_photo_capture");
  rex::ui::UnregisterBind("bind_photo_filter");
  std::lock_guard lock(g_photo_mutex);
  if (g_photo_thread.joinable()) {
    g_photo_thread.join();
  }
  rex_graphics_set_screen_filter(0);
}

void Tick(bool photo_mode_on) {
  uint32_t index = FilterIndex(REXCVAR_GET(photo_filter));
  if (const int steps = g_filter_steps.exchange(0, std::memory_order_relaxed);
      steps && photo_mode_on) {
    const int count = int(kFilterNames.size());
    index = uint32_t(((int(index) + steps) % count + count) % count);
    REXCVAR_SET(photo_filter, std::string(kFilterNames[index]));
    game_ui::Notify(fmt::format("Filter: {}", kFilterLabels[index]));
  }
  rex_graphics_set_screen_filter(photo_mode_on ? index : 0);
}

void Buttons(uint16_t pressed) {
  if (pressed & kPadDown) {
    TakePhoto();
  }
  if (pressed & kPadLeft) {
    g_filter_steps.fetch_sub(1, std::memory_order_relaxed);
  }
  if (pressed & kPadRight) {
    g_filter_steps.fetch_add(1, std::memory_order_relaxed);
  }
}

void TakePhoto() {
  if (!g_runtime || g_photo_busy.exchange(true)) {
    return;
  }
  std::lock_guard lock(g_photo_mutex);
  if (g_photo_thread.joinable()) {
    g_photo_thread.join();
  }
  g_photo_thread = std::thread([] {
    SavePhoto();
    g_photo_busy = false;
  });
}

}  // namespace photo_mode
