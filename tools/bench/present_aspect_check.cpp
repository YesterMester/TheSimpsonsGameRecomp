// The picture keeps the game's shape unless another one is asked for.
#include <cstdio>

#include <rex/ui/present_aspect.h>

namespace {

int failures = 0;

void Check(const char* mode, uint32_t guest_x, uint32_t guest_y, rex::ui::PresentAspect expected) {
  const auto actual = rex::ui::SelectPresentAspect(mode, guest_x, guest_y);
  if (actual.x != expected.x || actual.y != expected.y || actual.fill != expected.fill) {
    std::fprintf(stderr, "%s: %u:%u%s\n", mode, actual.x, actual.y, actual.fill ? " fill" : "");
    ++failures;
  }
}

}  // namespace

int main() {
  Check("auto", 16, 9, {16, 9, false});
  Check("auto", 1280, 800, {1280, 800, false});  // widescreen on a Steam Deck
  Check("", 16, 9, {16, 9, false});
  Check("unknown", 16, 9, {16, 9, false});
  Check("fill", 16, 9, {16, 9, true});
  Check("16:9", 1280, 800, {16, 9, false});
  Check("16:10", 16, 9, {16, 10, false});
  Check("21:9", 16, 9, {21, 9, false});
  Check("4:3", 16, 9, {4, 3, false});
  if (!failures)
    std::puts("present aspect checks passed");
  return failures != 0;
}
