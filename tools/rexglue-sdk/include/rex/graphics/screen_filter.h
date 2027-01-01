#pragma once

#include <cstdint>

// A whole-picture filter applied to the guest output as each frame is
// swapped, so it is in what is shown and in captures of it (Vulkan:
// vulkan/screen_filter.cpp; Direct3D: swap_post.cpp). The game sets it while
// its photo mode is on.
namespace rex::graphics {

enum class ScreenFilter : uint32_t {
  kNone,
  kBlackAndWhite,
  kSepia,
  kVintage,
  kNoir,
  kVivid,
  kComic,
  kCount,
};

}  // namespace rex::graphics

// Any thread.
extern "C" void rex_graphics_set_screen_filter(uint32_t filter);
extern "C" uint32_t rex_graphics_get_screen_filter();
