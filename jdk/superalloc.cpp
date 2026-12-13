#include "jdk/superalloc.h"
#include "common/jms_core.h"

#include <algorithm>
#include <cstddef>
#include <limits>

namespace jms {
namespace {

using Bits = std::vector<uint8_t>;   // one byte per frame slot
constexpr size_t MAX_SLOTS = 64;     // generous cap; frames never approach this

// Build CFG successors. Every instruction falls through to i+1 unless it is an
// unconditional jump / return / raise. Conditionals add their target AND fall
// through. An opcode we do not model is treated as fall-through only, which is
// conservative for liveness (it can only make MORE values look live).
void build_succ(const std::vector<IRInst>& code, std::vector<std::vector<size_t>>& succ) {
    const size_t n = code.size();
    succ.assign(n + 1, {});
    auto target = [&](int64_t imm) -> size_t {
        if (imm < 0 || static_cast<size_t>(imm) > n) return n;
        return static_cast<size_t>(imm);
    };
    for (size_t i = 0; i < n; ++i) {
        const IRInst& in = code[i];
        switch (in.opcode) {
            case IR_JUMP:
                succ[i].push_back(target(in.imm));
                break;
            case IR_BRANCH_TRUE: case IR_BRANCH_FALSE:
                succ[i].push_back(target(in.imm));
                succ[i].push_back(i + 1);
                break;
            case IR_RET: case IR_RET_VOID: case IR_RAISE:
                // no fall-through
                break;
            case IR_TRY_BEGIN:
                // catch target plus normal fall-through
                succ[i].push_back(target(in.imm));
                succ[i].push_back(i + 1);
                break;
            default:
                succ[i].push_back(i + 1);
                break;
        }
    }
    // The virtual "exit" node has no successors.
}

inline void set_bit(Bits& b, int64_t slot) {
    if (slot >= 0 && static_cast<size_t>(slot) < b.size()) b[static_cast<size_t>(slot)] = 1;
}
inline bool get_bit(const Bits& b, int64_t slot) {
    return slot >= 0 && static_cast<size_t>(slot) < b.size() && b[static_cast<size_t>(slot)];
}

// def/use of FRAME slots only.
void effects(const IRInst& in, Bits& use, Bits& def, size_t width) {
    use.assign(width, 0);
    def.assign(width, 0);
    if (in.opcode == IR_SPILL) set_bit(def, in.imm);
    else if (in.opcode == IR_RELOAD) set_bit(use, in.imm);
    // TRY_BEGIN carries a frame slot in src1: on an exception the runtime
    // writes the error code there (runtime.cpp: `spill_ref(f, h.code_slot) =
    // code`). That is an implicit DEF of the slot, invisible to a plain
    // SPILL/RELOAD scan. Missing it let a try/catch error slot (lang_errkind)
    // get coloured onto a live value -- result 7 became 1.
    else if (in.opcode == IR_TRY_BEGIN) set_bit(def, in.src1);
}

} // namespace

uint32_t superalloc_range_count(const std::vector<IRInst>& code) {
    const size_t n = code.size();
    // Find the highest slot referenced so we know the bitset width.
    size_t hi = 0;
    for (const auto& in : code) {
        if ((in.opcode == IR_SPILL || in.opcode == IR_RELOAD) && in.imm >= 0)
            hi = std::max(hi, static_cast<size_t>(in.imm) + 1);
        if (in.opcode == IR_TRY_BEGIN)
            hi = std::max(hi, static_cast<size_t>(reg_index(in.src1)) + 1);
    }
    if (hi == 0) return 0;
    hi = std::min(hi, MAX_SLOTS);

    std::vector<std::vector<size_t>> succ;
    build_succ(code, succ);
    std::vector<Bits> live_in(n + 1), live_out(n + 1);
    for (auto& b : live_in) b.assign(hi, 0);
    for (auto& b : live_out) b.assign(hi, 0);

    Bits u(hi), d(hi);
    bool changed = true;
    int guard = 0;
    while (changed && guard++ < 1000) {
        changed = false;
        for (size_t i = n; i-- > 0;) {
            Bits new_out(hi, 0);
            for (size_t s : succ[i])
                for (size_t k = 0; k < hi; ++k)
                    if (live_in[s][k]) new_out[k] = 1;
            effects(code[i], u, d, hi);
            Bits new_in(hi, 0);
            for (size_t k = 0; k < hi; ++k) new_in[k] = (u[k] || (new_out[k] && !d[k]));
            if (new_in != live_in[i] || new_out != live_out[i]) {
                live_in[i] = new_in; live_out[i] = new_out;
                changed = true;
            }
        }
    }

    // Count distinct slots that are ever live (a lower bound on colours).
    Bits ever(hi, 0);
    for (size_t i = 0; i < n; ++i)
        for (size_t k = 0; k < hi; ++k)
            if (live_in[i][k] || live_out[i][k]) ever[k] = 1;
    uint32_t count = 0;
    for (uint8_t b : ever) count += b;
    return count;
}

uint32_t superalloc_frame_slots(std::vector<IRInst>& code) {
    const size_t n = code.size();
    // ELIGIBILITY (WHITELIST): re-colour only if EVERY opcode is one whose
    // frame-slot behaviour is fully modelled (SPILL/RELOAD only). A blacklist
    // failed repeatedly -- lambda/closure, hook and FFI paths keep exposing NEW
    // implicit slot accesses, and every miss is a silent wrong answer
    // (errkind 7->1, lambda 55->48). The whitelist is sound by construction.
    for (const auto& in : code) {
        switch (in.opcode) {
            case IR_MOV_IMM: case IR_MOV_IMM64: case IR_MOV_REG:
            case IR_SPILL: case IR_RELOAD:
            case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
            case IR_NEG: case IR_AND: case IR_OR: case IR_XOR: case IR_NOT:
            case IR_SHL: case IR_SHR: case IR_ICMP: case IR_CMP:
            case IR_JUMP: case IR_BRANCH_TRUE: case IR_BRANCH_FALSE:
            case IR_RET: case IR_RET_VOID:
                continue;
            default:
                return 0;                  // ineligible: leave IR untouched
        }
    }
    size_t hi = 0;
    for (const auto& in : code) {
        if ((in.opcode == IR_SPILL || in.opcode == IR_RELOAD) && in.imm >= 0)
            hi = std::max(hi, static_cast<size_t>(in.imm) + 1);
        if (in.opcode == IR_TRY_BEGIN)
            hi = std::max(hi, static_cast<size_t>(reg_index(in.src1)) + 1);
    }
    if (hi == 0) return 8;
    hi = std::min(hi, MAX_SLOTS);

    std::vector<std::vector<size_t>> succ;
    build_succ(code, succ);
    std::vector<Bits> live_in(n + 1), live_out(n + 1);
    for (auto& b : live_in) b.assign(hi, 0);
    for (auto& b : live_out) b.assign(hi, 0);

    Bits u(hi), d(hi);
    bool changed = true;
    int guard = 0;
    while (changed && guard++ < 1000) {
        changed = false;
        for (size_t i = n; i-- > 0;) {
            Bits new_out(hi, 0);
            for (size_t s : succ[i])
                for (size_t k = 0; k < hi; ++k)
                    if (live_in[s][k]) new_out[k] = 1;
            effects(code[i], u, d, hi);
            Bits new_in(hi, 0);
            for (size_t k = 0; k < hi; ++k) new_in[k] = (u[k] || (new_out[k] && !d[k]));
            if (new_in != live_in[i] || new_out != live_out[i]) {
                live_in[i] = new_in; live_out[i] = new_out;
                changed = true;
            }
        }
    }

    // Interference graph between ORIGINAL slots: a and b interfere if there is
    // an instruction where both are live. Colour greedily in "inverted overlap"
    // order: slots live at the most instructions (widest) get the hot colours.
    std::vector<uint32_t> liveness_count(hi, 0);
    std::vector<std::vector<uint8_t>> interfere(hi, std::vector<uint8_t>(hi, 0));
    for (size_t i = 0; i <= n; ++i)
        for (size_t a = 0; a < hi; ++a) {
            if (!live_in[i][a] && !live_out[i][a]) continue;
            ++liveness_count[a];
            for (size_t b = a + 1; b < hi; ++b)
                if (live_in[i][b] || live_out[i][b]) {
                    interfere[a][b] = interfere[b][a] = 1;
                }
        }

    std::vector<uint32_t> order(hi);
    for (uint32_t i = 0; i < hi; ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
        if (liveness_count[a] != liveness_count[b]) return liveness_count[a] > liveness_count[b];
        return a < b;
    });

    std::vector<int64_t> colour(hi, -1);
    uint32_t colours = 0;
    for (uint32_t s : order) {
        std::vector<uint8_t> used(colours, 0);
        for (uint32_t t = 0; t < hi; ++t)
            if (interfere[s][t] && colour[t] >= 0) used[static_cast<size_t>(colour[t])] = 1;
        int64_t c = 0;
        while (c < static_cast<int64_t>(colours) && used[static_cast<size_t>(c)]) ++c;
        colour[s] = c;
        if (c == static_cast<int64_t>(colours)) ++colours;
    }

    // Rewrite every frame-slot reference through the colour map. Because the
    // interference graph is built from CFG liveness, values live at the same
    // time never get the same colour -- this is what the linear model missed.
    for (auto& in : code) {
        if ((in.opcode == IR_SPILL || in.opcode == IR_RELOAD) && in.imm >= 0 &&
            static_cast<size_t>(in.imm) < hi)
            in.imm = colour[static_cast<size_t>(in.imm)];
        else if (in.opcode == IR_TRY_BEGIN && reg_index(in.src1) < hi)
            // The slot occupies the low nibble; keep the class nibble intact.
            in.src1 = static_cast<uint8_t>((in.src1 & 0xF0) |
                      (colour[static_cast<size_t>(reg_index(in.src1))] & 0x0F));
    }
    return std::max<uint32_t>(8u, colours);
}

} // namespace jms
