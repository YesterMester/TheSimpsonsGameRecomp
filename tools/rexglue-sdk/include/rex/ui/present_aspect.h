#pragma once

#include <cstdint>
#include <string_view>

namespace rex::ui {

// The shape the guest picture is shown in (the present_aspect_ratio setting).
struct PresentAspect {
  uint32_t x;
  uint32_t y;
  bool fill;  // stretch over the whole window instead
};

// "auto", and anything unknown, keeps the shape the game drew: 16:9, or the
// window's own shape with widescreen on.
inline PresentAspect SelectPresentAspect(std::string_view mode, uint32_t guest_x,
                                         uint32_t guest_y) {
  if (mode == "fill")
    return {guest_x, guest_y, true};
  if (mode == "16:9")
    return {16, 9, false};
  if (mode == "16:10")
    return {16, 10, false};
  if (mode == "21:9")
    return {21, 9, false};
  if (mode == "4:3")
    return {4, 3, false};
  return {guest_x, guest_y, false};
}

}  // namespace rex::ui
