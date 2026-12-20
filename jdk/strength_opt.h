#pragma once
// Compile-time strength reduction: replace a loop-invariant-divisor division
// `i / C` (where i is a step-1 induction variable starting at a known value)
// with an incremental quotient counter. Removes the 3-cycle imul dependency
// chain from the inner loop (arith dimension).
//
// Emitted IR sequence (branch-free, SETcc-based carry):
//   before loop:  q = init / C ; r = init % C       (compile-time constants)
//   in loop:      use q instead of i / C
//   after i += 1: r = r + 1
//                 carry = (r == C)         -> IR_ICMP, SETcc -> 0/1
//                 q = q + carry            -> IR_ADD with bool slot as rhs
//                 r = r - carry * C        -> IR_MUL(imm C) + IR_SUB
//
// Strict pattern match (sound by construction):
//   * exactly one backward JUMP (the loop back edge)
//   * induction variable i: MOV_IMM(init) before loop, ADD i,i,1 in loop
//   * exactly one DIV d = i / C with C>1 immediate, inside the loop
//   * i is not written anywhere else in the loop
//   * two free slots exist for q and r
// Jumps are relocated after insertion (imm is an absolute IR index).
#include <cstdint>
#include <vector>

namespace jms {
struct IRInst;
// Returns number of loops rewritten.
uint32_t strength_reduce_div(std::vector<IRInst>& code);
} // namespace jms
