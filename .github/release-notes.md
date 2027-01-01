The launcher installs The Simpsons Game from your own Xbox 360 ISO.

Discord: https://discord.gg/Heag4zPJbx

### New

- **Apple Silicon macOS app** with Vulkan over Metal, native audio and input, and a SwiftUI launcher that installs your ISO by drag and drop or file picker. Requires macOS 14 or newer. The launcher includes graphics presets and display controls. The in-game debug menu also opens with Cmd+D. ([#76](https://github.com/YesterMester/TheSimpsonsGameRecomp/pull/76))
- **Spanish launcher** in Windows, Linux and Android settings. The game has its own language settings. ([#77](https://github.com/YesterMester/TheSimpsonsGameRecomp/pull/77))
- **Experimental renderer** from matas234, in every build. Choose it under **Settings → Graphics → Renderer**, next to Native (still the default and recommended) and Legacy. It uses your normal saves and mods, on Vulkan and Direct3D 12. Shadows, particles and the HUD may look different or be missing, and the anti-aliasing and colour settings don't apply to it. Busy levels run slower than on Native.
- **Modkit and asset browsing.** Search and filter the catalog by scene, name, type and ID. The editor can inspect extracted assets and preview supported models. The in-game browser filters loaded objects, spawnable assets, NPCs and loose files. The bundled ragdoll mod has Spanish catalog text.
- **Widescreen** ([#40](https://github.com/YesterMester/TheSimpsonsGameRecomp/issues/40)). The game can render at the shape of your screen, 16:10 on the Steam Deck and wider on ultrawide monitors, with a wider view instead of black bars. The HUD follows the screen's edges. Menus keep their 16:9 shape, with mouse and touch input aligned to the menu. Split-screen cameras keep their framing. Off by default.
- **Picture shape and visual presets.** The picture keeps the game's shape by default. You can stretch it to the screen, or pick 16:9, 16:10, 21:9 or 4:3. The launchers and the in-game settings offer a Simpsons Cartoon look, and the Colour settings adjust saturation, vibrance, contrast and brightness.
- **In-game options** to skip the intro logo videos, turn the debug menu's cheats on and exit the game.
- **Field of view** for the gameplay camera, from 80% to 150%.
- **SMAA** anti-aliasing. It smooths only along edges, so ink lines and text stay sharper than with FXAA.
- **Sharper story videos.** Optional FSR 1 upscaling at a render scale of 2× or more.
- **FSR 2 preview on Vulkan.** Temporal anti-aliasing and upscaling for the 3D scene, with the HUD composited separately. Disabled by default. It is available through `temporal_upscaling` in `simpsons.toml`.
- **Outline width and lighting sliders** for the ink lines, character shadows, rim light and scene light.
- **Photo mode** saves a picture at the full render resolution (F10, or D-pad down) and has six filters.
- **Camera deadzone** ([#68](https://github.com/YesterMester/TheSimpsonsGameRecomp/issues/68)). One setting for both axes of the right stick. The default keeps the original behaviour.
- **RecompLauncher support** ([#65](https://github.com/YesterMester/TheSimpsonsGameRecomp/issues/65)). The packages include a `recomplauncher.json`.

Graphics and camera controls are available in the desktop launcher and the in-game settings menu.

### Fixes

- **Security.** Fixed bounds and integer-sizing issues in media parsing and other native code. The desktop launcher validates local requests, restricts its file browser to approved locations and serves approved artwork and fonts. The Android updater validates version fields, restricts update downloads to the project’s GitHub release assets and checks signed updates. The Windows and Linux launchers continue to verify update certificates.
- **Windows packaging.** The x64 and NoAVX2 builds use a pinned compiler and Windows image, check required runtime files, and ship Direct3D 11 alongside Direct3D 12 and Vulkan. Both packages now test the native launcher window, the local Play page and ISO extraction during the build. The launcher also detects older Visual C++ redistributable installations that lack the atomic-wait library and links to the current installer.
- **Android.** The release keeps the existing signing identity and verifies 16 KB alignment in the package. Gameplay currently requires a 4 KB memory-page kernel. Vulkan pipeline and display changes also apply to the Android preview where supported.
- **Black streaks and missing surfaces on some NVIDIA cards**, such as the start line in Around the World in 80 Bites ([#46](https://github.com/YesterMester/TheSimpsonsGameRecomp/issues/46)) and the lava in Big Super Happy Fun Fun Game ([#55](https://github.com/YesterMester/TheSimpsonsGameRecomp/issues/55)). Painted markings on the ground, such as the runway lines in Medal of Homer, also stay in place at a distance. The fix was checked with recorded frames. GTX 10-series hardware testing is pending.
- **Controllers.** Pushing a stick smoothly always counts, and touching the mouse or keyboard no longer lets go of a held stick or trigger ([#44](https://github.com/YesterMester/TheSimpsonsGameRecomp/issues/44), [#51](https://github.com/YesterMester/TheSimpsonsGameRecomp/issues/51)).
- **Blurry outlines at high resolutions** ([#63](https://github.com/YesterMester/TheSimpsonsGameRecomp/issues/63)). The grey blur around the ink lines, including the eyes, no longer grows with the render scale. Sharp outlines can be turned off. Rendering at 1× keeps the previous appearance.
- **PlayStation button symbols** that showed as blank circles are drawn again, with smoother edges ([#62](https://github.com/YesterMester/TheSimpsonsGameRecomp/issues/62), [#64](https://github.com/YesterMester/TheSimpsonsGameRecomp/issues/64)). MatasValiunas found the cause.
- **No sound on some Linux systems** ([#82](https://github.com/YesterMester/TheSimpsonsGameRecomp/issues/82)). With PulseAudio playing the sound and PipeWire running only for screen sharing, the game picked PipeWire, found no output there and stayed silent. It now uses the one that has an output, and the log names it.
- **Audio pops.** Playback waits for a small reserve before it starts, and fades in and out of a gap instead of cutting.
- **Resolution settings that did not stick** ([#67](https://github.com/YesterMester/TheSimpsonsGameRecomp/issues/67)). A new render scale replaces old per-axis values, the game accounts for Windows display scaling, and the launcher saves its settings file in one step so it can't be left half written.
- **Vulkan above 60 FPS.** With VSync off, the game now prefers a display mode that does not wait for the screen's refresh. Tearing is possible.
- **Shader stutter on a fresh install.** With Vulkan, the desktop packages prepare the bundled pipelines before you play. A driver can still compile one on first use.
- **Update checks that failed with a certificate error** ([#59](https://github.com/YesterMester/TheSimpsonsGameRecomp/issues/59)) try again with a bundled certificate list. Verification stays on.
- **Launcher.** The Windows NoAVX2 launcher draws without the GPU, for old graphics chips that showed an empty window ([#53](https://github.com/YesterMester/TheSimpsonsGameRecomp/issues/53)). Choosing an ISO no longer checks every Windows drive first, and large folders open in pages ([#73](https://github.com/YesterMester/TheSimpsonsGameRecomp/issues/73)). Episode titles in the level selector are corrected.
- **Crash reports.** If the game crashes, it writes where to a small file, and the launcher's support bundle includes it. On Linux some crashes froze the game instead of closing it; that is fixed too.
- **Closing the game** waits for the current frame to end, which fixes a crash on exit on Linux.
- **Debug menu, Play as.** Search for NPCs across episodes. The character you pick uses its own animations, follows family controls, and can be switched back. The debug cheats can unlock episodes or use the original completion cheat.
- **Asset search** in the debug menu finds names, folders, types and IDs together, and has filters.

### Performance

- **Frame pacing.** Gameplay timing stays active during a long shader compile when the level is still running. Fractional frame time resets when a new level takes over, and the shader cache warms pipelines with bounded background work.
- **Renderer work.** The native paths batch graphics resource access and reuse converted draw data. The Mac port also tunes MoltenVK submission, buffer allocation and CoreAudio. This release also carries quality controls for upscaling, outlines, lighting and aspect ratio.
- **Culling.** Three routines the game uses to decide what to draw, and in how much detail, are now native code. Each takes about 40% less time in a separate test, and all 300,000 comparisons with the original matched. They are a small part of a frame, so don't expect the same gain in FPS.
- **No profiler in the release builds.** The Windows and Linux packages contained a developer profiler that started network threads with the game. It is gone.

### Known issues

- The Windows renderer has automated Direct3D 11 checks using the Windows software device. Physical Windows GPU, driver, and display-scaling coverage is still limited.
- One player's game closed on the ice part of Big Super Happy Fun Fun Game with 0.0.6.5 ([#55](https://github.com/YesterMester/TheSimpsonsGameRecomp/issues/55)). The cause is still open. A support bundle now includes crash locations.
- Widescreen has only been checked in part of the campaign, on Linux.
- Some scripted moments still require 30 FPS to progress.
- The Windows programs are not code-signed. Defender or Smart App Control can warn about them or block them ([#52](https://github.com/YesterMester/TheSimpsonsGameRecomp/issues/52)).
- The debug menu's ragdoll test can freeze the game when the other family member touches the fallen body.
- Android is a preview and has only been tried on a few devices.

### Thanks

- **MatasValiunas** for the PlayStation symbols and **matas234** for the native renderer and timing work.
- **sobhanhadikhah** for the Apple Silicon port and SwiftUI launcher and **Joakim31** for the Spanish launcher.
- **Simon W. Jackson** for RecompLauncher integration and the ARM64 link fix ([#71](https://github.com/YesterMester/TheSimpsonsGameRecomp/pull/71)).
- Everyone who reported these problems. The full list is in the [credits](https://github.com/YesterMester/TheSimpsonsGameRecomp#credits).
