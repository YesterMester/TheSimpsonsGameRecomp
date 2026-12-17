#include <rex/ui/surface_mac.h>

#include <algorithm>

namespace rex::ui {

bool MacMetalLayerSurface::GetSizeImpl(uint32_t& width_out, uint32_t& height_out) const {
  if (!window_ || !metal_layer_) {
    width_out = 0;
    height_out = 0;
    return false;
  }
  int width = 0;
  int height = 0;
  if (!SDL_GetWindowSizeInPixels(window_, &width, &height) || width <= 0 || height <= 0) {
    width_out = 0;
    height_out = 0;
    return false;
  }
  width_out = static_cast<uint32_t>(width);
  height_out = static_cast<uint32_t>(height);
  return true;
}

}  // namespace rex::ui
