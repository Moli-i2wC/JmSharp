#pragma once
// Compile-time range analysis (v2 "simulated runtime"): a narrow, sound
// forward analysis that proves selected integer slots are non-negative.
// When a MOD by a Mersenne constant has a proven non-negative dividend, the
// native backend can drop the signed-input handling (sar/xor/sub) from the
// Mersenne fold, shortening the dependency chain.
//
// Sound by construction: only MOV_IMM(>=0), positive-constant MUL/ADD/SHL,
// and MOD by a positive Mersenne constant propagate "non-negative". Any
// other definition of a slot clears the fact. Fixed-point iteration handles
// loop back-edges. A wrong "non-negative" would only ever cost correctness,
// so the analysis is deliberately conservative.
#include <cstdint>
#include <vector>

namespace jms {
struct IRInst;

// Marks IR_MOD instructions whose src1 is provably >= 0 by setting flag 0x40.
// Returns the number of instructions marked.
uint32_t mark_nonnegative_mod(std::vector<IRInst>& code);
} // namespace jms
