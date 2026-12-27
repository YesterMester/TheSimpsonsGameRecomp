// Widescreen: the game renders at the window's aspect ratio.
//
// Three layers, all driven by one decision (the guest raster):
//
// 1. Raster. The front end's graphics setup (sub_82861F48) asks XGetVideoMode
//    for the display and opens 1280x720 on a widescreen display (1024x768 on
//    a 4:3 one). It passes a descriptor {width, height, depth, flags} in r6 to
//    sub_82875BF0, which hands width/height to RenderWare (sub_823ED9A0)
//    before the device and its render targets exist. The game derives the
//    rest from that mode, as it already must for its 4:3 mode: the depth
//    target follows the colour target in EDRAM, and the post-processing
//    resolves and their textures take the raster's size.
//    The chosen raster is also published as the display mode
//    (rex_video_set_mode_override), so XGetVideoMode, the XDK's display
//    information and the presenter's guest aspect all agree with it.
//
// 2. Camera. The camera's view window is calculated by sub_82714588 and then
//    passed to RenderWare's CameraSetViewWindow (sub_823F1C98). Changing the
//    window here updates the rendered projection and RenderWare's culling
//    together. The game's other caller, sub_82961FC0, uses the same
//    calculation when fitting a camera to a bounding box. Wider rasters keep
//    the original vertical view and show more at the sides; taller rasters
//    keep the horizontal view and show more above and below.
//
// 3. 2D. The HUD pass (sub_826D4840) sets Rt2d's coordinate space to
//    (0, 0, raster aspect, 1) and places its parts for the screen's shape by
//    itself. The menus' APT pass (sub_827F58D8: the front end, pause menu and
//    the other TV screens) fits its 1280x720 layout to the whole raster, part
//    through Rt2d and part in raster pixels, so it would stretch. While that
//    pass runs, its full-screen D3D viewport (sub_8243CE80) becomes the
//    largest centred 16:9 rectangle instead: everything it draws keeps its
//    shape and stays together, exactly as at 1280x720. Story videos draw a
//    full-screen quad in whatever viewport is current (sub_8282E3E8); they
//    get the same rectangle, so they keep their 16:9 picture.
//
// Off, every path keeps the game's own 1280x720 behaviour.

#include "widescreen.h"

#include "game_canvas.h"
#include "guest_memory.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <tuple>

#include <rex/cvar.h>
#include <rex/kernel/xboxkrnl/video.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/ui/window.h>

REXCVAR_DEFINE_BOOL(widescreen, false, "GPU",
                    "Render at the window's aspect ratio: a wider (or taller) view, with the "
                    "HUD and menus kept at their original 16:9 shape")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_DOUBLE(field_of_view, 1.0, "GPU",
                      "Gameplay camera field of view, as a multiple of the game's own "
                      "(1 = original, 1.2 = 20% wider); split screen and cut-ins keep theirs")
    .range(0.8, 1.5);

REXCVAR_DEFINE_BOOL(widescreen_camera, false, "GPU",
                    "Camera framing for a changed gameplay raster aspect without the rest of "
                    "widescreen (development)")
    .debug_only();

// Development: a fixed raster "WxH" instead of the window's shape (for
// checking shapes the test display can't show). Implies widescreen.
REXCVAR_DEFINE_STRING(widescreen_raster, "", "GPU",
                      "Development: guest raster WxH instead of the window's shape")
    .debug_only()
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REX_EXTERN(__imp__sub_82714588);
REX_EXTERN(sub_82714588);
REX_EXTERN(__imp__sub_82861F48);
REX_EXTERN(sub_82861F48);
REX_EXTERN(__imp__sub_82875BF0);
REX_EXTERN(sub_82875BF0);
REX_EXTERN(__imp__sub_827F58D8);
REX_EXTERN(sub_827F58D8);
REX_EXTERN(__imp__sub_8243CE80);
REX_EXTERN(sub_8243CE80);
REX_EXTERN(__imp__sub_8282E3E8);
REX_EXTERN(sub_8282E3E8);
REX_EXTERN(__imp__sub_82A78AD8);
REX_EXTERN(sub_82A78AD8);

namespace {

constexpr uint32_t kCameraManager = 0x82D08B10;
constexpr uint32_t kManagerCamera0 = 20;
constexpr uint32_t kCameraRaster = 96;
constexpr uint32_t kRasterWidth = 12;
constexpr uint32_t kRasterHeight = 16;

// The factors used by the shipped projection helper for the widescreen and
// 4:3 modes. Read the image's values rather than rounding their reciprocals.
constexpr uint32_t kWideVerticalFactor = 0x8214E7B8;
constexpr uint32_t kStandardVerticalFactor = 0x821DD368;

// The layout the game's 2D screens are made for.
constexpr uint32_t kDesignWidth = 1280;
constexpr uint32_t kDesignHeight = 720;
constexpr double kDesignAspect = double(kDesignWidth) / double(kDesignHeight);

// Xenos EDRAM: 2048 tiles of 80x16 pixels. The game puts its colour target
// at tile 0 and its depth target right after it, and packs its bloom chain
// (half and quarter size of the raster) at the end of EDRAM: tiles 1864 and
// 1816 at 1280x720, 1795 and 1723 at 1720x720, 1792 and 1728 at 1280x1024.
// It resolves the depth target a second time late in the frame (for the ink
// outlines), after bloom passes can have drawn there, so the targets must
// not overlap: all of them have to fit.
constexpr uint32_t kEdramTiles = 2048;
// The shadow map's depth target starts at tile 832 (the launcher's shadow
// option names it "832:13"). Rendered first each frame, it overlaps the main
// depth target by design; a colour target reaching past it makes the render
// target cache move those tiles back and forth every frame (0.6 ms of GPU
// time at 2x for a 1568x704 raster on the Steam Deck), so colour stays
// below it.
constexpr uint32_t kShadowMapBase = 832;

rex::ui::Window* g_window = nullptr;

// The raster the front end opens; 0x0 while widescreen is off or undecided.
// Written once on the game's setup thread, read by the 2D hook.
std::atomic<uint32_t> g_raster_width{0};
std::atomic<uint32_t> g_raster_height{0};
std::once_flag g_decided;

// Set on the rendering thread while the menus' APT pass runs.
thread_local bool g_menu_pass = false;
// Set when a story video frame was drawn in the 16:9 rectangle, until the
// HUD pass blacks out the bars beside it (the game doesn't clear them).
thread_local bool g_video_drawn = false;

// The HUD pass's (sub_826D5050) 2D setup: its Rt2dDeviceSetMetric call,
// after the HUD camera and Rt2d are ready and before anything is drawn.
constexpr uint32_t kHudSetupMetricReturn = 0x826D5168;

// The XDK's D3D device and its viewport (sub_8243CE80 stores x, y, width,
// height, min z, max z as floats after clamping them to the target).
constexpr uint32_t kD3DDevice = 0x82D0CAF8;
constexpr uint32_t kDeviceViewport = 12640;

struct FitRect {
  double x, y, width, height;
};

FitRect MenuFit(uint32_t width, uint32_t height) {
  const double fit = std::min(double(width) / kDesignWidth, double(height) / kDesignHeight);
  const double fit_width = std::round(kDesignWidth * fit);
  const double fit_height = std::round(kDesignHeight * fit);
  return {std::floor((width - fit_width) * 0.5), std::floor((height - fit_height) * 0.5),
          fit_width, fit_height};
}

uint32_t TileCount(uint32_t width, uint32_t height) {
  return ((width + 79) / 80) * ((height + 15) / 16);
}

// The EDRAM tiles the game uses for a raster: colour, depth, and the bloom
// chain's half-size target and its quarter-size one (half the half target's
// padded height).
uint32_t RasterTiles(uint32_t width, uint32_t height) {
  const uint32_t half_width = (width + 1) / 2;
  const uint32_t half_height = (height + 1) / 2;
  const uint32_t quarter_width = (width + 3) / 4;
  const uint32_t quarter_height = (half_height + 15) / 16 * 16 / 2;
  return 2 * TileCount(width, height) + TileCount(half_width, half_height) +
         TileCount(quarter_width, quarter_height);
}

uint32_t RoundTo8(double value) { return uint32_t(std::lround(value / 8.0)) * 8; }

bool FitsEdram(uint32_t width, uint32_t height) {
  return TileCount(width, height) <= kShadowMapBase && RasterTiles(width, height) <= kEdramTiles;
}

// The guest raster for a window of the given shape: 720 lines for wider
// windows, 1280 columns for taller ones, in steps of 8 pixels. Shapes whose
// targets wouldn't fit keep their shape at a smaller size (the resolution
// scale and the presenter make up for it): the Steam Deck keeps 1280x800, a
// 20:9 phone gets 1520x680, a 21:9 monitor 1568x656.
std::pair<uint32_t, uint32_t> ChooseRaster(uint32_t window_width, uint32_t window_height) {
  if (!window_width || !window_height) {
    return {kDesignWidth, kDesignHeight};
  }
  const double aspect = double(window_width) / double(window_height);
  if (std::abs(aspect - kDesignAspect) < kDesignAspect * 0.005) {
    return {kDesignWidth, kDesignHeight};
  }
  const bool wider = aspect > kDesignAspect;
  uint32_t width = wider ? RoundTo8(kDesignHeight * aspect) : kDesignWidth;
  uint32_t height = wider ? kDesignHeight : RoundTo8(kDesignWidth / aspect);
  while (!FitsEdram(width, height) && width > 640 && height > 480) {
    if (wider) {
      height -= 8;
      width = RoundTo8(height * aspect);
    } else {
      width -= 8;
      height = RoundTo8(width / aspect);
    }
  }
  return {width, height};
}

bool ParseRaster(const std::string& text, uint32_t& width, uint32_t& height) {
  unsigned w = 0, h = 0;
  if (std::sscanf(text.c_str(), "%ux%u", &w, &h) != 2 || w < 640 || h < 480 || w > 4096 ||
      h > 4096 || 2 * TileCount(w, h) > kEdramTiles) {
    return false;
  }
  if (!FitsEdram(w, h)) {
    REXLOG_WARN("widescreen: {}x{} overlaps the game's other targets in EDRAM (colour {} of {}, "
                "all {} of {} tiles)",
                w, h, TileCount(w, h), kShadowMapBase, RasterTiles(w, h), kEdramTiles);
  }
  width = w;
  height = h;
  return true;
}

// Decides the raster once, from the window's current size (or the
// development override), and publishes it as the display mode.
void DecideRaster(const char* when) {
  std::call_once(g_decided, [when] {
    const std::string& fixed = REXCVAR_GET(widescreen_raster);
    uint32_t width = 0, height = 0;
    if (!fixed.empty()) {
      if (!ParseRaster(fixed, width, height)) {
        REXLOG_WARN("widescreen: ignoring widescreen_raster \"{}\" (WxH within EDRAM)", fixed);
        return;
      }
    } else if (REXCVAR_GET(widescreen)) {
      const uint32_t window_width = g_window ? g_window->GetActualPhysicalWidth() : 0;
      const uint32_t window_height = g_window ? g_window->GetActualPhysicalHeight() : 0;
      std::tie(width, height) = ChooseRaster(window_width, window_height);
      REXLOG_INFO("widescreen: window {}x{} at {}, raster {}x{}", window_width, window_height,
                  when, width, height);
    } else {
      return;
    }
    if (width == kDesignWidth && height == kDesignHeight) {
      return;
    }
    g_raster_width.store(width, std::memory_order_relaxed);
    g_raster_height.store(height, std::memory_order_relaxed);
    rex_video_set_mode_override(width, height);
  });
}

// The camera manager keeps three cameras even with one player (count 3 at
// +300): viewport 0's full-screen camera and two for split screen. Only
// viewport 0's camera drawing to the whole frame is the gameplay view.
bool IsSingleGameplayCamera(const uint8_t* base, uint32_t camera) {
  const uint32_t manager = simpsons::LoadGuestU32(base, kCameraManager);
  if (!manager || simpsons::LoadGuestU32(base, manager + kManagerCamera0) != camera) {
    return false;
  }
  const uint32_t raster = simpsons::LoadGuestU32(base, camera + kCameraRaster);
  if (!raster) {
    return false;
  }
  const uint32_t raster_width = g_raster_width.load(std::memory_order_relaxed);
  const uint32_t raster_height = g_raster_height.load(std::memory_order_relaxed);
  const uint32_t width = raster_width ? raster_width : kDesignWidth;
  const uint32_t height = raster_height ? raster_height : kDesignHeight;
  return simpsons::LoadGuestU32(base, raster + kRasterWidth) == width &&
         simpsons::LoadGuestU32(base, raster + kRasterHeight) == height;
}

}  // namespace

namespace widescreen {

void Init(rex::ui::Window* window) { g_window = window; }

bool Active() { return g_raster_width.load(std::memory_order_relaxed) != 0; }

Rect MenuRect() {
  const uint32_t width = g_raster_width.load(std::memory_order_relaxed);
  const uint32_t height = g_raster_height.load(std::memory_order_relaxed);
  if (!width || !height) {
    return {};
  }
  const FitRect fit = MenuFit(width, height);
  return {float(fit.x / width), float(fit.y / height), float(fit.width / width),
          float(fit.height / height)};
}

bool InMenuPass() { return g_menu_pass; }

void ImageToMenu(float& x, float& y) {
  const Rect rect = MenuRect();
  x = (x - rect.x) / rect.width;
  y = (y - rect.y) / rect.height;
}

void MenuToImage(float& x, float& y) {
  const Rect rect = MenuRect();
  x = rect.x + x * rect.width;
  y = rect.y + y * rect.height;
}

}  // namespace widescreen

// The front end's graphics setup: decide the raster before it reads the
// display mode.
REX_FUNC(sub_82861F48) {
  DecideRaster("front end setup");
  __imp__sub_82861F48(ctx, base);
}

// The front end's descriptor {width, height, depth, flags} in r6. Only the
// widescreen mode the front end picked (1280x720) is replaced.
REX_FUNC(sub_82875BF0) {
  const uint32_t width = g_raster_width.load(std::memory_order_relaxed);
  const uint32_t height = g_raster_height.load(std::memory_order_relaxed);
  const uint32_t descriptor = ctx.r6.u32;
  if (width && descriptor && simpsons::LoadGuestU32(base, descriptor) == kDesignWidth &&
      simpsons::LoadGuestU32(base, descriptor + 4) == kDesignHeight) {
    simpsons::StoreGuestU32(base, descriptor, width);
    simpsons::StoreGuestU32(base, descriptor + 4, height);
    REXLOG_INFO("widescreen: the front end opens {}x{}", width, height);
  }
  __imp__sub_82875BF0(ctx, base);
}

namespace {

// Widescreen framing of the gameplay camera's view window (output, an RwV2d)
// for the raster's aspect: wider rasters keep the original vertical view and
// show more at the sides, taller ones keep the horizontal view.
void FrameForRaster(uint8_t* base, uint32_t camera, uint32_t output, bool wide,
                    bool vertical_fov) {
  const uint32_t raster = simpsons::LoadGuestU32(base, camera + kCameraRaster);
  if (!raster) {
    return;
  }
  const int32_t width = int32_t(simpsons::LoadGuestU32(base, raster + kRasterWidth));
  const int32_t height = int32_t(simpsons::LoadGuestU32(base, raster + kRasterHeight));
  const float factor = simpsons::LoadGuestFloat(
      base, wide ? kWideVerticalFactor : kStandardVerticalFactor);
  const float original_x = simpsons::LoadGuestFloat(base, output);
  const float original_y = simpsons::LoadGuestFloat(base, output + 4);
  if (width <= 0 || height <= 0 || !std::isfinite(factor) || factor <= 0.0f ||
      !std::isfinite(original_x) || !std::isfinite(original_y) || original_x <= 0.0f ||
      original_y <= 0.0f) {
    return;
  }

  // The shipped helper already accounts for interlaced raster heights.
  // Its output ratio is therefore the effective raster aspect, even when
  // the raw height is the height of one field.
  const float aspect = original_x / original_y;
  const float reference_aspect = 1.0f / factor;
  if (aspect < 0.75f || aspect > 4.0f ||
      std::abs(aspect - 16.0f / 9.0f) < 0.00001f ||
      std::abs(aspect - 4.0f / 3.0f) < 0.00001f ||
      std::abs(aspect - reference_aspect) < 0.00001f) {
    // In particular, the stock 16:9 and 4:3 paths remain byte-for-byte the
    // game's own calculation, regardless of the director's FOV flags.
    // Split-screen and auxiliary cameras also keep their original framing.
    return;
  }
  if ((vertical_fov && aspect >= reference_aspect) ||
      (!vertical_fov && aspect <= reference_aspect)) {
    // These conventions already expose more of the scene on the changed
    // axis. Preserve the game's exact result, including its float rounding.
    return;
  }

  // Recover the shipped mode's horizontal view from the original helper,
  // regardless of which FOV convention the current director requested.
  const float reference_x = vertical_fov ? original_y / factor : original_x;
  const float reference_y = reference_x * factor;
  // Wider screens show more horizontally; taller screens show more
  // vertically. Neither axis loses any of the original framing.
  const float x = std::max(reference_x, reference_y * aspect);
  const float y = std::max(reference_y, reference_x / aspect);
  if (!std::isfinite(x) || !std::isfinite(y)) {
    return;
  }
  simpsons::StoreGuestFloat(base, output, x);
  simpsons::StoreGuestFloat(base, output + 4, y);
}

}  // namespace

REX_FUNC(sub_82714588) {
  // r4 = RwCamera, r5 = widescreen flag, r6 = vertical-FOV flag,
  // r7 = output RwV2d, f1 = tan(field of view / 2). The original function
  // truncates the flags to their low byte.
  const uint32_t camera = ctx.r4.u32;
  const uint32_t output = ctx.r7.u32;
  const bool wide = (ctx.r5.u32 & 0xFF) != 0;
  const bool vertical_fov = (ctx.r6.u32 & 0xFF) != 0;
  const bool framing = REXCVAR_GET(widescreen_camera) ||
                       g_raster_width.load(std::memory_order_relaxed) != 0;

  __imp__sub_82714588(ctx, base);

  if (!IsSingleGameplayCamera(base, camera)) {
    // Split screen and other cameras keep the game's framing.
    return;
  }
  if (framing && wide) {
    FrameForRaster(base, camera, output, wide, vertical_fov);
  }
  // Field of view: both halves of the view window scaled alike, so the shape
  // (and the widescreen framing) is kept. At 1 nothing is touched.
  const double field_of_view = REXCVAR_GET(field_of_view);
  if (field_of_view != 1.0 && std::isfinite(field_of_view) && field_of_view > 0.0) {
    const float x = simpsons::LoadGuestFloat(base, output);
    const float y = simpsons::LoadGuestFloat(base, output + 4);
    if (std::isfinite(x) && std::isfinite(y) && x > 0.0f && y > 0.0f) {
      simpsons::StoreGuestFloat(base, output, float(x * field_of_view));
      simpsons::StoreGuestFloat(base, output + 4, float(y * field_of_view));
    }
  }
}

// The menus' APT pass (r4 = its camera).
REX_FUNC(sub_827F58D8) {
  const bool previous = g_menu_pass;
  g_menu_pass = g_raster_width.load(std::memory_order_relaxed) != 0;
  __imp__sub_827F58D8(ctx, base);
  g_menu_pass = previous;
}

// D3DDevice_SetViewport with floats (r3 = device, f1..f4 = x, y, width,
// height, f5/f6 = depth range); the integer version sub_8243D0F8 calls it.
REX_FUNC(sub_8243CE80) {
  if (g_menu_pass) {
    const uint32_t width = g_raster_width.load(std::memory_order_relaxed);
    const uint32_t height = g_raster_height.load(std::memory_order_relaxed);
    if (ctx.f1.f64 == 0.0 && ctx.f2.f64 == 0.0 && ctx.f3.f64 == double(width) &&
        ctx.f4.f64 == double(height)) {
      const FitRect fit = MenuFit(width, height);
      ctx.f1.f64 = fit.x;
      ctx.f2.f64 = fit.y;
      ctx.f3.f64 = fit.width;
      ctx.f4.f64 = fit.height;
    }
  }
  __imp__sub_8243CE80(ctx, base);
}

// A story video's frame: the YUV planes drawn as one full-screen quad in the
// current viewport (r3 = the movie).
REX_FUNC(sub_8282E3E8) {
  const uint32_t width = g_raster_width.load(std::memory_order_relaxed);
  const uint32_t height = g_raster_height.load(std::memory_order_relaxed);
  const uint32_t device = width ? simpsons::LoadGuestU32(base, kD3DDevice) : 0;
  if (!device) {
    __imp__sub_8282E3E8(ctx, base);
    return;
  }
  float viewport[6];
  for (int i = 0; i < 6; ++i) {
    viewport[i] = simpsons::LoadGuestFloat(base, device + kDeviceViewport + 4 * i);
  }
  if (viewport[0] != 0.0f || viewport[1] != 0.0f || viewport[2] != float(width) ||
      viewport[3] != float(height)) {
    __imp__sub_8282E3E8(ctx, base);
    return;
  }
  const auto set_viewport = [&](double x, double y, double w, double h) {
    const PPCContext saved = ctx;
    ctx.r3.u64 = device;
    ctx.f1.f64 = x;
    ctx.f2.f64 = y;
    ctx.f3.f64 = w;
    ctx.f4.f64 = h;
    ctx.f5.f64 = viewport[4];
    ctx.f6.f64 = viewport[5];
    __imp__sub_8243CE80(ctx, base);
    ctx = saved;
  };
  const FitRect fit = MenuFit(width, height);
  set_viewport(fit.x, fit.y, fit.width, fit.height);
  __imp__sub_8282E3E8(ctx, base);
  set_viewport(viewport[0], viewport[1], viewport[2], viewport[3]);
  g_video_drawn = true;
}

namespace widescreen {

void DrawVideoBars(PPCContext& ctx, uint8_t* base) {
  if (!g_video_drawn) {
    return;
  }
  g_video_drawn = false;
  const uint32_t width = g_raster_width.load(std::memory_order_relaxed);
  const uint32_t height = g_raster_height.load(std::memory_order_relaxed);
  if (!width || !height) {
    return;
  }
  const FitRect fit = MenuFit(width, height);
  const PPCContext saved = ctx;
  {
    canvas::Canvas c(ctx, base);
    if (c.valid() && c.width() == float(width) && c.height() == float(height)) {
      // One pixel into the picture: the video's quad can leave its edge
      // column (and row) of pixels uncovered.
      const float x0 = float(fit.x) + 1, y0 = float(fit.y) + 1;
      const float x1 = float(fit.x + fit.width) - 1, y1 = float(fit.y + fit.height) - 1;
      constexpr uint32_t kBlack = 0xFF000000;
      if (fit.x > 0) {
        c.Rect(0, 0, x0, c.height(), kBlack);
        c.Rect(x1, 0, c.width() - x1, c.height(), kBlack);
      }
      if (fit.y > 0) {
        c.Rect(0, 0, c.width(), y0, kBlack);
        c.Rect(0, y1, c.width(), c.height() - y1, kBlack);
      }
    }
  }
  ctx = saved;
}

}  // namespace widescreen

// Rt2dDeviceSetMetric (f1..f4 = x, y, width, height). At the HUD pass's
// setup, a story video's bars are blacked out first, so the HUD's own
// drawing (the video's subtitles, the skip prompt) goes on top of them.
REX_FUNC(sub_82A78AD8) {
  const bool hud_setup = uint32_t(ctx.lr) == kHudSetupMetricReturn;
  __imp__sub_82A78AD8(ctx, base);
  if (hud_setup && g_video_drawn) {
    widescreen::DrawVideoBars(ctx, base);
  }
}

REXCVAR_DEFINE_BOOL(native_culling, true, "GPU",
                    "Run the game camera, spatial bounds and LOD checks natively")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
