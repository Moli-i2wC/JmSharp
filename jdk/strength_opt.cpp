#include "jdk/strength_opt.h"
#include "common/jms_core.h"

#include <cstdint>
#include <vector>

namespace jms {
namespace {

constexpr uint8_t SLOT_MAX = 16;
uint8_t idx(uint8_t r) { return reg_index(r); }
bool rhs_imm(const IRInst& in) {
    if (in.opcode == IR_ICMP) return (in.flags & 0x08) != 0;
    switch (in.opcode) {
        case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
            return in.flags != 0;
        default: return false;
    }
}

IRInst inst(uint8_t op, uint8_t d, uint8_t s1, uint8_t s2, uint8_t flags,
            int64_t imm) {
    IRInst i{};
    i.opcode = op; i.dst = d; i.src1 = s1; i.src2 = s2;
    i.flags = flags; i.imm = imm;
    return i;
}

bool written_in(const std::vector<IRInst>& c, size_t lo, size_t hi, uint8_t slot) {
    for (size_t i = lo; i < hi && i < c.size(); ++i)
        if (idx(c[i].dst) == slot) return true;
    return false;
}

// Collect every slot referenced anywhere in the function.
void collect_used(const std::vector<IRInst>& c, bool used[SLOT_MAX]) {
    for (uint8_t i = 0; i < SLOT_MAX; ++i) used[i] = false;
    for (const auto& in : c) {
        auto mark = [&](uint8_t r) { uint8_t k = idx(r); if (k < SLOT_MAX) used[k] = true; };
        mark(in.dst); mark(in.src1);
        if (!rhs_imm(in)) mark(in.src2);
    }
}

// Relocate absolute jump targets after inserting `ins_before` instructions
// at original index `at`. A target t >= at shifts by +ins_before.
void relocate(std::vector<IRInst>& c, size_t at, int shift) {
    for (auto& in : c) {
        switch (in.opcode) {
            case IR_JUMP: case IR_BRANCH_TRUE: case IR_BRANCH_FALSE:
            case IR_TABLE_JUMP: case IR_DISPATCH: case IR_TRY_BEGIN:
                if (in.imm >= static_cast<int64_t>(at)) in.imm += shift;
                break;
            default: break;
        }
    }
}

} // namespace

uint32_t strength_reduce_div(std::vector<IRInst>& code) {
    if (std::getenv("JMS_NO_STRENGTH_OPT")) return 0;
    const size_t n = code.size();
    if (n < 6) return 0;

    // Exactly one backward JUMP (loop back edge).
    size_t back = n;
    for (size_t i = 0; i < n; ++i)
        if (code[i].opcode == IR_JUMP && code[i].imm >= 0 &&
            static_cast<size_t>(code[i].imm) < i) {
            if (back != n) return 0;
            back = i;
        }
    if (back == n) return 0;
    const size_t head = static_cast<size_t>(code[back].imm);
    if (head == 0 || head >= back) return 0;

    // Exactly one immediate DIV with positive constant divisor in the loop.
    size_t div_at = n;
    for (size_t i = head; i < back; ++i) {
        if (code[i].opcode == IR_DIV && rhs_imm(code[i]) && code[i].imm > 1) {
            if (div_at != n) return 0;
            div_at = i;
        }
    }
    if (div_at == n) return 0;
    const uint8_t idiv = idx(code[div_at].dst);
    const uint8_t ivar = idx(code[div_at].src1);
    const int64_t C = code[div_at].imm;

    // Induction var: written only by ADD i,i,1 inside the loop.
    size_t inc_at = n;
    for (size_t i = head; i < back; ++i) {
        const auto& in = code[i];
        if (idx(in.dst) == ivar) {
            if (!(in.opcode == IR_ADD && rhs_imm(in) && in.imm == 1 &&
                  idx(in.src1) == ivar && inc_at == n))
                return 0;
            inc_at = i;
        }
    }
    if (inc_at == n) return 0;

    // i initialised to a non-negative constant just before the loop.
    size_t init_at = n;
    int64_t init = 0;
    for (size_t k = 1; k <= 3 && init_at == n && head >= k; ++k) {
        const auto& in = code[head - k];
        if (idx(in.dst) == ivar &&
            (in.opcode == IR_MOV_IMM || in.opcode == IR_MOV_IMM64)) {
            init_at = head - k; init = in.imm;
        }
    }
    if (init_at == n || init < 0) return 0;

    // Quotient slot must not be written after the loop (it becomes q's alias).
    if (written_in(code, back, n, idiv)) return 0;

    // Three free slots: q (quotient), r (remainder), carry (ICMP result).
    bool used[SLOT_MAX];
    collect_used(code, used);
    uint8_t free[3];
    int nf = 0;
    for (uint8_t i = 0; i < SLOT_MAX && nf < 3; ++i)
        if (!used[i]) free[nf++] = i;
    if (nf < 3) return 0;
    // Slots must be REG_ARITH class to stay GPR-resident in the native
    // backend; a plain index would be treated as a spill/local slot and
    // force a memory load every iteration (killing the very gain we want).
    const uint8_t q = reg_code(REG_ARITH, free[0]);
    const uint8_t rslot = reg_code(REG_ARITH, free[1]);
    const uint8_t carry = reg_code(REG_ARITH, free[2]);

    // --- Build the transformed stream -------------------------------------
    // Step 1: seed q/r right after the i init (before the loop head).
    // Step 2: DIV i/C -> MOV_REG idiv, q.
    // Step 3: before the back edge, insert the branch-free increment:
    //   rslot = rslot + 1
    //   carry = (rslot == C)         IR_ICMP, flags=0x08|0 (EQ, immediate)
    //   q     = q + carry
    //   carry = carry - 1            (0 -> -1 all ones; 1 -> 0)
    //   rslot = rslot AND carry      (carry==1 -> 0, else unchanged)
    std::vector<IRInst> out;
    out.reserve(n + 8);
    for (size_t i = 0; i < n; ++i) {
        if (i == init_at) {
            out.push_back(inst(IR_MOV_IMM, q, 0, 0, 1, init / C));
            out.push_back(inst(IR_MOV_IMM, rslot, 0, 0, 1, init % C));
            out.push_back(code[i]);
            continue;
        }
        if (i == div_at) {
            // Keep the ORIGINAL dst byte (its class bits matter for the
            // allocator/backend); only the value source changes to q.
            out.push_back(inst(IR_MOV_REG, code[div_at].dst,
                               q, 0, 0, 0));
            continue;
        }
        if (i == back) {
            out.push_back(inst(IR_ADD, rslot, rslot, 0, 1, 1));
            out.push_back(inst(IR_ICMP, carry, rslot, 0, 0x08, C));       // ==
            out.push_back(inst(IR_ADD, q, q, carry, 0, 0));
            out.push_back(inst(IR_SUB, carry, carry, 0, 1, 1));           // carry-1
            out.push_back(inst(IR_AND, rslot, rslot, carry, 0, 0));
            out.push_back(code[i]);
            continue;
        }
        out.push_back(code[i]);
    }
    // Step 4: relocate absolute jump targets. Insertions happen at init_at
    // (+2 instructions) and at back (+5 more, so +7 after back).
    // A target t shifts by (+2 if t > init_at else 0) + (+7 if t >= back else 0).
    for (auto& in : out) {
        int64_t t = in.imm;
        switch (in.opcode) {
            case IR_JUMP: case IR_BRANCH_TRUE: case IR_BRANCH_FALSE:
            case IR_TABLE_JUMP: case IR_DISPATCH: case IR_TRY_BEGIN:
                if (t >= static_cast<int64_t>(init_at)) t += 2;
                if (t >= static_cast<int64_t>(back)) t += 5;
                in.imm = t;
                break;
            default: break;
        }
    }
    code.swap(out);
    return 1;
}

} // namespace jms
