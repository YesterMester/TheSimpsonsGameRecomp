#pragma once

#include <rex/graphics/native_gpu_calls.h>
#include <rex/graphics/native_gpu_constants.h>
#include <rex/graphics/native_gpu_direct.h>
#include <rex/graphics/native_gpu_indirect.h>
#include <rex/graphics/native_gpu_program.h>
#include <rex/graphics/native_gpu_state.h>
#include "guest_memory.h"
#include "native_gpu_memory.h"

namespace simpsons::native_gpu_calls {

// Refreshed by the existing API entry hook on this submitting thread. Keeping
// this policy local avoids an additional cvar/capability call at every store.
inline thread_local bool direct_draw_headers_enabled = false;
inline thread_local bool direct_state_headers_enabled = false;

inline bool OwnsDirectRingSpan(uint8_t* base, uint32_t device, uint32_t destination,
                              uint32_t words) {
  if (!base || (device & 3) || (destination & 3))
    return false;
  const uint64_t bytes = uint64_t(words) * 4;
  native_gpu_memory::MemoryRange dev, commands;
  if (!native_gpu_memory::BackingRange(device, 22256, dev) ||
      !native_gpu_memory::BackingRange(destination, bytes, commands) ||
      native_gpu_memory::Overlaps(dev, commands))
    return false;
  if ((*GuestToHost(base, device + 10940) & 1) || LoadGuestU32(base, device + 13216))
    return false;
  // Keep the original setup, allocation and publication. The header store can
  // lower only a complete packet in the reserved, unpublished command span.
  const uint32_t published = LoadGuestU32(base, device + 48);
  const uint32_t capacity = LoadGuestU32(base, device + 52);
  native_gpu_memory::MemoryRange ring;
  if (((published | capacity) & 3) || destination <= published ||
      uint64_t(destination) + bytes > capacity)
    return false;
  const uint32_t recorded = LoadGuestU32(base, device + 13492);
  if (recorded) {
    native_gpu_memory::MemoryRange object, owner;
    if ((recorded & 3) || !native_gpu_memory::BackingRange(recorded, 184, object) ||
        native_gpu_memory::Overlaps(object, dev) || native_gpu_memory::Overlaps(object, commands) ||
        (LoadGuestU32(base, recorded + 108) & 15) != 2)
      return false;
    const uint32_t storage = LoadGuestU32(base, recorded + 152);
    const uint32_t bytes = LoadGuestU32(base, recorded + 156);
    if (!storage || ((storage | bytes) & 3) ||
        !native_gpu_memory::BackingRange(storage, bytes, owner) ||
        native_gpu_memory::Overlaps(owner, dev) || native_gpu_memory::Overlaps(owner, object) ||
        commands.first < owner.first || commands.end > owner.end)
      return false;
    // A newly grown recording has its last published word at storage - 4.
    // Check the reserved words, allowing that cursor at a backing-view edge.
    if (!native_gpu_memory::BackingRange(published + 4, uint64_t(capacity) - published - 4, ring))
      return false;
  } else if (!native_gpu_memory::BackingRange(published, uint64_t(capacity) - published, ring)) {
    return false;
  }
  if (commands.first < ring.first || commands.end > ring.end)
    return false;
  return true;
}

inline uint32_t DirectRingDrawHeader(uint8_t* base, uint32_t device, uint32_t destination,
                                     uint32_t legacy) {
  if (!direct_draw_headers_enabled)
    return legacy;
  uint32_t header;
  if (!rex::graphics::native_gpu_direct::EncodeLegacyHeader(legacy, header) ||
      !OwnsDirectRingSpan(base, device, destination, ((legacy >> 16) & 0x3FFF) + 2))
    return legacy;
  return header;
}

// These seven writer sites emit the scalar vertex-index offset separately
// from their draw. Retain that order and operand; never absorb it into a
// predicated draw or let a skipped draw suppress the unconditional state write.
inline uint32_t DirectRingStateHeader(uint8_t* base, uint32_t device, uint32_t destination,
                                      uint32_t legacy) {
  uint32_t header;
  if (!direct_state_headers_enabled || legacy != 0x2102 ||
      !rex::graphics::native_gpu_state::EncodeHeader(0x2102, 1, header) ||
      !OwnsDirectRingSpan(base, device, destination, 2))
    return legacy;
  return header;
}

bool StateRangesEnabled();
bool DirectPacketEnabled(uint32_t capability);

inline bool DisjointGuestSpan(const native_gpu_memory::MemoryRange& commands, uint32_t address,
                              uint64_t bytes) {
  native_gpu_memory::MemoryRange other;
  return native_gpu_memory::BackingRange(address, bytes, other) &&
         !native_gpu_memory::Overlaps(commands, other);
}

inline bool OwnsInlineRingSpan(uint8_t* base, uint32_t device, uint32_t destination,
                               uint32_t words, uint32_t stack, uint32_t stack_bytes,
                               native_gpu_memory::MemoryRange& commands) {
  return OwnsDirectRingSpan(base, device, destination, words) &&
         native_gpu_memory::BackingRange(destination, 4 * words, commands) &&
         DisjointGuestSpan(commands, stack, stack_bytes);
}

// Scissors may be emitted before the first draw. Read the state capability
// independently of the policy cached by draw hooks.
inline uint32_t DirectRingScissorHeader(uint8_t* base, uint32_t device, uint32_t destination,
                                        uint32_t legacy, uint32_t stack, uint32_t stack_bytes) {
  constexpr uint32_t first = 0x2080;
  constexpr uint32_t count = 3;
  if (legacy != (((count - 1) << 16) | first) || !StateRangesEnabled())
    return legacy;
  native_gpu_memory::MemoryRange frame, commands;
  uint32_t header;
  if (!native_gpu_memory::BackingRange(stack, stack_bytes, frame) ||
      !native_gpu_memory::BackingRange(destination, (count + 1) * 4, commands) ||
      native_gpu_memory::Overlaps(frame, commands) ||
      !OwnsDirectRingSpan(base, device, destination, count + 1) ||
      !rex::graphics::native_gpu_state::EncodeHeader(first, count, header))
    return legacy;
  return header;
}

// The clear and copy helpers write five adjacent, unconditional register ranges.
// Verify all five headers before changing any of them.
inline void LowerClearSetupState(uint8_t* base, uint32_t device, uint32_t destination,
                                 uint32_t stack, uint32_t stack_bytes) {
  namespace state = rex::graphics::native_gpu_state;
  constexpr std::array<state::StateRange, 5> ranges = {
      {{0x2100, 3}, {0x2293, 1}, {0x2204, 3}, {0x2312, 1}, {0x200D, 1}}};
  native_gpu_memory::MemoryRange commands;
  if (!StateRangesEnabled() ||
      !OwnsInlineRingSpan(base, device, destination, 14, stack, stack_bytes, commands))
    return;
  std::array<uint32_t, ranges.size()> headers;
  uint32_t cursor = destination;
  for (size_t i = 0; i < ranges.size(); ++i) {
    const auto [first, count] = ranges[i];
    if (LoadGuestU32(base, cursor) != (((count - 1) << 16) | first) ||
        !state::EncodeHeader(first, count, headers[i]))
      return;
    cursor += (count + 1) * 4;
  }
  cursor = destination;
  for (size_t i = 0; i < ranges.size(); ++i) {
    StoreGuestU32(base, cursor, headers[i]);
    cursor += (ranges[i].register_count + 1) * 4;
  }
}

inline uint32_t DirectClearTargetHeader(uint8_t* base, uint32_t device, uint32_t destination,
                                        uint32_t legacy, uint32_t stack, uint32_t stack_bytes) {
  native_gpu_memory::MemoryRange commands;
  uint32_t header;
  if (legacy != 0x00012180 || !StateRangesEnabled() ||
      !OwnsInlineRingSpan(base, device, destination, 3, stack, stack_bytes, commands) ||
      !rex::graphics::native_gpu_state::EncodeHeader(0x2180, 2, header))
    return legacy;
  return header;
}

inline void LowerClearShader(uint8_t* base, uint32_t device, uint32_t destination,
                             uint32_t source, uint32_t stage, uint32_t stack) {
  namespace program = rex::graphics::native_gpu_program;
  const uint32_t words = stage ? 9 : 27;
  const uint32_t prefix = stage ? 0 : 2;
  native_gpu_memory::MemoryRange commands;
  uint32_t header;
  if (stage > 1 || destination < prefix * 4 || (source & 3) || stack < 8 ||
      !DirectPacketEnabled(program::kCapability) ||
      !OwnsInlineRingSpan(base, device, destination - prefix * 4, words + 3 + prefix, stack - 8,
                          424, commands) ||
      !DisjointGuestSpan(commands, source, words * 4) ||
      LoadGuestU32(base, destination) != (0xC0002B00u | ((words + 1) << 16)) ||
      LoadGuestU32(base, destination + 4) != stage || LoadGuestU32(base, destination + 8) != words ||
      !program::EncodeShaderHeader(words, header))
    return;
  if (!stage) {
    if (LoadGuestU32(base, destination - 8) != 0xC0003B00 ||
        LoadGuestU32(base, destination - 4) != 0x300)
      return;
    StoreGuestU32(base, destination - 8, program::kInvalidateHeader);
  }
  StoreGuestU32(base, destination, header);
}

// The descriptor loop reads the address and count after storing its header.
// Lower the completed entry before publishing it and keep its patch offsets.
inline void LowerRecordedBufferCall(uint8_t* base, uint32_t device, uint32_t destination,
                                    uint32_t legacy, uint32_t address, uint32_t count,
                                    uint32_t list, uint32_t index, uint32_t object, uint32_t stack) {
  namespace indirect = rex::graphics::native_gpu_indirect;
  native_gpu_memory::MemoryRange commands;
  if (legacy != 0xC0013F00 || !indirect::ValidateBuffer({address, count}) || (list & 3) ||
      !DirectPacketEnabled(indirect::kBufferCapability) ||
      !OwnsInlineRingSpan(base, device, destination, 3, stack, 224, commands) ||
      !DisjointGuestSpan(commands, list, (uint64_t(index) + 1) * 8) ||
      !DisjointGuestSpan(commands, object, 184) ||
      !DisjointGuestSpan(commands, 0xC0000000u + address, uint64_t(count) * 4) ||
      LoadGuestU32(base, destination) != legacy)
    return;
  StoreGuestU32(base, destination, indirect::kBufferHeader);
}

// The aligned and split float-constant writers keep their original copy and
// allocation loops when the whole flush cannot be planned in advance.
inline uint32_t DirectConstantHeader(uint8_t* base, uint32_t device, uint32_t destination,
                                     uint32_t legacy, uint32_t first, uint32_t count,
                                     uint32_t source, uint32_t stack, uint32_t stack_bytes) {
  native_gpu_memory::MemoryRange commands;
  uint32_t header;
  if ((source & 3) || !rex::graphics::native_gpu_constants::EncodeHeader(first, count, header) ||
      legacy != (((count - 1) << 16) | first) ||
      !DirectPacketEnabled(rex::graphics::native_gpu_calls::kVerticesCapability) ||
      !OwnsInlineRingSpan(base, device, destination, count + 1, stack, stack_bytes, commands) ||
      !DisjointGuestSpan(commands, source, count * 4))
    return legacy;
  return header;
}

}  // namespace simpsons::native_gpu_calls
