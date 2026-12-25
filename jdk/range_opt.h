#pragma once
// Compile-time range analysis (v2 "simulated runtime"): a narrow, sound
// forward interval analysis over the IR CFG. It proves both non-negativity
// and an upper bound for selected integer slots, meeting at joins and
// narrowing on ICMP-conditioned branch edges.
//
// Flag encoding (only for folded positive-constant DIV/MOD):
//   0x40            dividend provably >= 0 (unsigned MOD/MAGIC fast paths)
//   0x80 + bits1..5 for DIV: 0 <= dividend < 2^e, e = 8 + ((flags >> 1) & 31)
//
// Sound by construction: only MOV_IMM, MOV_REG, positive-constant ADD/SUB/
// MUL/SHL, checked DIV/MOD and ICMP branch constraints narrow an interval.
// Any other definition of a slot resets it to unconstrained. Fixed-point
// iteration handles loop back-edges; a false bound costs correctness, so the
// analysis stays deliberately conservative.
#include <cstdint>
#include <vector>

namespace jms {
struct IRInst;

// Marks IR_MOD instructions whose src1 is provably >= 0 by setting flag 0x40.
// Returns the number of instructions marked.
uint32_t mark_nonnegative_mod(std::vector<IRInst>& code);
} // namespace jms
