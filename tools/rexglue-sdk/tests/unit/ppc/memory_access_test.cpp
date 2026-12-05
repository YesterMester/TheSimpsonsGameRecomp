#include <catch2/catch_test_macros.hpp>

#include <array>
#include <bit>
#include <cstdint>

#include <rex/ppc/intrinsics.h>
#include <rex/ppc/memory.h>

TEST_CASE("rex::ppc unaligned big-endian loads and stores work at all byte offsets",
          "[unit][ppc][memory]") {
  STATIC_REQUIRE(alignof(rex::ppc::unaligned_u16) == 1);
  STATIC_REQUIRE(alignof(rex::ppc::unaligned_u32) == 1);
  STATIC_REQUIRE(alignof(rex::ppc::unaligned_u64) == 1);

  alignas(16) std::array<uint8_t, 32> buf{};

  for (size_t offset = 0; offset < 8; ++offset) {
    buf.fill(0xAA);
    rex::ppc::store_u16_be(buf.data() + offset, 0x1234u);
    REQUIRE(buf[offset] == 0x12u);
    REQUIRE(buf[offset + 1] == 0x34u);
    REQUIRE(rex::ppc::load_u16_be(buf.data() + offset) == 0x1234u);

    buf.fill(0xBB);
    rex::ppc::store_u32_be(buf.data() + offset, 0x12345678u);
    REQUIRE(buf[offset] == 0x12u);
    REQUIRE(buf[offset + 1] == 0x34u);
    REQUIRE(buf[offset + 2] == 0x56u);
    REQUIRE(buf[offset + 3] == 0x78u);
    REQUIRE(rex::ppc::load_u32_be(buf.data() + offset) == 0x12345678u);

    buf.fill(0xCC);
    rex::ppc::store_u64_be(buf.data() + offset, 0x0123456789ABCDEFull);
    REQUIRE(buf[offset] == 0x01u);
    REQUIRE(buf[offset + 7] == 0xEFu);
    REQUIRE(rex::ppc::load_u64_be(buf.data() + offset) == 0x0123456789ABCDEFull);
  }
}

TEST_CASE("rex::ppc::simde_mm_vmaddfp and simde_mm_vnmsubfp use fused single rounding",
          "[unit][ppc][fma]") {
  const float a = std::bit_cast<float>(0x3F800001u);      // 1 + 2^-23
  const float b_add = std::bit_cast<float>(0xBF800002u);  // -(1 + 2^-22)
  const float b_sub = std::bit_cast<float>(0x3F800002u);  // +(1 + 2^-22)

  alignas(16) float out[4] = {};

  simde_mm_store_ps(out, rex::ppc::simde_mm_vmaddfp(simde_mm_set1_ps(a), simde_mm_set1_ps(a),
                                                    simde_mm_set1_ps(b_add)));
  for (float v : out) {
    REQUIRE(std::bit_cast<uint32_t>(v) == 0x28800000u);  // +2^-46
  }

  simde_mm_store_ps(out, rex::ppc::simde_mm_vnmsubfp(simde_mm_set1_ps(a), simde_mm_set1_ps(a),
                                                     simde_mm_set1_ps(b_sub)));
  for (float v : out) {
    REQUIRE(std::bit_cast<uint32_t>(v) == 0xA8800000u);  // -2^-46
  }

  // Exact cancellation sign check: -(1 * 1 - 1) == -0.0
  simde_mm_store_ps(out, rex::ppc::simde_mm_vnmsubfp(simde_mm_set1_ps(1.0f), simde_mm_set1_ps(1.0f),
                                                     simde_mm_set1_ps(1.0f)));
  for (float v : out) {
    REQUIRE(std::bit_cast<uint32_t>(v) == 0x80000000u);
  }
}
