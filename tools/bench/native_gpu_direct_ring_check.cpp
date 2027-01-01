#include "simpsons_init.h"
#include "native_gpu_calls.h"
#include "native_gpu_recorded.h"
#include "guest_memory_fixture.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <stdexcept>

#include "native_gpu_direct_ring_reference.inc"

using simpsons::LoadGuestU32;
using simpsons::StoreGuestU32;
namespace direct = rex::graphics::native_gpu_direct;
namespace port = simpsons::native_gpu_calls;

namespace {
bool state_ranges_enabled;
uint32_t packet_capabilities;
}

bool port::StateRangesEnabled() {
  return state_ranges_enabled;
}

bool port::DirectPacketEnabled(uint32_t capability) {
  return (packet_capabilities & capability) == capability;
}

namespace {
constexpr std::array<std::pair<uint32_t, uint32_t>, 1> state_headers = {
    std::pair{0x2102u, 0xC0007304u}};
constexpr std::array<std::pair<uint32_t, uint32_t>, 1> scissor_headers = {
    std::pair{0x00022080u, 0xC002F200u}};
constexpr uint32_t kSize = 1024 * 1024, kDevice = 0x1000, kRecorded = 0x20000;
constexpr uint32_t kRecordedAlias = 0xA0020000;
std::unique_ptr<GuestMemoryFixture> original, native;
std::array<uint8_t, kSize> pristine;
constexpr std::array<std::pair<uint32_t, uint32_t>, 8> headers = {
    std::pair{0xC0012200u, 0xC0016A00u},
    {0xC0012201, 0xC0016A01},
    {0xC0032200, 0xC0036A00},
    {0xC0032201, 0xC0036A01},
    {0xC0003600, 0xC0006A02},
    {0xC0003601, 0xC0006A03},
    {0xC0023600, 0xC0026A02},
    {0xC0023601, 0xC0026A03}};
uint64_t cases = 0, lowered = 0, rejected = 0;
uint64_t recorded_cases = 0, recorded_headers = 0, view_edge_headers = 0;
uint64_t scissor_cases = 0;
void Require(bool ok, const char* why) {
  if (!ok)
    throw std::runtime_error(why);
}
void Check(uint32_t store, uint32_t destination, uint32_t legacy, uint32_t converted,
           uint32_t probe, bool recorded = false) {
  std::memcpy(original->data(), pristine.data(), kSize);
  StoreGuestU32(original->data(), kDevice + 48, destination - 64);
  StoreGuestU32(original->data(), kDevice + 10940, 0);
  StoreGuestU32(original->data(), kDevice + 13216, 0);
  StoreGuestU32(original->data(), kDevice + 13492, 0);
  const uint32_t bytes = (((legacy >> 16) & 0x3FFF) + 2) * 4;
  StoreGuestU32(original->data(), kDevice + 52, destination + bytes);
  const uint32_t record = probe == 17 && recorded ? kRecordedAlias : kRecorded;
  if (recorded) {
    if (record == kRecordedAlias)
      std::memcpy(simpsons::GuestToHost(original->data(), record), pristine.data() + kRecorded,
                  184);
    StoreGuestU32(original->data(), kDevice + 13492, record);
    StoreGuestU32(original->data(), record + 108, 2);
    // Use a different physical view for each of the three alias destinations.
    const uint32_t owner = destination == 0xA0040000   ? 0xC003FFE0
                           : destination == 0xC0040000 ? 0xE003EFE0
                           : destination == 0xE003F000 ? 0xA003FFE0
                                                       : destination - 32;
    StoreGuestU32(original->data(), record + 152, owner);
    StoreGuestU32(original->data(), record + 156, 128);
    switch (probe) {
      case 13:
        StoreGuestU32(original->data(), record + 152, destination);
        StoreGuestU32(original->data(), record + 156, bytes);
        break;
      case 14:
        StoreGuestU32(original->data(), record + 156, bytes + 32);
        break;
      case 15:
        StoreGuestU32(original->data(), kDevice + 48, destination - 4);
        break;
      case 16:
        StoreGuestU32(original->data(), record + 108, 0x1802);
        break;
      case 18:
      case 19:
      case 20:
        StoreGuestU32(original->data(), record + 108, probe == 18 ? 1 : probe == 19 ? 0 : 7);
        break;
      case 21:
        StoreGuestU32(original->data(), record + 152, 0);
        break;
      case 22:
        StoreGuestU32(original->data(), record + 156, 0);
        break;
      case 23:
        StoreGuestU32(original->data(), record + 152, owner + 1);
        break;
      case 24:
        StoreGuestU32(original->data(), record + 156, 127);
        break;
      case 25:
        StoreGuestU32(original->data(), record + 152, destination);
        StoreGuestU32(original->data(), record + 156, bytes - 4);
        break;
      case 26:
        StoreGuestU32(original->data(), record + 152, destination + 4);
        break;
      case 27:
        StoreGuestU32(original->data(), kDevice + 13492, record + 1);
        break;
      case 28:
        StoreGuestU32(original->data(), kDevice + 13492, 0x7EFFFF80);
        break;
      case 29:
        StoreGuestU32(original->data(), kDevice + 13492, kDevice + 64);
        break;
      case 30:
        StoreGuestU32(original->data(), kDevice + 13492, destination);
        break;
      case 31:
        StoreGuestU32(original->data(), record + 152, kDevice);
        StoreGuestU32(original->data(), record + 156, 0x80000);
        break;
      case 32:
        StoreGuestU32(original->data(), record + 152, kRecorded);
        StoreGuestU32(original->data(), record + 156, 0x40000);
        break;
      case 33:
        StoreGuestU32(original->data(), record + 152, 0x7EFFFFF0);
        StoreGuestU32(original->data(), record + 156, 64);
        break;
      case 34:
        StoreGuestU32(original->data(), record + 152, destination < kSize ? 0xA003FFE0 : 0x3FFE0);
        break;
      case 35:
        StoreGuestU32(original->data(), record + 152, 0xFFFFEFF0);
        StoreGuestU32(original->data(), record + 156, 64);
        break;
      case 36:
        StoreGuestU32(original->data(), record + 152, 0xFFFFFFFC);
        StoreGuestU32(original->data(), record + 156, 8);
        break;
      case 37:
        StoreGuestU32(original->data(), kDevice + 52, destination + bytes - 4);
        break;
      case 38:
      case 39:
        StoreGuestU32(original->data(), record + 152, destination);
        StoreGuestU32(original->data(), record + 156, probe == 38 ? bytes : bytes - 4);
        StoreGuestU32(original->data(), kDevice + 48, destination - 4);
        break;
    }
  }
  uint32_t device = kDevice;
  if (probe == 1)
    StoreGuestU32(original->data(), kDevice + 52, destination + bytes - 4);
  if (probe == 2)
    StoreGuestU32(original->data(), kDevice + 48, destination);
  if (probe == 3)
    StoreGuestU32(original->data(), kDevice + 48, destination + 4);
  if (probe == 4)
    device += 1;
  if (probe == 5)
    destination += 1;
  if (probe == 7)
    *simpsons::GuestToHost(original->data(), kDevice + 10940) = 1;
  if (probe == 8)
    StoreGuestU32(original->data(), kDevice + 13216, 1);
  if (probe == 9)
    StoreGuestU32(original->data(), kDevice + 13492, 1);
  if (probe == 10)
    StoreGuestU32(original->data(), kDevice + 48, destination - 63);
  if (probe == 11)
    StoreGuestU32(original->data(), kDevice + 52, destination + bytes + 1);
  if (probe == 12)
    StoreGuestU32(original->data(), kDevice + 48, destination >= kSize ? 0x20000 : 0x7F000000);
  std::memcpy(native->data(), original->data(), kSize);
  if (recorded && record == kRecordedAlias)
    std::memcpy(simpsons::GuestToHost(native->data(), record),
                simpsons::GuestToHost(original->data(), record), 184);
  if (destination >= kSize)
    for (uint32_t i = 0; i < 64; ++i) {
      simpsons::GuestToHost(original->data(), destination)[int64_t(i) - 16] = uint8_t(i * 37);
      simpsons::GuestToHost(native->data(), destination)[int64_t(i) - 16] = uint8_t(i * 37);
    }
  PPCContext expected{};
  (expected.*device_registers[store]).u64 = 0xFFFF000000000000ull | device;
  (expected.*header_registers[store]).u64 = 0xEEEEFFFF00000000ull | legacy;
  expected.r1.u32 = 0x8000;
  if (probe == 40)
    expected.r1.u32 = destination;
  if (probe == 41)
    expected.r1.u32 = 0xC0040000;
  expected.xer.ca = 1;
  expected.cr0.compare<int32_t>(-5, 7, expected.xer);
  auto actual = expected;
  reference_stores[store](expected, original->data(), destination);
  port::direct_draw_headers_enabled = probe != 6;
  const bool scissor = store_kinds[store] == StoreKind::kScissor;
  port::direct_state_headers_enabled = !scissor && probe != 6;
  state_ranges_enabled = scissor && probe != 6;
  patched_stores[store](actual, native->data(), destination);
  const bool accept = probe == 0 || (recorded && ((probe >= 13 && probe <= 17) || probe == 38));
  const uint32_t wanted = accept ? converted : legacy;
  Require(LoadGuestU32(native->data(), destination) == wanted,
          "Header store lowered an unsafe span or left a valid live/recorded packet unchanged");
  Require(!std::memcmp(&expected, &actual, sizeof(actual)),
          "Header store changed the CPU context");
  StoreGuestU32(native->data(), destination, legacy);
  Require(!std::memcmp(original->data(), native->data(), kSize),
          "Header store changed another word, metadata or padding");
  if (destination >= kSize)
    Require(!std::memcmp(simpsons::GuestToHost(original->data(), destination) - 16,
                         simpsons::GuestToHost(native->data(), destination) - 16, 64),
            "Aliased header store changed another word");
  if (recorded && record == kRecordedAlias)
    Require(!std::memcmp(simpsons::GuestToHost(original->data(), record),
                         simpsons::GuestToHost(native->data(), record), 184),
            "Header store changed the aliased recorded object");
  ++cases;
  lowered += accept;
  rejected += !accept;
  recorded_cases += recorded;
  recorded_headers += recorded && accept;
  view_edge_headers += recorded && accept && probe == 38;
  scissor_cases += scissor;
}
void ConsumerChecks() {
  port::direct_state_headers_enabled = true;
  for (uint32_t header : {0u, UINT32_MAX, 0x12102u, 0x80002102u, 0xC0002102u})
    Require(port::DirectRingStateHeader(native->data(), kDevice, 0x40000, header) == header,
            "An unsupported scalar state layout was lowered");
  auto [legacy_scissor, scissor] = scissor_headers.front();
  Require(port::RecordedLogicalHeader(scissor) == legacy_scissor,
          "Recorded scissor layout changed");
  Require(!port::OwnsDirectRingSpan(native->data(), kDevice, 0x40000, UINT32_MAX),
          "A wrapping command byte count was accepted");
  for (auto [legacy, native_header] : headers) {
    uint32_t encoded = 0;
    Require(direct::EncodeLegacyHeader(legacy, encoded) && encoded == native_header,
            "Legacy header changed length, predicate or query layout");
    const uint32_t count = ((legacy >> 16) & 0x3FFF) + 1, prefix = (native_header & 2) ? 0 : 1;
    for (bool indexed : {false, true}) {
      std::array<uint32_t, 4> words = {0xA5A50100, 0, 0, 0};
      words[prefix] = indexed ? 0x00030806 : 0x00030086;
      if (count - prefix == 3) {
        words[prefix + 1] = 0x120002;
        words[prefix + 2] = 0x80000006;
      }
      direct::Call call{};
      const bool ok = direct::Decode(encoded, {words.data(), count}, call);
      Require(ok == (!indexed || count - prefix == 3), "Direct argument length was misread");
      if (ok)
        Require(
            call.control == words[prefix] && call.query == (prefix ? words[0] : 0) &&
                call.index_base == (indexed ? words[prefix + 1] : 0) &&
                call.index_size == (indexed ? words[prefix + 2] : 0),
            "Direct arguments lost query/control, halfword indices or unused-operand semantics");
    }
    for (uint32_t mask : {4u, 0x80u, 0x8000u, 0x40000000u})
      Require(!direct::IsValidHeader(native_header ^ mask, count),
              "Malformed direct header accepted");
  }
  for (uint32_t header : {0u, UINT32_MAX, 0xC0012202u, 0xC0002200u, 0xC0013600u}) {
    uint32_t unchanged = 0x91E10DA5;
    Require(!direct::EncodeLegacyHeader(header, unchanged) && unchanged == 0x91E10DA5,
            "Invalid header changed the conversion output");
  }
  port::direct_draw_headers_enabled = true;
  Require(
      port::DirectRingDrawHeader(nullptr, kDevice, 0x40000, 0xC0012201) == 0xC0012201 &&
          port::DirectRingDrawHeader(native->data(), kDevice, 0xFFFFFFFC, 0xC0032201) == 0xC0032201,
      "Invalid backing or address overflow was lowered");
}

void InlineCommandChecks() {
  namespace constants = rex::graphics::native_gpu_constants;
  namespace indirect = rex::graphics::native_gpu_indirect;
  namespace program = rex::graphics::native_gpu_program;
  namespace state = rex::graphics::native_gpu_state;
  constexpr uint32_t ring = 0xC0040000, ring_alias = 0xA0040000, stack = 0x8000;
  constexpr uint32_t source = 0x9000, list = 0xA000, original_cursor = ring - 64;
  auto* base = native->data();
  std::memcpy(base, pristine.data(), kSize);
  StoreGuestU32(base, kDevice + 48, original_cursor);
  StoreGuestU32(base, kDevice + 52, ring + 4096);
  StoreGuestU32(base, kDevice + 10940, 0);
  StoreGuestU32(base, kDevice + 13216, 0);
  StoreGuestU32(base, kDevice + 13492, 0);
  auto write = [&](std::span<const uint32_t> words) {
    for (size_t i = 0; i < words.size(); ++i)
      StoreGuestU32(base, ring + uint32_t(4 * i), words[i]);
  };
  auto expect = [&](std::span<const uint32_t> words, const char* reason) {
    for (size_t i = 0; i < words.size(); ++i)
      Require(LoadGuestU32(base, ring + uint32_t(4 * i)) == words[i], reason);
    Require(LoadGuestU32(base, kDevice + 48) == original_cursor,
            "Inline commands changed the publication cursor");
  };

  constexpr uint32_t target = 0x00012180;
  state_ranges_enabled = false;
  Require(port::DirectClearTargetHeader(base, kDevice, ring, target, stack, 192) == target,
          "Clear target ignored the runtime capability");
  state_ranges_enabled = true;
  Require(port::DirectClearTargetHeader(base, kDevice, ring, target, stack, 192) == 0xC001F300 &&
              port::DirectClearTargetHeader(base, kDevice, ring, target, ring_alias, 192) == target,
          "Clear target failed to preserve its exact allocation and alias rules");

  constexpr std::array clear_setup = {0x00022100u, 1u, 2u, 3u, 0x2293u, 4u, 0x00022204u,
                                      5u, 6u, 7u, 0x2312u, 8u, 0x200Du, 9u};
  auto expected_clear = clear_setup;
  for (size_t i : {0, 4, 6, 10, 12})
    Require(state::EncodeHeader(clear_setup[i] & 0x7FFF, (clear_setup[i] >> 16) + 1,
                                expected_clear[i]), "Unexpected clear state range");
  write(clear_setup);
  port::LowerClearSetupState(base, kDevice, ring, stack, 192);
  expect(expected_clear, "Clear setup changed layout or payload");
  auto malformed = clear_setup;
  malformed[12] ^= 1;
  write(malformed);
  port::LowerClearSetupState(base, kDevice, ring, stack, 192);
  expect(malformed, "A malformed clear setup was partly lowered");
  write(clear_setup);
  StoreGuestU32(base, kDevice + 52, ring + 52);
  port::LowerClearSetupState(base, kDevice, ring, stack, 192);
  expect(clear_setup, "Clear setup exceeded the reserved span");
  StoreGuestU32(base, kDevice + 52, ring + 4096);

  for (uint32_t stage : {0u, 1u}) {
    uint32_t start = stage ? 0 : 2, words = stage ? 9 : 27;
    std::array<uint32_t, 32> original_shader{};
    original_shader[0] = 0xC0003B00;
    original_shader[1] = 0x300;
    original_shader[start] = 0xC0002B00 | ((words + 1) << 16);
    original_shader[start + 1] = stage;
    original_shader[start + 2] = words;
    for (uint32_t i = 0; i < words; ++i)
      original_shader[start + 3 + i] = 0x842AA300 + i;
    auto expected_shader = original_shader;
    if (!stage)
      expected_shader[0] = program::kInvalidateHeader;
    Require(program::EncodeShaderHeader(words, expected_shader[start]), "Invalid shader fixture");
    write(original_shader);
    packet_capabilities = 0;
    port::LowerClearShader(base, kDevice, ring + 4 * start, source, stage, stack);
    expect(original_shader, "Clear shader ignored the runtime capability");
    packet_capabilities = program::kCapability;
    port::LowerClearShader(base, kDevice, ring + 4 * start, ring_alias, stage, stack);
    expect(original_shader, "Clear shader overwrote its aliased source");
    port::LowerClearShader(base, kDevice, ring + 4 * start, source, stage, stack);
    expect(expected_shader, "Clear shader changed executable words or did not lower");
    auto invalid_shader = original_shader;
    invalid_shader[1] ^= 1;
    write(invalid_shader);
    port::LowerClearShader(base, kDevice, ring + 4 * start, source, stage, stack);
    expect(invalid_shader, "Clear shader changed a different invalidation or stage layout");
  }

  constexpr uint32_t buffer_header = 0xC0013F00;
  for (auto [header, address, count, table, object, cap, expected] :
       std::array<std::array<uint32_t, 7>, 8>{
           {{buffer_header, 0x20000, 16, list, kRecorded, indirect::kBufferCapability, indirect::kBufferHeader},
            {buffer_header, 0x20000, 16, list, kRecorded, 0, buffer_header},
            {buffer_header | 1, 0x20000, 16, list, kRecorded, indirect::kBufferCapability, buffer_header | 1},
            {buffer_header, 0x20002, 16, list, kRecorded, indirect::kBufferCapability, buffer_header},
            {buffer_header, 0x20000, 0, list, kRecorded, indirect::kBufferCapability, buffer_header},
            {buffer_header, 0x40000, 16, list, kRecorded, indirect::kBufferCapability, buffer_header},
            {buffer_header, 0x20000, 16, ring_alias - 12, kRecorded, indirect::kBufferCapability, buffer_header},
            {buffer_header, 0x20000, 16, list, ring_alias, indirect::kBufferCapability, buffer_header}}}) {
    write(std::array{header, address, count});
    packet_capabilities = cap;
    port::LowerRecordedBufferCall(base, kDevice, ring, header, address, count, table, 1, object, stack);
    expect(std::array{expected, address, count}, "Recorded buffer call changed its operands or bounds");
  }

  packet_capabilities = rex::graphics::native_gpu_calls::kVerticesCapability;
  constexpr uint32_t count = 224;
  for (uint32_t first : {0x4000u, 0x4400u}) {
    const uint32_t legacy = ((count - 1) << 16) | first;
    uint32_t encoded;
    Require(constants::EncodeHeader(first, count, encoded), "Invalid constant fixture");
    Require(port::DirectConstantHeader(base, kDevice, ring, legacy, first, count, source, stack, 176) == encoded,
            "Full constant run was not lowered");
    Require(port::DirectConstantHeader(base, kDevice, ring, legacy, first, count, ring_alias, stack, 176) == legacy,
            "Constants overwrote their aliased source");
    StoreGuestU32(base, kDevice + 13216, 1);
    Require(port::DirectConstantHeader(base, kDevice, ring, legacy, first, count, source, stack, 176) == legacy,
            "Constants changed the queued command format");
    StoreGuestU32(base, kDevice + 13216, 0);
  }
}
}  // namespace
std::span<const std::pair<uint32_t, uint32_t>> HeadersForStore(uint32_t store) {
  switch (store_kinds[store]) {
    case StoreKind::kVertexOffset:
      return state_headers;
    case StoreKind::kScissor:
      return scissor_headers;
    default:
      return headers;
  }
}

int main(int argc, char** argv) {
  try {
    original = std::make_unique<GuestMemoryFixture>(kSize);
    native = std::make_unique<GuestMemoryFixture>(kSize);
    for (auto* memory : {original.get(), native.get()})
      for (uint32_t address : {kRecordedAlias, 0xA0040000u, 0xC0040000u, 0xE003F000u, 0x7F000000u,
                               0x80000000u, 0x90000000u, 0xA0000000u, 0xC0000000u, 0xE0000000u})
        memory->Commit(address - 16, 8192);
    for (uint32_t i = 0; i < kSize; ++i)
      pristine[i] = uint8_t(i * 37 + i / 7);
    for (uint32_t store = 0; store < patched_stores.size(); ++store)
      for (uint32_t destination : {0x40000u, 0xA0040000u, 0xC0040000u, 0xE003F000u})
        for (auto [legacy, converted] : HeadersForStore(store))
          for (uint32_t probe = 0; probe < 13; ++probe)
            Check(store, destination, legacy, converted, probe);
    for (uint32_t store = 0; store < patched_stores.size(); ++store)
      for (uint32_t destination : {0x40000u, 0xA0040000u, 0xC0040000u, 0xE003F000u})
        for (auto [legacy, converted] : HeadersForStore(store))
          for (uint32_t probe = 0; probe < 38; ++probe)
            Check(store, destination, legacy, converted, probe, true);
    for (uint32_t store = 0; store < patched_stores.size(); ++store)
      for (uint32_t destination :
           {0x7F000000u, 0x80000000u, 0x90000000u, 0xA0000000u, 0xC0000000u, 0xE0000000u})
        for (auto [legacy, converted] : HeadersForStore(store))
          for (uint32_t probe : {38u, 39u})
            Check(store, destination, legacy, converted, probe, true);
    for (uint32_t store = 0; store < patched_stores.size(); ++store)
      if (store_kinds[store] == StoreKind::kScissor)
        for (auto [legacy, converted] : scissor_headers) {
          Check(store, 0x40000, legacy, converted, 40);
          Check(store, 0xA0040000, legacy, converted, 41, true);
        }
    ConsumerChecks();
    InlineCommandChecks();
    char report[512];
    std::snprintf(report, sizeof(report),
                  "{\"passed\":true,\"cases\":%llu,\"lowered_headers\":%llu,\"unchanged_"
                  "rejections\":%llu,\"actual_header_stores\":%zu,\"recorded_cases\":%llu,"
                  "\"recorded_headers\":%llu,\"view_edge_headers\":%llu,\"scissor_cases\":%llu,"
                  "\"inline_commands_passed\":true}\n",
                  (unsigned long long)cases, (unsigned long long)lowered,
                  (unsigned long long)rejected, patched_stores.size(),
                  (unsigned long long)recorded_cases, (unsigned long long)recorded_headers,
                  (unsigned long long)view_edge_headers, (unsigned long long)scissor_cases);
    FILE* out = argc == 2 ? std::fopen(argv[1], "wb") : stdout;
    Require(out, "Cannot open direct ring report");
    std::fputs(report, out);
    if (out != stdout)
      Require(!std::fclose(out), "Cannot close direct ring report");
    return 0;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "Direct ring: %s\n", e.what());
    return 1;
  }
}
