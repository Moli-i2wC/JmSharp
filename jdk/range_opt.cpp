#include "jdk/range_opt.h"
#include "common/jms_core.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace jms {
namespace {

constexpr int     kSlots = 16;
constexpr uint8_t kNonNegFlag = 0x40;
// Bits 1..5 pack an upper-bound exponent e (8..31) meaning
// `0 <= src1 < 2^e`. Bit 7 marks the bound as valid. Both are only used
// on IR_DIV with a folded positive constant divisor; bit 0 (rhs-is-imm)
// and bit 6 (non-negative) keep their existing meaning.
constexpr uint8_t kBoundFlag  = 0x80;
constexpr uint8_t kBoundShift = 1;
constexpr uint8_t kBoundBase  = 8;

// Saturated sentinels: wide enough that any real loop bound stays inside,
// and far enough from INT64_MIN/MAX that +imm/-imm cannot wrap.
constexpr int64_t kLo = -(1LL << 60);
constexpr int64_t kHi =  (1LL << 60);

struct Iv {
    int64_t lo = kLo;
    int64_t hi = kHi;
    bool valid = false;      // false = unreachable state
};
using State = std::array<Iv, kSlots>;

Iv flat() { return Iv{kLo, kHi, true}; }

int64_t sat_add(int64_t v, int64_t c) {
    if (c > 0 && v > kHi - c) return kHi;
    if (c < 0 && v < kLo - c) return kLo;
    return v + c;
}
int64_t sat_mul(int64_t v, int64_t c) {
    if (c == 0) return 0;
    if (v == kLo || v == kHi) return c > 0 ? kHi : kLo;
    if (c > 0) {
        if (v > kHi / c) return kHi;
        if (v < kLo / c) return kLo;
    } else {
        if (v < kHi / c) return kHi;
        if (v > kLo / c) return kLo;
    }
    return v * c;
}

Iv meet(const Iv& a, const Iv& b) {
    if (!a.valid) return b;
    if (!b.valid) return a;
    return Iv{std::min(a.lo, b.lo), std::max(a.hi, b.hi), true};
}

// Threshold widening: a loop that increments by 1 each iteration would
// otherwise need one fixed-point pass per iteration of the runtime loop.
// Jumping straight to the next ICMP threshold on growth keeps the analysis
// both sound (over-approximation) and fast to converge.
int64_t widen_up(int64_t v, const std::vector<int64_t>& th) {
    for (int64_t t : th) if (t >= v) return t;
    return kHi;
}
int64_t widen_down(int64_t v, const std::vector<int64_t>& th) {
    for (auto it = th.rbegin(); it != th.rend(); ++it) if (*it <= v) return *it;
    return kLo;
}

bool merge_state(State& dst, const State& src,
                 const std::vector<int64_t>& th) {
    bool changed = false;
    for (int i = 0; i < kSlots; ++i) {
        if (!src[i].valid) continue;
        Iv m = meet(dst[i], src[i]);
        if (dst[i].valid) {
            if (m.hi > dst[i].hi) m.hi = widen_up(m.hi, th);
            if (m.lo < dst[i].lo) m.lo = widen_down(m.lo, th);
        }
        if (!dst[i].valid || m.lo != dst[i].lo || m.hi != dst[i].hi) {
            dst[i] = m;
            changed = true;
        }
    }
    return changed;
}

bool narrow(Iv& v, int64_t lo, int64_t hi) {
    if (!v.valid) return true;
    const int64_t nlo = std::max(v.lo, lo);
    const int64_t nhi = std::min(v.hi, hi);
    if (nlo > nhi) return false;   // edge is infeasible
    v.lo = nlo;
    v.hi = nhi;
    return true;
}

// Conservative abstract transfer for one instruction. Only definitions with
// a provable interval are narrowed; everything else becomes unconstrained.
State transfer(const IRInst& in, const State& st) {
    State out = st;
    const uint8_t d = reg_index(in.dst);
    if (d >= kSlots) return out;
    Iv v = flat();
    const bool imm_rhs = (in.flags & 1) != 0;
    const uint8_t s1 = reg_index(in.src1);
    const Iv a = (s1 < kSlots && st[s1].valid) ? st[s1] : flat();
    switch (in.opcode) {
        case IR_MOV_IMM: case IR_MOV_IMM64:
            v = Iv{in.imm, in.imm, true};
            break;
        case IR_MOV_REG:
            if (s1 < kSlots) v = a;
            break;
        case IR_ADD: case IR_SUB:
            if (imm_rhs) {
                const int64_t c = in.opcode == IR_ADD ? in.imm : -in.imm;
                v = Iv{sat_add(a.lo, c), sat_add(a.hi, c), true};
            }
            break;
        case IR_MUL:
            if (imm_rhs)
                v = Iv{sat_mul(a.lo, in.imm), sat_mul(a.hi, in.imm), true};
            break;
        case IR_SHL:
            if (imm_rhs && in.imm >= 0 && in.imm < 60) {
                const int64_t c = 1LL << in.imm;
                v = Iv{sat_mul(a.lo, c), sat_mul(a.hi, c), true};
            }
            break;
        case IR_DIV:
            if (imm_rhs && in.imm > 0) {
                // Truncation toward zero: widen by 1 on each side.
                v = Iv{sat_add(a.lo / in.imm, -1),
                       sat_add(a.hi / in.imm, 1), true};
            }
            break;
        case IR_MOD:
            if (imm_rhs && in.imm > 0) {
                const int64_t m = in.imm - 1;
                v = Iv{a.lo >= 0 ? 0 : -m, m, true};
            }
            break;
        case IR_ICMP:
            if ((in.flags & 7) <= 5) v = Iv{0, 1, true};
            break;
        default:
            break;
    }
    out[d] = v;
    return out;
}

int negate_rel(int rel) {
    switch (rel) {
        case 0: return 1;   // !(a == b) => a != b
        case 1: return 0;
        case 2: return 5;   // !(a <  b) => a >= b
        case 3: return 4;   // !(a <= b) => a >  b
        case 4: return 3;
        case 5: return 2;
        default: return 1;
    }
}

bool apply_cmp(State& st, uint8_t reg, int rel, int64_t imm) {
    if (reg >= kSlots || !st[reg].valid) return true;
    switch (rel) {
        case 0: return narrow(st[reg], imm, imm);
        case 2: return narrow(st[reg], kLo, sat_add(imm, -1));
        case 3: return narrow(st[reg], kLo, imm);
        case 4: return narrow(st[reg], sat_add(imm, 1), kHi);
        case 5: return narrow(st[reg], imm, kHi);
        default: return true;    // != does not narrow an interval
    }
}

// A `BRANCH_*` immediately after `ICMP reg rel imm` constrains `reg` on both
// outgoing edges. `taken` is true for the branch target, false for fallthrough.
bool branch_edge(const std::vector<IRInst>& code, size_t pc, bool taken,
                 State& st) {
    if (pc == 0) return true;
    const IRInst& br = code[pc];
    const IRInst& cmp = code[pc - 1];
    if (cmp.opcode != IR_ICMP || cmp.dst != br.src1 ||
        !(cmp.flags & 0x08) || (cmp.flags & 7) > 5)
        return true;
    const uint8_t r = reg_index(cmp.src1);
    const bool cond_true = (br.opcode == IR_BRANCH_TRUE) ? taken : !taken;
    const int rel = cond_true ? (cmp.flags & 7) : negate_rel(cmp.flags & 7);
    return apply_cmp(st, r, rel, cmp.imm);
}

} // namespace

uint32_t mark_nonnegative_mod(std::vector<IRInst>& code) {
    if (std::getenv("JMS_NO_RANGE_OPT")) return 0;

    // Forward interval analysis over the CFG. Starting from pc=0 with
    // unconstrained slots, meet at every join (lo=min, hi=max) and narrow on
    // ICMP-conditioned branch edges. Loop back-edges converge because every
    // update is monotone in the interval lattice.
    const size_t n = code.size();
    if (n == 0) return 0;
    std::vector<State> in(n);
    for (auto& s : in)
        for (auto& v : s) v = Iv{kLo, kHi, false};
    for (auto& v : in[0]) v = flat();

    // Branch-comparison constants are the widening thresholds.
    std::vector<int64_t> th;
    for (const IRInst& inst : code) {
        if (inst.opcode == IR_ICMP && (inst.flags & 0x08)) {
            th.push_back(inst.imm - 1);
            th.push_back(inst.imm);
            th.push_back(inst.imm + 1);
        }
    }
    std::sort(th.begin(), th.end());
    th.erase(std::unique(th.begin(), th.end()), th.end());
    th.erase(std::remove_if(th.begin(), th.end(),
                            [](int64_t v) { return v <= kLo || v >= kHi; }),
             th.end());

    bool changed = true;
    for (int iter = 0; iter < 64 && changed; ++iter) {
        changed = false;
        for (size_t pc = 0; pc < n; ++pc) {
            if (!in[pc][0].valid) continue;
            const IRInst& cur = code[pc];
            State out = transfer(cur, in[pc]);
            auto push = [&](int64_t to, bool has_branch, bool taken) {
                if (to < 0 || static_cast<size_t>(to) >= n) return;
                State edge = out;
                if (has_branch && !branch_edge(code, pc, taken, edge)) return;
                if (merge_state(in[static_cast<size_t>(to)], edge, th))
                    changed = true;
            };
            switch (cur.opcode) {
                case IR_JUMP:
                    push(cur.imm, false, false);
                    break;
                case IR_BRANCH_TRUE: case IR_BRANCH_FALSE:
                    push(cur.imm, true, true);
                    push(static_cast<int64_t>(pc) + 1, true, false);
                    break;
                case IR_RET: case IR_RET_VOID: case IR_TRY_EXIT:
                case IR_RAISE: case IR_AGAIN:
                case IR_TABLE_JUMP:
                    // No trusted single successor: stay conservative.
                    break;
                default:
                    push(static_cast<int64_t>(pc) + 1, false, false);
                    break;
            }
        }
    }

    uint32_t marked = 0;
    for (size_t i = 0; i < n; ++i) {
        IRInst& inst = code[i];
        if (!(inst.flags & 1) || inst.imm <= 0) continue;
        const uint8_t s = reg_index(inst.src1);
        if (s >= kSlots || !in[i][s].valid) continue;
        const Iv a = in[i][s];
        if (a.lo < 0) continue;      // non-negativity not proven
        if (inst.opcode == IR_DIV) {
            inst.flags |= kNonNegFlag;
            // A proven upper bound < 2^31 lets the x86 backend replace the
            // 6-instruction signed magic chain with a 2-instruction unsigned
            // multiply-high + shift. Encode the smallest exponent e in [8,31]
            // with a.hi < 2^e.
            if (a.hi <= 0x7FFFFFFFLL) {
                int e = kBoundBase;
                while (e < 31 && a.hi >= (1LL << e)) ++e;
                if (a.hi < (1LL << e)) {
                    inst.flags = static_cast<uint8_t>(
                        inst.flags | kBoundFlag |
                        ((e - kBoundBase) << kBoundShift));
                }
            }
            ++marked;
        } else if (inst.opcode == IR_MOD) {
            const uint64_t M = static_cast<uint64_t>(inst.imm);
            const bool mersenne = (M & (M + 1)) == 0 && M > 1;
            const bool pow2 = (M & (M - 1)) == 0 && M > 1;
            if (mersenne || pow2) {
                inst.flags |= kNonNegFlag;
                ++marked;
            }
        }
    }
    return marked;
}

} // namespace jms
