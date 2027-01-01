# Widescreen rendering

`widescreen` (launcher: Display; in game: Options > Recomp settings > Display)
renders the game at the window's aspect ratio. Off, every path below keeps the
game's own 1280x720 behaviour. The code is `src/widescreen.cpp`.

## Raster

The front end's graphics setup, `sub_82861F48`, reads `XGetVideoMode` and opens
1280x720 on a widescreen display (1024x768 on a 4:3 one, 1280x720 for 1280x1024
too). It fills a descriptor `{width, height, depth, flags}` on its stack and
passes it in `r6` to `sub_82875BF0`, which hands the size to RenderWare
(`sub_823ED9A0`, stored at `0x82D0CB20`) before the device and its render targets
exist. `sub_823EE440` later builds RenderWare's 21 video-mode descriptors from
that stored size (it only consults `XGetVideoMode` when the size is zero).

Because the game already supports two raster sizes, it derives the rest from the
mode: the depth target follows the colour target in EDRAM (base 720 tiles at
1280x720, 800 at 1280x800, 900 at 1600x720), and the post-processing resolves and
the textures they write take the raster's size. The shadow map keeps its fixed
EDRAM base 832 (time-multiplexed with the main targets, as at 1280x720).

The game also packs its bloom chain at the end of EDRAM, sized from the raster: a
half-size target and a quarter-size one (tiles 1864 and 1816 at 1280x720, 1795 and
1723 at 1720x720, 1792 and 1728 at 1280x1024; 1828 and 1773 at 1568x704). It
resolves the depth target a second time late in the frame (for the ink outlines),
after the bloom passes can have drawn there, so the targets must not overlap. At
1280x720 everything takes 1672 of the 2048 tiles of 80x16 pixels; a 1720x720
raster would need 2305.

The hook on `sub_82861F48` picks the raster once, from the window's drawable size
at that moment: 720 lines for windows wider than 16:9, 1280 columns for taller
ones, in steps of 8 pixels, shrunk with the same shape until colour, depth and
the bloom chain fit, and the colour target ends before the shadow map's depth
target at tile 832. (The shadow map is drawn first each frame and overlaps the
main depth target by design, as at 1280x720; a colour target reaching past tile
832 made the render target cache move those tiles back and forth every frame,
0.6 ms of GPU time at 2x for a 1568x704 raster on the Steam Deck.) The Steam
Deck gets 1280x800 (colour 800 tiles, all 1852), a 20:9 phone 1520x680, a 21:9
monitor 1568x656, 32:9 1904x536 and 4:3 1176x880; the resolution scale and the
presenter make up the size. The raster is published with
`rex_video_set_mode_override` (runtime, `xboxkrnl_video.cpp`), so `XGetVideoMode`,
`VdQueryVideoMode`, the XDK's display information and the presenter's guest
aspect (all three backends read `VdQueryVideoMode` at swap) agree with it. The
hook on `sub_82875BF0` replaces the descriptor's 1280x720 with it.

`widescreen_raster = "WxH"` (development) forces a raster regardless of the
window, for shapes the test display can't show.

## Camera and culling

The camera manager singleton is at `0x82D08B10`; `manager + 20 + 4 * viewport`
contains an `RwCamera*`. The count at `manager + 300` is the number of cameras the
manager keeps, 3 even with one player (viewport 0's full-screen camera and two for
split screen), not the number in use: the gameplay view is viewport 0's camera
while its raster is the whole frame (earlier code required a count of 1, so its
widescreen framing never ran in the game).
The camera's `+4` field is its parent `RwFrame*`. The colour raster is at
`camera + 96` (the Z raster at `+100`); a raster's width and height are at
`+12` and `+16`.

`sub_8269D130` writes a director's pose and field of view. It transforms the
camera's parent frame, computes `tan(fov / 2)`, and calls `sub_82714698`, which
calls `sub_82714588` to calculate the two-component view window and then
`sub_823F1C98` (`CameraSetViewWindow`). The setter writes the window at
`camera + 104/+108`, its reciprocals at `+112/+116`, and marks the parent frame
for an update. Changing the window there keeps projection and frustum culling
together.

`sub_82714588` takes the camera in `r4`, the widescreen flag in `r5`, the
vertical-FOV flag in `r6`, the output vector in `r7`, and `tan(fov / 2)` in `f1`.
For a horizontal FOV it writes `(tan, tan * height / width)`; for a vertical FOV
`(aspect * factor * tan, factor * tan)`, with the factor read from `0x8214E7B8`
(widescreen, 0.5625) or `0x821DD368` (4:3, 0.75).

With a widescreen raster, the hook recomputes the window for the gameplay camera:
wider rasters keep the original vertical view and show more at the sides (Hor+);
taller ones keep the horizontal view and show more above and below. The gameplay
directors use the vertical-FOV convention, so wider rasters get Hor+ from the
game's own calculation; at 1280x800 the game alone would trim the sides (Hor-),
which the hook turns into Vert+. The stock 16:9 and 4:3 results stay
byte-for-byte the game's own.

`field_of_view` (launcher: Display; in game: Options > Recomp settings > Display)
then scales both halves of the gameplay camera's view window, live; 1 leaves it
exactly as computed, and split-screen cameras are untouched. Split-screen
cameras keep the game's calculation, which already follows each viewport's
raster: two players get side-by-side views of the correct shape at any aspect.
`sub_82961FC0` (fitting a camera to a bounding box) gets the same window.

## 2D

RenderWare's Rt2d maps its coordinate space onto the device camera's raster.
`sub_82A78188` is `Rt2dDeviceSetCamera` (globals at `0x82E27A00`: raster width and
height as floats at `+1564/+1568`), `sub_82A78AD8` is `Rt2dDeviceSetMetric(x, y,
w, h)` and `sub_82A780E8` is `Rt2dDeviceGetMetric`. The game sets three metrics:

- setup (`sub_82867A48`): `(0, 0, 1, 1)`, overwritten before any drawing;
- the HUD pass (`sub_826D4840`, inside `sub_826D5050`): `(0, 0, aspect, 1)`. The
  HUD already places its parts for the screen's shape (anchored to the edges,
  scaled by the raster height), as it must for split screen;
- the menus' APT pass (`sub_827F58D8`: front end, pause menu, notepad, bus stop):
  `(0, 0, W, H)` from the APT display size (`0x82E06DD4/D8`, read from the camera's
  Z raster each frame). APT fits its 1280x720 stage to that size on each axis.

Changing the menus' metric alone does not work: text, shapes and bitmaps take
different paths and separate. Instead, while `sub_827F58D8` runs, the hook on
`sub_8243CE80` (the XDK's float `D3DDevice_SetViewport`; `sub_8243D0F8` is the
integer one) turns its full-raster viewport into the largest centred 16:9
rectangle. Everything the pass draws keeps its shape and stays together exactly
as at 1280x720. Outside that rectangle the paused game shows (in the front end,
black).

Our own drawing follows the same rule: `canvas::Canvas` lays out at 1280x720 and
stretches to the raster while the menu pass runs (the achievements and save
library screens are drawn there when a menu is up), and widget drawing inside APT
movies already uses APT's transforms. Pointer and touch input map through the
same rectangle (`widescreen::ImageToMenu`): `game_menu_pointer.cpp` targets are
fractions of the APT display, `game_ui.cpp` events are fractions of the image.

## Videos

Story videos are VP6 movies drawn by `sub_8282E3E8` (reached from the YUV
presenter `sub_8282EC58`) as one full-screen quad in whatever viewport is
current. With a widescreen raster the hook sets the 16:9 rectangle through the
game's own viewport setter, draws, and restores the previous viewport. The game
doesn't clear around them, so the bars are painted black (`widescreen::DrawVideoBars`,
one pixel into the picture to cover the quad's edge) at the start of the HUD pass,
which runs during videos: its 2D setup (`sub_826D5050` calling
`Rt2dDeviceSetMetric`, return address `0x826D5168`) is the earliest point with the
HUD camera ready. The video's subtitles and the skip prompt are drawn over the
bars; on a 4:3 screen a subtitle's lower lines reach into the bottom bar. Boot
logos are drawn in the menu pass and are already fitted.

## Checks

Live Linux/Vulkan runs at 1280x800 (the Steam Deck's panel), 1600x720 and 1568x704
(phone shapes) and 1280x752 (a desktop window), at 1x, and at 1608x720, 1720x720,
1760x720 and 1280x1024 to locate the bloom targets (the logs list each target's
EDRAM base):

- the title, front-end menus, save slots, pause menu and options (16:9, centred);
- Springfield and Neverquest gameplay (Hor+/Vert+ view; fire, glow and ink
  outlines across the whole width; HUD at the edges);
- our achievements screen in the pause menu and the debug menu in play;
- a touch on the Deck-shaped pause menu's "Options" row (opened Options);
- a boot video and Neverquest's intro video (16:9 with black bars);
- two players in Springfield (side-by-side views of the right shape, each HUD in
  its corner), with player 2's input injected through `input_inject_file + .p2`;
- Neverquest's dragon fight at 1568x704 and 1520x680 with fire and bloom (at
  1520x680 colour ends at tile 817, the bloom chain starts at 1773; GPU frame span
  at 2x 15.4 ms, against 16.9 ms at 1568x704 with the shadow map overlap);
- a four-level smoke run and a five-minute Neverquest soak at 2x with the option on
  at 1280x800 (no log problems); at 2x the GPU frame span in the dragon fight was
  15.0-15.4 ms with it and 15.2-16.2 ms without;
- a story video with subtitles at 1280x800 and 1200x896 (the subtitles stay on top
  of the bars);
- colour grading with FXAA off and with SMAA (saturation 0 gives a grey image).

With the option off (the default), a four-level smoke run and a five-minute
Neverquest soak at 2x had no log problems.

Windows (x86-64-v3/v2) and Android ARM64 source checks pass. Not yet run on a
phone, on Windows drivers or with Direct3D 12/11, and not across every level.
