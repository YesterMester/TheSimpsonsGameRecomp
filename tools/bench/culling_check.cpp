#include "simpsons_init.h"
#include "guest_memory.h"

#include <array>
#include <chrono>
#include <cmath>
#include <iostream>
#include <random>
#include <stdexcept>
#include <sys/mman.h>

bool& FLAGS_native_culling_storage_() {
  static bool enabled = true;
  return enabled;
}

namespace {
using namespace simpsons;
constexpr uint32_t camera = 0x20000, entry = 0x30000, object = 0x31000, sphere = object + 20;
constexpr uint32_t box = 0x40000, eye = 0x50000, history = 0x60000, manager = 0x70000;
constexpr uint32_t changes = 0x82D58418, count = changes + 1024 * 12, stack = 0x100000;
uint32_t callback_result;
REX_FUNC(Visibility) {
  if (ctx.r3.u32 != object + 256 || ctx.r1.u32 != stack - 160 || ctx.lr != 0x826A74F8)
    throw std::runtime_error("Incorrect visibility callback ABI");
  ctx.r3.u64 = callback_result;
}

uint32_t Query(PPCFunc* fn, uint8_t* base, uint32_t arg, uint32_t bound) {
  PPCContext ctx{};
  ctx.r3.u64 = arg;
  ctx.r4.u64 = bound;
  fn(ctx, base);
  return ctx.r3.u32;
}

auto Tiers(PPCFunc* fn, uint8_t* base, uint32_t length) {
  const auto next = changes + 12 * std::min(length, 1023u);
  std::memset(base + next, 0xA5, 12);
  StoreGuestU32(base, count, length);
  StoreGuestU32(base, entry + 80, 0xABCDEF00);
  PPCContext ctx{};
  ctx.lr = 0x82230040;
  ctx.r1.u64 = stack;
  ctx.r3.u64 = entry;
  ctx.r4.u64 = camera;
  ctx.r5.u64 = eye;
  ctx.r29.u64 = 0x123456789ABCDEF0;
  fn(ctx, base);
  if (ctx.r1.u64 != stack || ctx.lr != 0x82230040 || ctx.r29.u64 != 0x123456789ABCDEF0)
    throw std::runtime_error("Caller state changed");
  return std::array{LoadGuestU32(base, entry + 80), LoadGuestU32(base, count),
                    LoadGuestU32(base, next), LoadGuestU32(base, next + 4),
                    LoadGuestU32(base, next + 8)};
}

void Time(uint8_t* base, const char* name, PPCFunc* guest, PPCFunc* native, uint32_t a, uint32_t b) {
  auto run = [&](PPCFunc* fn) {
    PPCContext ctx{};
    ctx.r1.u64 = stack;
    constexpr unsigned iterations = 500000;
    const auto start = std::chrono::steady_clock::now();
    for (unsigned i = 0; i < iterations; ++i) {
      ctx.r3.u64 = a;
      ctx.r4.u64 = b;
      ctx.r5.u64 = eye;
      StoreGuestFloat(base, sphere, float(i % 36) - 18.0f);
      fn(ctx, base);
    }
    return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start)
               .count() / iterations;
  };
  std::cout << name << " ns/call, generated " << run(guest) << ", native " << run(native) << '\n';
}
}  // namespace

namespace rex::runtime {
PPCFunc* ResolveIndirectFunction(uint32_t address) {
  if (address != 0x1000) throw std::runtime_error("Unexpected guest callback");
  return Visibility;
}
}  // namespace rex::runtime

int main() {
  auto* base = static_cast<uint8_t*>(mmap(nullptr, 1ull << 32, PROT_READ | PROT_WRITE,
                                         MAP_ANONYMOUS | MAP_PRIVATE | MAP_NORESERVE, -1, 0));
  if (base == MAP_FAILED) return 1;
  StoreGuestU32(base, entry, object);
  StoreGuestU32(base, object + 8, object + 256);
  StoreGuestU32(base, object + 256, object + 512);
  StoreGuestU32(base, object + 512 + 36, 0x1000);
  StoreGuestU32(base, 0x82D08B10, manager);
  StoreGuestU32(base, manager + 296, 2);
  StoreGuestU32(base, manager + 24, camera);
  StoreGuestFloat(base, 0x82CED7A8, .875f);
  std::mt19937 rng(1492);
  std::uniform_real_distribution<float> value(-25, 25);
  for (unsigned i = 0; i < 100000; ++i) {
    for (unsigned p = 0; p < 6; ++p) {
      const auto plane = camera + 148 + p * 20;
      for (unsigned j = 0; j < 3; ++j) {
        const float normal = j == p / 2 ? (p % 2 ? -1.0f : 1.0f) : 0.0f;
        StoreGuestFloat(base, plane + 4 * j, i % 3 == 1 ? value(rng) / 25 : normal);
      }
      StoreGuestFloat(base, plane + 12, 10);
    }
    for (unsigned j = 0; j < 3; ++j) {
      StoreGuestFloat(base, sphere + j * 4, i % 8 ? value(rng) : 0.0f);
      StoreGuestFloat(base, eye + j * 4, value(rng));
      StoreGuestFloat(base, box + j * 4, -10);
      StoreGuestFloat(base, box + 16 + j * 4, 10);
    }
    StoreGuestFloat(base, sphere + 12, std::abs(value(rng)));
    if (i % 8 == 0) {
      const float edge = (i & 16) ? 11.0f : 9.0f;
      StoreGuestFloat(base, sphere + i / 32 % 3 * 4, i & 8 ? edge : std::nextafter(edge, 12.0f));
      StoreGuestFloat(base, sphere + 12, 1);
    }
    if (i % 103 == 0) StoreGuestFloat(base, sphere + 8, NAN);
    if (i % 113 == 0) StoreGuestFloat(base, sphere + 12, -1.0f);
    if (Query(sub_823F1B08, base, camera, sphere) != Query(__imp__sub_823F1B08, base, camera, sphere))
      throw std::runtime_error("Camera classification changed");
    if (Query(sub_826A95E0, base, box, sphere) != Query(__imp__sub_826A95E0, base, box, sphere))
      throw std::runtime_error("Spatial classification changed");
    for (unsigned j = 0; j < 8; ++j) {
      StoreGuestFloat(base, entry + 12 + j * 8, float(j * 150));
      StoreGuestFloat(base, entry + 16 + j * 8, float(j * 150 + 200));
    }
    callback_result = i % 3 ? 0 : history;
    base[history + 167] = (i & 2) ? 0 : 10;
    base[0x82D58410] = i % 11 == 0;
    base[entry + 76] = uint8_t(rng());
    const auto length = i % 5 ? 0u : 1024u;
    if (Tiers(sub_826A74C0, base, length) != Tiers(__imp__sub_826A74C0, base, length))
      throw std::runtime_error("LOD queue or squared distance changed at " + std::to_string(i));
  }
  std::cout << "300000 classifications and LOD updates matched\n";
  callback_result = 0;
  StoreGuestFloat(base, sphere + 4, 0);
  StoreGuestFloat(base, sphere + 8, 0);
  StoreGuestFloat(base, sphere + 12, 2);
  Time(base, "camera", __imp__sub_823F1B08, sub_823F1B08, camera, sphere);
  Time(base, "spatial", __imp__sub_826A95E0, sub_826A95E0, box, sphere);
  Time(base, "LOD", __imp__sub_826A74C0, sub_826A74C0, entry, camera);
  munmap(base, 1ull << 32);
}
