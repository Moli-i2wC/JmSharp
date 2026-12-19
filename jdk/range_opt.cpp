#include "jdk/range_opt.h"
#include "common/jms_core.h"

#include <cstdint>
#include <vector>

namespace jms {
namespace {

constexpr int    kSlots = 16;
constexpr uint8_t kNonNegFlag = 0x40;
using Bits = uint16_t;   // bit per virtual slot
constexpr Bits kAll = 0xFFFF;

bool rhs_imm(const IRInst& in) { return in.flags != 0; }

// Propagate non-negativity through one instruction. `in_[s]` is the current
// known-non-negative set; returns the set of slots DEFINED as non-negative by
// this instruction (empty if the def is unknown/negative).
Bits transfer(const IRInst& in, Bits nn) {
    auto known = [&](uint8_t r) -> bool {
        uint8_t i = reg_index(r);
        return i < kSlots && (nn & (Bits(1) << i));
    };
    Bits def = 0;
    auto setdef = [&](uint8_t r) {
        uint8_t i = reg_index(r);
        if (i < kSlots) def |= Bits(1) << i;
    };
    switch (in.opcode) {
        case IR_MOV_IMM: case IR_MOV_IMM64:
            if (in.imm >= 0) setdef(in.dst);
            break;
        case IR_MOV_REG:
            if (known(in.src1)) setdef(in.dst);
            break;
        case IR_MUL:
            if (rhs_imm(in) && in.imm > 0 && known(in.src1)) setdef(in.dst);
            break;
        case IR_ADD:
            if (rhs_imm(in) && in.imm > 0 && known(in.src1)) setdef(in.dst);
            break;
        case IR_SHL:
            if (rhs_imm(in) && in.imm >= 0 && in.imm < 63 && known(in.src1))
                setdef(in.dst);
            break;
        case IR_MOD:
            // x % M with M>0 and x>=0 -> result in [0,M), non-negative.
            if (rhs_imm(in) && in.imm > 0 && known(in.src1)) setdef(in.dst);
            break;
        case IR_DIV:
            // x / M with M>0 and x>=0 -> quotient non-negative.
            if (rhs_imm(in) && in.imm > 0 && known(in.src1)) setdef(in.dst);
            break;
        default:
            break; // any other def is unknown -> the slot's fact is killed
    }
    return def;
}

// Slots this instruction definitely overwrites (kills the fact).
Bits defs_of(const IRInst& in) {
    uint8_t i = reg_index(in.dst);
    if (i < kSlots) return Bits(1) << i;
    return 0;
}

} // namespace

uint32_t mark_nonnegative_mod(std::vector<IRInst>& code) {
    if (std::getenv("JMS_NO_RANGE_OPT")) return 0;

    // Forward fixed-point: nn_in[i] = non-negative facts at instruction i.
    const size_t n = code.size();
    std::vector<Bits> nn(n, 0);
    bool changed = true;
    for (int iter = 0; iter < 16 && changed; ++iter) {
        changed = false;
        Bits cur = 0;
        for (size_t i = 0; i < n; ++i) {
            nn[i] = cur;
            Bits def = transfer(code[i], cur);
            Bits kill = defs_of(code[i]);
            Bits next = static_cast<Bits>((cur & ~kill) | def);
            if (next != cur) { changed = true; cur = next; }
        }
    }

    uint32_t marked = 0;
    for (size_t i = 0; i < n; ++i) {
        const IRInst& in = code[i];
        if (!(in.flags & 1) || in.imm <= 0) continue;
        const uint64_t M = static_cast<uint64_t>(in.imm);
        uint8_t s = reg_index(in.src1);
        if (s >= kSlots || !(nn[i] & (Bits(1) << s))) continue;

        bool mark = false;
        if (in.opcode == IR_MOD) {
            // Both backend fast paths benefit from a proven non-negative
            // dividend: Mersenne (2^k-1) skips signed handling in the fold,
            // power of two (2^k) skips the negative-x bias correction.
            const bool mersenne = (M & (M + 1)) == 0 && M > 1;
            const bool pow2 = (M & (M - 1)) == 0 && M > 1;
            mark = mersenne || pow2;
        } else if (in.opcode == IR_DIV) {
            // div32 magic: a proven non-negative dividend skips the sign
            // handling (sar/xor/sub) and int32<->int64 sign-extension churn.
            mark = true;
        }
        if (mark) {
            code[i].flags = static_cast<uint8_t>(code[i].flags | kNonNegFlag);
            ++marked;
        }
    }
    return marked;
}

} // namespace jms
