#pragma once

#include <array>
#include <cmath>

namespace simpsons::prompt_geometry {

struct Point {
  float x, y;
};
using Quad = std::array<Point, 4>;

// Match the guest font batch's top-left, bottom-left, top-right, bottom-right
// order. Both triangles must face the same way as the original glyphs.
inline constexpr unsigned kIndices[] = {0, 1, 2, 3, 2, 1};

template <typename Emit>
void Line(Point a, Point b, float thickness, Emit emit) {
  const float dx = b.x - a.x, dy = b.y - a.y;
  const float length = std::hypot(dx, dy);
  if (!(length > 0 && thickness > 0))
    return;
  const float scale = thickness * .5f / length;
  const float nx = dy * scale, ny = -dx * scale;
  emit(Quad{{{a.x + nx, a.y + ny}, {a.x - nx, a.y - ny},
             {b.x + nx, b.y + ny}, {b.x - nx, b.y - ny}}});
}

// Sample halfway between the poles so the end strips have nonzero width.
// Shared edge coordinates avoid both cracks and overlapping alpha.
inline const auto& Semicircle() {
  static const auto points = [] {
    std::array<Point, 16> samples{};
    for (unsigned i = 0; i < samples.size(); ++i) {
      const float angle = (i + .5f) * (3.14159265f / samples.size());
      samples[i] = {std::sin(angle), -std::cos(angle)};
    }
    return samples;
  }();
  return points;
}

template <typename Emit>
void Disk(Point center, float radius, Emit emit) {
  if (!(radius > 0))
    return;
  const auto& arc = Semicircle();
  auto edge = [&](Point p, float r) {
    return Point{center.x + p.x * r, center.y + p.y * radius};
  };
  for (unsigned i = 1; i < arc.size(); ++i) {
    emit(Quad{{edge(arc[i - 1], -radius), edge(arc[i], -radius),
               edge(arc[i - 1], radius), edge(arc[i], radius)}});
  }
}

template <typename Emit>
void Ring(Point center, float radius, float thickness, Emit emit) {
  if (!(radius > 0 && thickness > 0))
    return;
  const float outer = radius + thickness * .5f, inner = radius - thickness * .5f;
  if (inner <= 0)
    return Disk(center, outer, emit);
  const auto& arc = Semicircle();
  auto edge = [&](Point p, float r) {
    return Point{center.x + p.x * r, center.y + p.y * r};
  };
  Point prev = {-arc.back().x, -arc.back().y};
  for (float sign : {1.f, -1.f}) {
    for (Point p : arc) {
      const Point next{sign * p.x, sign * p.y};
      emit(Quad{{edge(prev, outer), edge(prev, inner), edge(next, outer), edge(next, inner)}});
      prev = next;
    }
  }
}

}  // namespace simpsons::prompt_geometry
