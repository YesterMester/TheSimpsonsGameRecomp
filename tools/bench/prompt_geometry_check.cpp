// Build with -std=c++17 -Isimpsons/src. Validate the same triangles the font
// batch submits, including reversed and diagonal strokes and small prompts.
#include "prompt_geometry.h"

#include <cassert>
#include <iostream>

using namespace simpsons::prompt_geometry;

struct Mesh {
  float area = 0;
  unsigned quads = 0;
  void Add(const Quad& q) {
    for (unsigned i : {0u, 3u}) {
      const Point a = q[kIndices[i]], b = q[kIndices[i + 1]], c = q[kIndices[i + 2]];
      const float cross = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
      assert(cross < 0);
      area -= cross * .5f;
    }
    ++quads;
  }
};

int main() {
  const Point center{320.f, 200.f};
  Mesh mesh;
  auto emit = [&](const Quad& q) { mesh.Add(q); };
  for (int dx : {-8, 0, 8}) {
    for (int dy : {-8, 0, 8}) {
      mesh = {};
      Line(center, {center.x + dx, center.y + dy}, 2.f, emit);
      assert(std::abs(mesh.area - 2.f * std::hypot(dx, dy)) < .001f);
      assert(mesh.quads == unsigned(dx || dy));
    }
  }
  for (float r : {1.f, 5.f, 12.f, 24.f, 50.f, 120.f}) {
    mesh = {};
    Disk(center, r, emit);
    assert(mesh.quads == 15 && std::abs(mesh.area / (3.14159265f * r * r) - 1) < .007f);
    mesh = {};
    Ring(center, r, 1.f, emit);
    assert(mesh.quads == 32 && std::abs(mesh.area / (6.28318531f * r) - 1) < .007f);
  }
  mesh = {};
  Ring(center, .5f, 2.f, emit);
  assert(mesh.quads == 15);
  std::cout << "Prompt winding, coverage and batch sizes passed\n";
}
