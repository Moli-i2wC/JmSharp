#pragma once
// SuperAllocator: compile-time frame-slot management (docs/ROADMAP.md 6.36).
//
// Frame slots are referenced by SPILL (def) / RELOAD (use) with `imm` as the
// slot number. Two mistakes were made and recorded here so they are not repeated:
//   1. LINEAR chain model (def..last_use): wrong across loop back edges -- a
//      RELOAD can read the PREVIOUS iteration's SPILL, so ranges interleave.
//   2. First-seen compaction: wrong when code RELOADs a slot that was never
//      SPILLed in straight-line order (the frame's zero default was relied on).
// Both need a real CFG. This pass builds successors from branch/jump/try
// instructions, runs backward dataflow to get live-in/live-out per instruction
// over the SET of frame slots, then colours ranges with "inverted overlap"
// priority (wider + deeper ranges -> lower/hot slot numbers).
#include <cstdint>
#include <vector>

namespace jms {
struct IRInst;

// Re-colour frame slots using CFG liveness. Returns the new slot count to use
// as fn.spill_count. Never increases the frame.
uint32_t superalloc_frame_slots(std::vector<IRInst>& code);

// Number of live ranges found (diagnostic/tests).
uint32_t superalloc_range_count(const std::vector<IRInst>& code);
} // namespace jms
