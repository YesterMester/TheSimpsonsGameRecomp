#pragma once

#include <cstdint>

struct PPCContext;

namespace rex::ui {
class Window;
}

// widescreen.cpp: the game renders at the window's aspect ratio. The menus'
// APT pass keeps its 1280x720 layout in a centred 16:9 rectangle of the game
// image (the "menu rectangle"); the HUD places itself for the screen's shape.
namespace widescreen {

struct Rect {
  float x = 0, y = 0, width = 1, height = 1;
};

// The window whose shape the raster follows (SimpsonsApp::OnPostSetup).
void Init(rex::ui::Window* window);

// Whether the game renders a raster other than 1280x720.
bool Active();

// The menu rectangle as fractions of the game image; {0, 0, 1, 1} when off.
Rect MenuRect();

// On the rendering thread: whether the menus' APT pass is drawing now. Its
// drawing in raster pixels lands in the menu rectangle, scaled by
// (rectangle / raster) on each axis.
bool InMenuPass();

// Game-image fractions to fractions of the menu rectangle (and back).
void ImageToMenu(float& x, float& y);
void MenuToImage(float& x, float& y);

// At the start of the HUD pass: black bars beside a story video drawn this
// frame (the video keeps its 16:9 picture in the menu rectangle), under the
// HUD's own drawing such as subtitles.
void DrawVideoBars(PPCContext& ctx, uint8_t* base);

}  // namespace widescreen
