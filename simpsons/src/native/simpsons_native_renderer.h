#pragma once
/**
 * @file        native/simpsons_native_renderer.h
 * @brief       Data-driven RenderWare 3.7 native scene renderer for The Simpsons Game
 *
 * The experimental renderer by matas234: https://github.com/matas234/TheSimpsonsGameRecomp
 */

namespace rex {
class Runtime;
}
namespace rex::ui {
class Window;
}

namespace simpsons::native {

// Sets the renderer up if the Renderer setting (render_target_path_vulkan) is
// "experimental". Call it before the game starts.
void Init(rex::Runtime* runtime, rex::ui::Window* window);
void Shutdown();

}  // namespace simpsons::native
