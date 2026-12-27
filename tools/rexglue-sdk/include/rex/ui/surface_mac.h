#pragma once

#include <SDL3/SDL.h>
#include <rex/ui/surface.h>

namespace rex::ui {

class MacMetalLayerSurface final : public Surface {
 public:
  MacMetalLayerSurface(SDL_Window* window, void* metal_layer)
      : window_(window), metal_layer_(metal_layer) {}

  TypeIndex GetType() const override { return kTypeIndex_MacMetalLayer; }

  void* metal_layer() const { return metal_layer_; }

 protected:
  bool GetSizeImpl(uint32_t& width_out, uint32_t& height_out) const override;

 private:
  SDL_Window* window_ = nullptr;
  void* metal_layer_ = nullptr;
};

}  // namespace rex::ui
