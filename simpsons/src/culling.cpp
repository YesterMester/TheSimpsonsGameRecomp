// Visibility queries used by RenderWare and the game's spatial and LOD lists.
// Keep the PPC single-precision rounding points. A one-ULP change here can
// flicker between two LODs or make a silhouette disappear at the screen edge.
#include "simpsons_init.h"
#include "guest_memory.h"

#include <cmath>
#include <rex/cvar.h>

REXCVAR_DECLARE(bool, native_culling);
REX_EXTERN(__imp__sub_823F1B08);
REX_EXTERN(__imp__sub_826A95E0);
REX_EXTERN(__imp__sub_826A74C0);

namespace {
using namespace simpsons;

bool Enabled() {
  static const bool enabled = REXCVAR_GET(native_culling);
  return enabled;
}

inline double SquareAdd(double value, double sum) {
  return float(std::fma(value, value, sum));
}

// The original uses two ordered comparisons per range. In particular, a
// NaN bound doesn't exclude a tier. Multiple tiers may be active together.
uint32_t TierMask(const uint8_t* base, uint32_t entry, float distance_sq) {
  uint32_t mask = 0;
  for (unsigned i = 0; i < 8; ++i) {
    const float lo = LoadGuestFloat(base, entry + 12 + 8 * i);
    const float hi = LoadGuestFloat(base, entry + 16 + 8 * i);
    const bool outside = (distance_sq < lo) | (distance_sq > hi);
    mask |= uint32_t(!outside) << i;
  }
  return mask;
}

void UpdateTiers(uint8_t* base, uint32_t entry, uint32_t sphere, uint32_t eye) {
  constexpr uint32_t kRadiusScale = 0x82CED7A8;
  constexpr uint32_t kMinimum = 0x821DD0D8;
  constexpr uint32_t kForceNear = 0x82D58410;
  constexpr uint32_t kChanges = 0x82D58418;
  constexpr uint32_t kCapacity = 1024;
  constexpr uint32_t kCount = kChanges + kCapacity * 12;

  auto delta = [&](uint32_t axis) -> double {
    return float(double(LoadGuestFloat(base, sphere + axis)) - LoadGuestFloat(base, eye + axis));
  };
  const double x = delta(0);
  const double length = SquareAdd(delta(8), SquareAdd(delta(4), float(x * x)));
  const double radius =
      float(double(LoadGuestFloat(base, sphere + 12)) * LoadGuestFloat(base, kRadiusScale));
  float distance_sq = float(-std::fma(radius, radius, -length));
  const float minimum = LoadGuestFloat(base, kMinimum);
  if (distance_sq < minimum || *GuestToHost(base, kForceNear)) distance_sq = minimum;
  StoreGuestFloat(base, entry + 80, distance_sq);
  const auto mask = TierMask(base, entry, distance_sq);
  if (*GuestToHost(base, entry + 76) == mask) return;

  // Only the original consumer changes the live mask. Keep its queue order
  // and backpressure, including the retry next frame when the queue is full.
  const auto count = LoadGuestU32(base, kCount);
  if (count >= kCapacity) return;
  const auto change = kChanges + count * 12;
  StoreGuestU32(base, change, LoadGuestU32(base, entry));
  StoreGuestFloat(base, change + 4, float(std::sqrt(double(distance_sq))));
  StoreGuestU32(base, change + 8, mask);
  StoreGuestU32(base, kCount, count + 1);
}
}  // namespace

// Camera +148 contains six consecutive 20-byte plane records.
REX_FUNC(sub_823F1B08) {
  if (!Enabled()) return __imp__sub_823F1B08(ctx, base);
  ctx.fpscr.disableFlushMode();
  const auto sphere = ctx.r4.u32;
  const double x = ctx.f11.f64 = LoadGuestFloat(base, sphere);
  const double y = ctx.f12.f64 = LoadGuestFloat(base, sphere + 4);
  const double z = ctx.f10.f64 = LoadGuestFloat(base, sphere + 8);
  const double radius = ctx.f13.f64 = LoadGuestFloat(base, sphere + 12);
  auto plane = ctx.r3.u64 + 148;
  uint32_t result = 2;
  for (int i = 5; i >= 0; --i, plane += 20) {
    const double nx = LoadGuestFloat(base, uint32_t(plane));
    const double ny = LoadGuestFloat(base, uint32_t(plane + 4));
    const double nz = LoadGuestFloat(base, uint32_t(plane + 8));
    const double offset = LoadGuestFloat(base, uint32_t(plane + 12));
    const double xy = float(std::fma(ny, y, double(float(nx * x))));
    const double d = float(double(float(std::fma(nz, z, xy))) - offset);
    if (d > radius || !i) {
      ctx.f0.f64 = d;
      ctx.f7.f64 = offset;
      ctx.f8.f64 = nz;
      if (d > radius) {
        ctx.f9.f64 = ny;
        ctx.r10.s64 = i;
        ctx.r11.u64 = plane;
        ctx.cr6.compare(d, radius);
        ctx.r3.u64 = 0;
        return;
      }
    }
    if (d > -radius) result = 1;
  }
  ctx.f9.f64 = -radius;
  ctx.r10.u64 = 0;
  ctx.r11.u64 = plane;
  ctx.cr6.compare<int32_t>(0, 0, ctx.xer);
  ctx.r3.u64 = result;
}

// Squared distance from a sphere centre to the nearest point of a spatial
// node's axis-aligned box. The caller treats touching as an intersection.
REX_FUNC(sub_826A95E0) {
  if (!Enabled()) return __imp__sub_826A95E0(ctx, base);
  ctx.fpscr.disableFlushMode();
  const uint32_t box = ctx.r3.u32, sphere = ctx.r4.u32;
  const double x = LoadGuestFloat(base, sphere);
  const double y = ctx.f12.f64 = LoadGuestFloat(base, sphere + 4);
  const double z = ctx.f11.f64 = LoadGuestFloat(base, sphere + 8);
  auto separation = [&](double point, uint32_t axis) -> double {
    const double lo = LoadGuestFloat(base, box + axis);
    if (point < lo) return float(lo - point);
    const double hi = LoadGuestFloat(base, box + axis + 16);
    if (!axis) ctx.f10.f64 = hi;
    return point > hi ? float(point - hi) : 0.0;
  };
  const auto dx = separation(x, 0);
  const auto dy = separation(y, 4);
  const auto dz = separation(z, 8);
  double d = dx ? float(dx * dx) : LoadGuestFloat(base, 0x821DD0D8);
  if (dy) d = SquareAdd(dy, d);
  if (dz) d = SquareAdd(dz, d);
  const double radius = LoadGuestFloat(base, sphere + 12);
  ctx.r11.s64 = -2111963136;
  ctx.f0.f64 = d;
  ctx.f13.f64 = float(radius * radius);
  ctx.cr6.compare(d, ctx.f13.f64);
  ctx.r3.u64 = ctx.cr6.gt ? 3 : 2;
}

// The level's visibility callback has priority over the geometric test.
// Keep its guest stack frame and per-camera history lookup, including split
// screen. Nothing is cached across a callback, frame or world transition.
REX_FUNC(sub_826A74C0) {
  if (!Enabled()) return __imp__sub_826A74C0(ctx, base);
  ctx.r12.u64 = ctx.lr;
  ctx.lr = 0x826A74C8;
  __imp____savegprlr_25(ctx, base);
  StoreGuestU32(base, ctx.r1.u32 - 160, ctx.r1.u32);
  ctx.r1.u32 -= 160;
  const uint32_t entry = ctx.r3.u32, camera = ctx.r4.u32, eye = ctx.r5.u32;
  const auto object = LoadGuestU32(base, entry);
  const auto sphere = object + 20;
  ctx.r3.u64 = LoadGuestU32(base, object + 8);
  ctx.ctr.u64 = LoadGuestU32(base, LoadGuestU32(base, ctx.r3.u32) + 36);
  ctx.lr = 0x826A74F8;
  REX_CALL_INDIRECT_FUNC(ctx.ctr.u32);
  const auto history = ctx.r3.u32;
  if (history) {
    ctx.r4.u64 = camera;
    ctx.r3.u64 = LoadGuestU32(base, 0x82D08B10);
    ctx.lr = 0x826A7518;
    __imp__sub_8269C900(ctx, base);
    ctx.r4.u64 = ctx.r3.u64;
    ctx.r3.u64 = history;
    ctx.lr = 0x826A7524;
    __imp__sub_82698088(ctx, base);
  } else {
    ctx.r3.u64 = camera;
    ctx.r4.u64 = sphere;
    ctx.lr = 0x826A753C;
    sub_823F1B08(ctx, base);
  }
  if (ctx.r3.u8) {
    ctx.fpscr.disableFlushMode();
    UpdateTiers(base, entry, sphere, eye);
  }
  ctx.r1.s64 += 160;
  __imp____restgprlr_25(ctx, base);
}
