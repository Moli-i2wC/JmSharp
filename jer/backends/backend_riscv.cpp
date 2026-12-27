#include "jer/backend_registry.h"
#include "jer/backends/riscv64.h"
#include "jer/native.h"
#include "jer/runtime.h"
#include "jer/backends/rwx.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace jms {
namespace {

using rv64::Code;

// RV64 LP64D: a0 = ctx, a1 = frame_base; s0 = ctx, s1 = frame_base across
// the function body; t0/t1/t2/t3 are scratch.
constexpr uint8_t RV_ZERO = 0, RV_RA = 1, RV_SP = 2;
constexpr uint8_t RV_S0 = 8, RV_S1 = 9;
constexpr uint8_t RV_A0 = 10, RV_A1 = 11, RV_A2 = 12, RV_A3 = 13;
constexpr uint8_t RV_T0 = 5, RV_T1 = 6, RV_T2 = 7;
constexpr uint8_t RV_T3 = 28, RV_T4 = 29, RV_T5 = 30, RV_T6 = 31;

constexpr int32_t kRegOff = static_cast<int32_t>(backend_support::kRegOff);
constexpr int32_t kResultOff = static_cast<int32_t>(offsetof(NativeContext, result));
constexpr int32_t kFullRetLoOff =
    static_cast<int32_t>(offsetof(NativeContext, full_ret_lo));
constexpr int32_t kErrorOff = static_cast<int32_t>(offsetof(NativeContext, error));
constexpr int32_t kSelfOff = static_cast<int32_t>(offsetof(NativeContext, service_self));
constexpr int32_t kStepOff = static_cast<int32_t>(offsetof(NativeContext, service_step));
constexpr int32_t kFrameLimitOff =
    static_cast<int32_t>(offsetof(NativeContext, load_desc.frame_limit));
constexpr int32_t kStackBaseOff =
    static_cast<int32_t>(offsetof(NativeContext, load_desc.stack_base));
constexpr int32_t kLDBaseOff =
    static_cast<int32_t>(offsetof(NativeContext, load_desc.blocks_base));
constexpr int32_t kBDataOff =
    static_cast<int32_t>(offsetof(MemoryPool::Block, data));
constexpr int32_t kBSizeOff =
    static_cast<int32_t>(offsetof(MemoryPool::Block, size));
constexpr int32_t kBStateOff =
    static_cast<int32_t>(offsetof(MemoryPool::Block, state));
constexpr int64_t kBlockStride = static_cast<int64_t>(sizeof(MemoryPool::Block));

// All layout offsets must fit RV64's signed 12-bit ld/sd immediate.
static_assert(kRegOff >= -2048 && kRegOff <= 2047, "RV64 kRegOff");
static_assert(kStackBaseOff >= -2048 && kStackBaseOff <= 2047, "RV64 stack_base");
static_assert(kLDBaseOff >= -2048 && kLDBaseOff <= 2047, "RV64 blocks_base");
static_assert(kBDataOff >= -2048 && kBDataOff <= 2047, "RV64 Block.data");
static_assert(kBSizeOff >= -2048 && kBSizeOff <= 2047, "RV64 Block.size");
static_assert(kBStateOff >= -2048 && kBStateOff <= 2047, "RV64 Block.state");

size_t slot_off(uint8_t slot) {
    return static_cast<size_t>(kRegOff + slot * 8);
}

uint32_t rd32(const std::vector<uint8_t>& d, size_t off) {
    if (off + 4 > d.size()) return 0;
    return static_cast<uint32_t>(d[off]) |
           (static_cast<uint32_t>(d[off + 1]) << 8) |
           (static_cast<uint32_t>(d[off + 2]) << 16) |
           (static_cast<uint32_t>(d[off + 3]) << 24);
}
uint64_t rd64(const std::vector<uint8_t>& d, size_t off) {
    if (off + 8 > d.size()) return 0;
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | d[off + size_t(i)];
    return v;
}
void emit_u64(Code& e, uint64_t v) {
    e.emit(static_cast<uint32_t>(v));
    e.emit(static_cast<uint32_t>(v >> 32));
}
void write_u64(Code& e, size_t word, uint64_t v) {
    e.w[word] = static_cast<uint32_t>(v);
    e.w[word + 1] = static_cast<uint32_t>(v >> 32);
}
// auipc + addi materialising the address of `target_word` into `rd`.
void patch_auipc(Code& e, size_t auipc_word, size_t target_word,
                 uint8_t rd = RV_T4) {
    const int64_t bytes = (static_cast<int64_t>(target_word) -
                           static_cast<int64_t>(auipc_word)) * 4;
    const uint32_t hi = uint32_t((bytes + 0x800) >> 12) & 0xFFFFFu;
    const int32_t lo = static_cast<int32_t>(bytes - (static_cast<int64_t>(hi) << 12));
    e.w[auipc_word] = rv64::auipc(rd, hi);
    e.w[auipc_word + 1] = rv64::addi(rd, rd, lo);
}

struct RvFix {
    size_t at;
    int64_t target_pc;
    bool is_j;
};

// IR slots >= 8 are variable holders: x86 keeps them in callee-saved GPRs or
// per-call frame layers, but RV64 keeps every IR slot in the single global
// ctx->regs[] array. Save the holder slots referenced by this function on the
// hardware stack in its prologue and restore them in every epilogue so an
// inline CALL / DISPATCH callee cannot clobber the caller's live holders.
uint16_t rv_holder_mask(const LoadedFunction& fn) {
    uint16_t mask = 0;
    for (const IRInst& in : fn.insts) {
        const uint8_t ops[3] = {
            static_cast<uint8_t>(reg_index(in.dst)),
            static_cast<uint8_t>(reg_index(in.src1)),
            static_cast<uint8_t>(reg_index(in.src2))
        };
        for (int k = 0; k < 3; ++k) {
            if ((k == 1) && (in.opcode == IR_DISPATCH ||
                             in.opcode == IR_POOL_ALLOC)) continue;
            if (ops[k] >= 8) mask |= static_cast<uint16_t>(1u << ops[k]);
        }
    }
    return mask;
}

// Only the C++ entry receives (ctx, frame_base) in a0/a1. Inline CALL
// targets inherit s0/s1 from their caller, so reloading them would destroy
// the live frame layer. They still save ra/s0/s1 because CALL clobbers RA.
// When holder_mask != 0 the bottom 64 bytes of the frame hold the saved
// holder slots (8 x 8 bytes, 16-byte aligned).
Code rv_prologue(bool is_entry, uint16_t holder_mask) {
    const int32_t extra = holder_mask ? 64 : 0;
    Code e;
    e.emit(rv64::addi(RV_SP, RV_SP, -(32 + extra)));
    e.emit(rv64::sd(RV_RA, RV_SP, 24 + extra));
    e.emit(rv64::sd(RV_S0, RV_SP, 16 + extra));
    e.emit(rv64::sd(RV_S1, RV_SP, 8 + extra));
    if (is_entry) {
        e.emit(rv64::addi(RV_S0, RV_A0, 0));
        e.emit(rv64::addi(RV_S1, RV_A1, 0));
    }
    int idx = 0;
    for (uint8_t i = 8; i < SLOT_COUNT; ++i) {
        if (!(holder_mask & (1u << i))) continue;
        e.emit(rv64::ld(RV_T0, RV_S0, static_cast<int32_t>(slot_off(i))));
        e.emit(rv64::sd(RV_T0, RV_SP, idx * 8));
        ++idx;
    }
    return e;
}

void rv_epilogue(Code& e, uint16_t holder_mask) {
    int idx = 0;
    for (uint8_t i = 8; i < SLOT_COUNT; ++i) {
        if (!(holder_mask & (1u << i))) continue;
        e.emit(rv64::ld(RV_T0, RV_SP, idx * 8));
        e.emit(rv64::sd(RV_T0, RV_S0, static_cast<int32_t>(slot_off(i))));
        ++idx;
    }
    const int32_t extra = holder_mask ? 64 : 0;
    e.emit(rv64::ld(RV_S1, RV_SP, 8 + extra));
    e.emit(rv64::ld(RV_S0, RV_SP, 16 + extra));
    e.emit(rv64::ld(RV_RA, RV_SP, 24 + extra));
    e.emit(rv64::addi(RV_SP, RV_SP, 32 + extra));
    e.emit(rv64::ret());
}

// Inline CALL: s1 is the current frame layer base. Check it against
// ctx->load_desc.frame_limit (matching x86/ARM64), advance by one stride,
// jal ra to the callee (patched by execute_program across the code page),
// then restore s1. a0 carries the callee's return value back to the caller.
size_t rv_inline_call(Code& e, uint32_t stride, uint32_t callee,
                      std::vector<size_t>& error_fixups,
                      std::vector<std::pair<size_t, uint32_t>>& call_patches) {
    e.emit(rv64::ld(RV_T0, RV_S0, kFrameLimitOff));
    const size_t depth_fix = e.here();
    e.emit(rv64::bgt(RV_S1, RV_T0, 0));              // s1 > frame_limit -> error
    error_fixups.push_back(depth_fix);
    e.emit(rv64::addi(RV_S1, RV_S1, static_cast<int32_t>(stride)));
    const size_t jal_word = e.here();
    e.emit(rv64::jal(RV_RA, 0));                     // patched by Executor
    call_patches.push_back({jal_word * 4, callee});  // byte offset in code
    e.emit(rv64::addi(RV_S1, RV_S1, -static_cast<int32_t>(stride)));
    return jal_word;
}

uint32_t frame_stride(const LoadedMsrt& m) {
    uint32_t stride = 8;
    for (const auto& f : m.functions)
        stride = std::max(stride, std::max<uint32_t>(f.spill_count, 1u) * 8u);
    return (stride + 7u) & ~7u;
}

void rv_load_slot(Code& e, uint8_t slot, uint8_t rd);
void rv_store_slot(Code& e, uint8_t slot, uint8_t rs);
void rv_mov_imm(Code& e, uint8_t rd, int64_t imm);

// v2 super-binding stack array: compile-time-proven bounded local array.
// Returns true when the byte offset is folded into the ld/sd immediate.
bool rv_stack_addr(Code& e, const IRInst& in) {
    e.emit(rv64::ld(RV_T3, RV_S0, kStackBaseOff));
    if (!(in.flags & 1)) {
        rv_load_slot(e, static_cast<uint8_t>(reg_index(in.src2)), RV_T0);
        e.emit(rv64::add(RV_T3, RV_T3, RV_T0));
    }
    if (in.imm >= 0 && in.imm <= 2047 && (in.imm % 8) == 0) return true;
    rv_mov_imm(e, RV_T0, in.imm);
    e.emit(rv64::add(RV_T3, RV_T3, RV_T0));
    return false;
}

// ---- Inline heap LOAD / STORE ---------------------------------------------
// Mirrors x86/ARM64 using the same ctx.load_desc + MemoryPool::Block layout
// (covered by the triple layout fingerprints). Failed checks jump to the
// fixed service call site for exact errors and FLASH reload.
// Scratch: t0=handle/result, t1=dynamic off, t2=Block*, t3=size/state,
// t4=index/need, t5=data, t6=STORE value.
void rv_heap_block(Code& e, std::vector<size_t>& fails) {
    e.emit(rv64::slli(RV_T0, RV_T0, 32));
    e.emit(rv64::srli(RV_T0, RV_T0, 32));       // t0 = low32(handle)
    const size_t zero = e.here();
    e.emit(rv64::beq(RV_T0, RV_ZERO, 0));       // handle == 0 -> slow
    fails.push_back(zero);
    e.emit(rv64::addi(RV_T4, RV_T0, -1));       // idx = handle - 1
    rv_mov_imm(e, RV_T3, kBlockStride);
    e.emit(rv64::mul(RV_T4, RV_T4, RV_T3));     // idx * sizeof(Block)
    e.emit(rv64::ld(RV_T2, RV_S0, kLDBaseOff)); // blocks_base
    e.emit(rv64::add(RV_T2, RV_T2, RV_T4));     // Block*
    e.emit(rv64::lbu(RV_T3, RV_T2, kBStateOff));
    const size_t cold = e.here();
    e.emit(rv64::bne(RV_T3, RV_ZERO, 0));       // state != RAM -> slow
    fails.push_back(cold);
}

void rv_heap_bounds(Code& e, const IRInst& in, std::vector<size_t>& fails) {
    e.emit(rv64::lw(RV_T3, RV_T2, kBSizeOff));  // t3 = Block.size (uint32)
    if (in.imm < 0) {
        e.emit(rv64::slli(RV_T4, RV_T1, 32));
        e.emit(rv64::srli(RV_T4, RV_T4, 32));   // low32(off)
        e.emit(rv64::addi(RV_T4, RV_T4, 8));    // need = off + 8 (32-bit)
    } else {
        rv_mov_imm(e, RV_T4, static_cast<int64_t>(uint32_t(in.imm + 8)));
    }
    const size_t oob = e.here();
    e.emit(rv64::bgtu(RV_T4, RV_T3, 0));        // need > size -> slow
    fails.push_back(oob);
    e.emit(rv64::ld(RV_T5, RV_T2, kBDataOff));  // data pointer
    if (in.imm < 0) e.emit(rv64::add(RV_T5, RV_T5, RV_T1));
}

bool rv_inline_heap_load(Code& e, const IRInst& in,
                         std::vector<size_t>& fails) {
    const bool dyn = (in.imm < 0);
    if (!dyn && (in.imm > 2047 || (in.imm % 8) != 0)) return false;
    rv_load_slot(e, static_cast<uint8_t>(reg_index(in.src1)), RV_T0);
    if (dyn) rv_load_slot(e, static_cast<uint8_t>(reg_index(in.src2)), RV_T1);
    rv_heap_block(e, fails);
    rv_heap_bounds(e, in, fails);
    e.emit(rv64::ld(RV_T0, RV_T5, dyn ? 0 : static_cast<int32_t>(in.imm)));
    rv_store_slot(e, static_cast<uint8_t>(reg_index(in.dst)), RV_T0);
    return true;
}

bool rv_inline_heap_store(Code& e, const IRInst& in,
                          std::vector<size_t>& fails) {
    const bool dyn = (in.imm < 0);
    if (!dyn && (in.imm > 2047 || (in.imm % 8) != 0)) return false;
    rv_load_slot(e, static_cast<uint8_t>(reg_index(in.src1)), RV_T0);
    rv_load_slot(e, static_cast<uint8_t>(reg_index(dyn ? in.dst : in.src2)),
                 RV_T6);
    if (dyn) rv_load_slot(e, static_cast<uint8_t>(reg_index(in.src2)), RV_T1);
    rv_heap_block(e, fails);
    rv_heap_bounds(e, in, fails);
    e.emit(rv64::sd(RV_T6, RV_T5, dyn ? 0 : static_cast<int32_t>(in.imm)));
    return true;
}

void rv_load_slot(Code& e, uint8_t slot, uint8_t rd = RV_T0) {
    e.emit(rv64::ld(rd, RV_S0, static_cast<int32_t>(slot_off(slot))));
}
void rv_store_slot(Code& e, uint8_t slot, uint8_t rs = RV_T0) {
    e.emit(rv64::sd(rs, RV_S0, static_cast<int32_t>(slot_off(slot))));
}
void rv_mov_imm(Code& e, uint8_t rd, int64_t imm) {
    rv64::li64(e.w, rd, RV_T2, imm);
}

// Fixed service call site (LP64D): a0=self, a1=func, a2=pc, a3=slots,
// service_step pointer in t3, called with jalr x0 (ra preserved).
size_t rv_service_call(Code& e, uint32_t func_index, uint32_t pc) {
    e.emit(rv64::ld(RV_A0, RV_S0, kSelfOff));
    rv_mov_imm(e, RV_A1, func_index);
    rv_mov_imm(e, RV_A2, pc);
    e.emit(rv64::addi(RV_A3, RV_S0, kRegOff));
    e.emit(rv64::ld(RV_T3, RV_S0, kStepOff));
    e.emit(rv64::jalr(RV_ZERO, RV_T3, 0));
    const size_t fix = e.here();
    e.emit(rv64::bne(RV_A0, RV_ZERO, 0));   // bne a0, zero, error
    return fix;
}

// ---- Inline IR_DISPATCH (phase 16) ---------------------------------------
// JmsDispatchDesc::flat[owner * JMS_DISPATCH_DI_LIMIT + di] holds the fully
// resolved impl (explicit slot, extension chain, or @Lchange default; <0 =
// missing). code_addrs[impl] is the absolute entry published by execute_rwx.
// Hot path is a flat-table load + jalr ra; cold path calls service_dispatch
// to preserve exact EK_CHANGE error text and immediate $load/$unload visibility.
constexpr int32_t kDispOff =
    static_cast<int32_t>(offsetof(NativeContext, service_dispatch));
constexpr int32_t kDispatchOff =
    static_cast<int32_t>(offsetof(NativeContext, load_desc.dispatch));
constexpr int32_t kFlatOff =
    static_cast<int32_t>(offsetof(JmsDispatchDesc, flat));
constexpr int32_t kOwnerCntOff =
    static_cast<int32_t>(offsetof(JmsDispatchDesc, owner_count));
constexpr int32_t kCodeAddrsOff =
    static_cast<int32_t>(offsetof(JmsDispatchDesc, code_addrs));
constexpr int32_t kCodeCntOff =
    static_cast<int32_t>(offsetof(JmsDispatchDesc, code_count));
static_assert(kDispOff >= -2048 && kDispOff <= 2047, "RV64 service_dispatch");
static_assert(kDispatchOff >= -2048 && kDispatchOff <= 2047, "RV64 dispatch desc");
static_assert(kFlatOff >= -2048 && kFlatOff <= 2047, "RV64 flat");
static_assert(kOwnerCntOff >= -2048 && kOwnerCntOff <= 2047, "RV64 owner_count");
static_assert(kCodeAddrsOff >= -2048 && kCodeAddrsOff <= 2047, "RV64 code_addrs");
static_assert(kCodeCntOff >= -2048 && kCodeCntOff <= 2047, "RV64 code_count");

// Input: a0 = JmsDispatchDesc*, t1 = non-negative impl.
// Depth guard, frame switch and jalr ra mirror rv_inline_call exactly.
void rv_dispatch_indirect(Code& e, uint32_t stride, uint8_t d,
                          std::vector<size_t>& fails) {
    e.emit(rv64::ld(RV_T2, RV_A0, kCodeAddrsOff));   // t2 = code_addrs
    const size_t no_addrs = e.here();
    e.emit(rv64::beq(RV_T2, RV_ZERO, 0));
    fails.push_back(no_addrs);
    e.emit(rv64::lw(RV_T3, RV_A0, kCodeCntOff));     // t3 = code_count
    const size_t bad_impl = e.here();
    e.emit(rv64::bgeu(RV_T1, RV_T3, 0));             // impl >= code_count
    fails.push_back(bad_impl);
    e.emit(rv64::slli(RV_T4, RV_T1, 3));
    e.emit(rv64::add(RV_T4, RV_T2, RV_T4));
    e.emit(rv64::ld(RV_T4, RV_T4, 0));               // t4 = target entry
    const size_t null_addr = e.here();
    e.emit(rv64::beq(RV_T4, RV_ZERO, 0));
    fails.push_back(null_addr);
    e.emit(rv64::ld(RV_T3, RV_S0, kFrameLimitOff));  // t3 = frame_limit
    const size_t depth = e.here();
    e.emit(rv64::bgt(RV_S1, RV_T3, 0));              // s1 > frame_limit
    fails.push_back(depth);
    e.emit(rv64::addi(RV_S1, RV_S1, static_cast<int32_t>(stride)));
    e.emit(rv64::jalr(RV_RA, RV_T4, 0));             // a0 = callee result
    e.emit(rv64::addi(RV_S1, RV_S1, -static_cast<int32_t>(stride)));
    e.emit(rv64::sd(RV_A0, RV_S0, static_cast<int32_t>(slot_off(d))));
}

void rv_inline_dispatch(Code& e, uint32_t stride, uint32_t owner,
                        uint32_t di, uint8_t d, uint32_t func_index,
                        uint32_t pc, std::vector<size_t>& error_fixups) {
    const int64_t flat_disp =
        (static_cast<int64_t>(owner) * JMS_DISPATCH_DI_LIMIT + di) * 4;
    std::vector<size_t> cold;
    // ---- hot path: desc->flat[owner*256 + di] ----------------------------
    e.emit(rv64::ld(RV_A0, RV_S0, kDispatchOff));    // a0 = desc
    const size_t j_fallback = e.here();
    e.emit(rv64::beq(RV_A0, RV_ZERO, 0));            // desc == 0 -> service_step
    e.emit(rv64::lw(RV_T0, RV_A0, kOwnerCntOff));    // t0 = owner_count
    rv_mov_imm(e, RV_T1, static_cast<int64_t>(owner));
    const size_t j_cold1 = e.here();
    e.emit(rv64::bgeu(RV_T1, RV_T0, 0));             // owner >= owner_count
    cold.push_back(j_cold1);
    e.emit(rv64::ld(RV_T4, RV_A0, kFlatOff));        // t4 = flat
    const size_t j_cold2 = e.here();
    e.emit(rv64::beq(RV_T4, RV_ZERO, 0));
    cold.push_back(j_cold2);
    rv_mov_imm(e, RV_T3, flat_disp);                 // clobbers t2, not t4
    e.emit(rv64::add(RV_T4, RV_T4, RV_T3));
    e.emit(rv64::lw(RV_T1, RV_T4, 0));               // sign-extended impl
    const size_t j_cold3 = e.here();
    e.emit(rv64::blt(RV_T1, RV_ZERO, 0));            // impl < 0 (missing tag)
    cold.push_back(j_cold3);
    const size_t j_have1 = e.here();
    e.emit(rv64::jal(RV_ZERO, 0));

    // ---- cold resolver: service_dispatch(self, owner, di) -> impl --------
    const size_t cold_at = e.here();
    e.emit(rv64::ld(RV_A0, RV_S0, kSelfOff));        // a0 = self
    e.emit(rv64::ld(RV_T3, RV_S0, kDispOff));        // t3 = service_dispatch
    const size_t j_no_resolver = e.here();
    e.emit(rv64::beq(RV_T3, RV_ZERO, 0));
    error_fixups.push_back(j_no_resolver);
    rv_mov_imm(e, RV_A1, static_cast<int64_t>(owner));
    rv_mov_imm(e, RV_A2, static_cast<int64_t>(di));
    e.emit(rv64::jalr(RV_RA, RV_T3, 0));             // returns impl or -1
    const size_t j_err = e.here();
    e.emit(rv64::blt(RV_A0, RV_ZERO, 0));            // impl < 0 -> EK_CHANGE
    error_fixups.push_back(j_err);
    e.emit(rv64::addi(RV_T1, RV_A0, 0));             // t1 = impl >= 0
    e.emit(rv64::ld(RV_A0, RV_S0, kDispatchOff));    // a0 = desc
    const size_t j_no_desc = e.here();
    e.emit(rv64::beq(RV_A0, RV_ZERO, 0));
    error_fixups.push_back(j_no_desc);

    // ---- depth guard + frame switch + indirect call ----------------------
    const size_t have_addr = e.here();
    rv_dispatch_indirect(e, stride, d, error_fixups);
    const size_t j_after = e.here();
    e.emit(rv64::jal(RV_ZERO, 0));

    // ---- service_step fallback (desc unavailable) -----------------------
    const size_t fallback_step = e.here();
    error_fixups.push_back(rv_service_call(
        e, func_index, static_cast<uint32_t>(pc)));
    const size_t done = e.here();

    for (size_t at : cold) e.patch_b(at, cold_at);
    e.patch_b(j_fallback, fallback_step);
    e.patch_j(j_have1, have_addr);
    e.patch_j(j_after, done);
}

bool rv_supports_opcode(uint8_t op) {
    switch (op) {
        case IR_NOP: case IR_MOV_IMM: case IR_MOV_IMM64: case IR_MOV_REG:
        case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
        case IR_AND: case IR_OR: case IR_XOR: case IR_NEG: case IR_NOT:
        case IR_SHL: case IR_SHR:
        case IR_ICMP: case IR_SPILL: case IR_RELOAD:
        case IR_JUMP: case IR_BRANCH_TRUE: case IR_BRANCH_FALSE:
        case IR_CALL: case IR_RET: case IR_RET_VOID:
        case IR_STACK_AREA: case IR_STACK_LOAD: case IR_STACK_STORE:
        case IR_ADDR_OF: case IR_POOL_ADDR: case IR_ADDR_LOAD:
        case IR_ADDR_STORE: case IR_STORE_BYTE: case IR_ENV:
        case IR_TABLE_ADD: case IR_TABLE_JUMP:
            return true;
        default:
            return false;
    }
}

std::unique_ptr<NativeFunction> rv_translate(const LoadedMsrt& m,
                                             uint32_t func_index,
                                             bool is_entry) {
    if (func_index >= m.functions.size()) return nullptr;
    const LoadedFunction& fn = m.functions[func_index];
    // Inline STORE skips the service handler's write-undo logging; functions
    // with a write-logging try must keep all STOREs on the service path.
    bool has_wundo = false;
    for (const auto& x : fn.insts)
        if (x.opcode == IR_TRY_BEGIN && (x.flags & 1)) { has_wundo = true; break; }
    const bool inline_load = !std::getenv("JMS_NO_INLINE_LOAD");
    const bool inline_store = !has_wundo && !std::getenv("JMS_NO_INLINE_STORE");

    const uint16_t holder_mask = rv_holder_mask(fn);
    Code e = rv_prologue(is_entry, holder_mask);
    std::vector<size_t> ir_word(fn.insts.size() + 1, 0);
    struct RvTableFix {
        size_t table_word;
        std::vector<uint32_t> targets;   // IR index per entry
    };
    std::vector<RvFix> branch_fixups;
    std::vector<RvTableFix> table_fixups;
    std::vector<size_t> error_fixups;
    std::vector<std::pair<size_t, uint32_t>> call_patches;

    for (uint32_t pc = 0; pc < fn.insts.size(); ++pc) {
        const IRInst& in = fn.insts[pc];
        ir_word[pc] = e.here();
        // IR slot operands carry a register-class tag in bits 4..7; mask it
        // before indexing ctx->regs (same protocol as x86/ARM64 backends).
        const uint8_t d = reg_index(in.dst);
        const uint8_t s1 = reg_index(in.src1);
        const uint8_t s2 = reg_index(in.src2);
        // ALU/dynamic DIV use `flags != 0` for an immediate rhs; ICMP uses
        // bit 3 for the immediate and bits 0..2 for the relation.
        const bool imm = (in.opcode == IR_ICMP) ? ((in.flags & 0x08) != 0)
                                                : (in.flags != 0);
        switch (in.opcode) {
            case IR_NOP:
                e.emit(rv64::addi(RV_ZERO, RV_ZERO, 0));
                break;
            case IR_MOV_IMM: case IR_MOV_IMM64:
                rv_mov_imm(e, RV_T0, in.imm);
                rv_store_slot(e, d);
                break;
            case IR_MOV_REG:
                rv_load_slot(e, s1);
                rv_store_slot(e, d);
                break;
            case IR_ADD: case IR_SUB: case IR_MUL:
            case IR_AND: case IR_OR: case IR_XOR: {
                rv_load_slot(e, s1, RV_T0);
                if (imm) rv_mov_imm(e, RV_T1, in.imm);
                else rv_load_slot(e, s2, RV_T1);
                switch (in.opcode) {
                    case IR_ADD: e.emit(rv64::add(RV_T0, RV_T0, RV_T1)); break;
                    case IR_SUB: e.emit(rv64::sub(RV_T0, RV_T0, RV_T1)); break;
                    case IR_MUL: e.emit(rv64::mul(RV_T0, RV_T0, RV_T1)); break;
                    case IR_AND: e.emit(rv64::and_(RV_T0, RV_T0, RV_T1)); break;
                    case IR_OR:  e.emit(rv64::or_(RV_T0, RV_T0, RV_T1)); break;
                    case IR_XOR: e.emit(rv64::xor_(RV_T0, RV_T0, RV_T1)); break;
                    default: break;
                }
                rv_store_slot(e, d);
                break;
            }
            case IR_DIV: case IR_MOD: {
                // Constant divisor c != 0, c != -1 cannot divide by zero or
                // overflow INT64_MIN/-1, so DIV/REM are exact over 64 bits.
                if (in.flags && in.imm != 0 && in.imm != -1) {
                    rv_load_slot(e, s1, RV_T0);
                    rv_mov_imm(e, RV_T1, in.imm);
                    e.emit(in.opcode == IR_DIV
                           ? rv64::div(RV_T0, RV_T0, RV_T1)
                           : rv64::rem(RV_T0, RV_T0, RV_T1));
                    rv_store_slot(e, d);
                    break;
                }
                // Phase 13: register divisor inline DIV/REM. JMS traps on
                // b == 0 and INT64_MIN / -1, so both go to the service cold
                // path which preserves the exact error message.
                if (!in.flags && !std::getenv("JMS_NO_INLINE_DIV")) {
                    rv_load_slot(e, s1, RV_T0);
                    rv_load_slot(e, s2, RV_T1);
                    const size_t zero = e.here();
                    e.emit(rv64::beq(RV_T1, RV_ZERO, 0));  // b == 0 -> slow
                    rv_mov_imm(e, RV_T2, INT64_MIN);
                    const size_t not_min = e.here();
                    e.emit(rv64::bne(RV_T0, RV_T2, 0));    // a != MIN -> hot
                    rv_mov_imm(e, RV_T2, -1);
                    const size_t ovf = e.here();
                    e.emit(rv64::beq(RV_T1, RV_T2, 0));    // b == -1 -> slow
                    e.patch_b(not_min, e.here());
                    e.emit(rv64::div(RV_T2, RV_T0, RV_T1));
                    if (in.opcode == IR_DIV)
                        e.emit(rv64::addi(RV_T0, RV_T2, 0));
                    else
                        e.emit(rv64::rem(RV_T0, RV_T0, RV_T1));
                    rv_store_slot(e, d);
                    const size_t skip = e.here();
                    e.emit(rv64::jal(RV_ZERO, 0));
                    const size_t slow = e.here();
                    e.patch_b(zero, slow);
                    e.patch_b(ovf, slow);
                    error_fixups.push_back(rv_service_call(
                        e, func_index, static_cast<uint32_t>(pc)));
                    e.patch_j(skip, e.here());
                    break;
                }
                error_fixups.push_back(rv_service_call(
                    e, func_index, static_cast<uint32_t>(pc)));
                break;
            }
            case IR_SHL: case IR_SHR: {
                // JMS semantics: count < 0 or >= 64 yields 0; otherwise
                // SHL is logical left and SHR is arithmetic right.
                const bool shl = (in.opcode == IR_SHL);
                rv_load_slot(e, s1, RV_T0);
                if (imm) {
                    if (in.imm < 0 || in.imm >= 64)
                        e.emit(rv64::addi(RV_T0, RV_ZERO, 0));
                    else
                        e.emit(shl ? rv64::slli(RV_T0, RV_T0,
                                                static_cast<uint8_t>(in.imm))
                                   : rv64::srai(RV_T0, RV_T0,
                                                static_cast<uint8_t>(in.imm)));
                } else {
                    rv_load_slot(e, s2, RV_T1);
                    e.emit(rv64::sltiu(RV_T2, RV_T1, 64));
                    const size_t zero_br = e.here();
                    e.emit(rv64::beq(RV_T2, RV_ZERO, 0));
                    e.emit(shl ? rv64::sllv(RV_T0, RV_T0, RV_T1)
                               : rv64::srav(RV_T0, RV_T0, RV_T1));
                    const size_t skip = e.here();
                    e.emit(rv64::jal(RV_ZERO, 0));
                    e.patch_b(zero_br, e.here());
                    e.emit(rv64::addi(RV_T0, RV_ZERO, 0));
                    e.patch_j(skip, e.here());
                }
                rv_store_slot(e, d, RV_T0);
                break;
            }
            case IR_LOAD: case IR_STORE: {
                const bool can_inline = (in.opcode == IR_LOAD) ? inline_load
                                                               : inline_store;
                std::vector<size_t> fails;
                bool ok = false;
                if (can_inline) {
                    ok = (in.opcode == IR_LOAD)
                       ? rv_inline_heap_load(e, in, fails)
                       : rv_inline_heap_store(e, in, fails);
                }
                if (ok) {
                    const size_t skip = e.here();
                    e.emit(rv64::jal(RV_ZERO, 0));
                    const size_t slow = e.here();
                    error_fixups.push_back(rv_service_call(
                        e, func_index, static_cast<uint32_t>(pc)));
                    e.patch_j(skip, e.here());
                    for (size_t at : fails) e.patch_b(at, slow);
                } else {
                    error_fixups.push_back(rv_service_call(
                        e, func_index, static_cast<uint32_t>(pc)));
                }
                break;
            }
            case IR_STACK_AREA:
                e.emit(rv64::addi(RV_ZERO, RV_ZERO, 0));
                break;
            case IR_STACK_LOAD: {
                const bool folded = rv_stack_addr(e, in);
                e.emit(rv64::ld(RV_T0, RV_T3,
                                folded ? static_cast<int32_t>(in.imm) : 0));
                rv_store_slot(e, d, RV_T0);
                break;
            }
            case IR_STACK_STORE: {
                rv_load_slot(e, d, RV_T6);
                const bool folded = rv_stack_addr(e, in);
                e.emit(rv64::sd(RV_T6, RV_T3,
                                folded ? static_cast<int32_t>(in.imm) : 0));
                break;
            }
            case IR_NEG:
                rv_load_slot(e, s1);
                e.emit(rv64::sub(RV_T0, RV_ZERO, RV_T0));
                rv_store_slot(e, d);
                break;
            case IR_NOT:
                rv_load_slot(e, s1);
                e.emit(rv64::xori(RV_T0, RV_T0, -1));
                rv_store_slot(e, d);
                break;
            case IR_ICMP: {
                rv_load_slot(e, s1, RV_T0);
                if (imm) rv_mov_imm(e, RV_T1, in.imm);
                else rv_load_slot(e, s2, RV_T1);
                switch (in.flags & 0x07) {
                    case 0:  // ==
                        e.emit(rv64::sub(RV_T0, RV_T0, RV_T1));
                        e.emit(rv64::sltiu(RV_T0, RV_T0, 1));
                        break;
                    case 1:  // !=
                        e.emit(rv64::sub(RV_T0, RV_T0, RV_T1));
                        e.emit(rv64::sltu(RV_T0, RV_ZERO, RV_T0));
                        break;
                    case 2:  // <
                        e.emit(rv64::slt(RV_T0, RV_T0, RV_T1));
                        break;
                    case 3:  // <=
                        e.emit(rv64::slt(RV_T0, RV_T1, RV_T0));
                        e.emit(rv64::xori(RV_T0, RV_T0, 1));
                        break;
                    case 4:  // >
                        e.emit(rv64::slt(RV_T0, RV_T1, RV_T0));
                        break;
                    case 5:  // >=
                        e.emit(rv64::slt(RV_T0, RV_T0, RV_T1));
                        e.emit(rv64::xori(RV_T0, RV_T0, 1));
                        break;
                    default:
                        e.emit(rv64::sub(RV_T0, RV_T0, RV_T1));
                        e.emit(rv64::sltiu(RV_T0, RV_T0, 1));
                        break;
                }
                rv_store_slot(e, d);
                break;
            }
            case IR_SPILL: case IR_RELOAD: {
                if (in.imm < 0 || in.imm > 4095) return nullptr;
                const int32_t off = static_cast<int32_t>(in.imm * 8);
                if (in.opcode == IR_SPILL) {
                    rv_load_slot(e, s1);
                    e.emit(rv64::sd(RV_T0, RV_S1, off));
                } else {
                    e.emit(rv64::ld(RV_T0, RV_S1, off));
                    rv_store_slot(e, d);
                }
                break;
            }
            case IR_TABLE_ADD: {
                // Branchless dense dispatch: dst += deltas[idx], with any
                // index outside [0,count] selecting the default delta at
                // entry `count`. The 64-bit table is embedded PC-relative in
                // the code page via auipc/addi.
                const int64_t toff = in.imm;
                if (toff < 0 || static_cast<size_t>(toff) + 8 > m.data.size())
                    return nullptr;
                const uint32_t count = rd32(m.data, static_cast<size_t>(toff));
                const uint64_t need = 8ull + (static_cast<uint64_t>(count) + 1) * 8ull;
                if (static_cast<uint64_t>(toff) + need > m.data.size())
                    return nullptr;
                std::vector<int64_t> deltas;
                deltas.reserve(count + 1);
                for (uint64_t k = 0; k <= count; ++k)
                    deltas.push_back(static_cast<int64_t>(rd64(
                        m.data, static_cast<size_t>(toff) + 8 + k * 8)));
                rv_load_slot(e, s1, RV_T0);          // t0 = idx
                rv_mov_imm(e, RV_T1, static_cast<int64_t>(count));
                const size_t oob = e.here();
                e.emit(rv64::bltu(RV_T1, RV_T0, 0)); // count < idx -> default
                const size_t in_range = e.here();
                e.emit(rv64::jal(RV_ZERO, 0));
                e.patch_b(oob, e.here());
                e.emit(rv64::addi(RV_T0, RV_T1, 0)); // idx = count
                e.patch_j(in_range, e.here());
                const size_t auipc_w = e.here();
                e.emit(rv64::auipc(RV_T4, 0));
                e.emit(rv64::addi(RV_T4, RV_T4, 0));
                const size_t skip = e.here();
                e.emit(rv64::jal(RV_ZERO, 0));
                const size_t table_w = e.here();
                for (int64_t dv : deltas) emit_u64(e, static_cast<uint64_t>(dv));
                e.patch_j(skip, e.here());
                patch_auipc(e, auipc_w, table_w);
                e.emit(rv64::slli(RV_T0, RV_T0, 3));  // idx * 8
                e.emit(rv64::add(RV_T4, RV_T4, RV_T0));
                e.emit(rv64::ld(RV_T5, RV_T4, 0));    // delta
                rv_load_slot(e, d, RV_T0);
                e.emit(rv64::add(RV_T0, RV_T0, RV_T5));
                rv_store_slot(e, d, RV_T0);
                break;
            }
            case IR_TABLE_JUMP: {
                // Dense dispatch as an RV64 indirect jump: unsigned bounds
                // check to the default IR target, then PC-relative table of
                // byte deltas to each target IR word, jumped via jalr x0.
                const int64_t toff = in.imm;
                if (toff < 0 || static_cast<size_t>(toff) + 8 > m.data.size())
                    return nullptr;
                const uint32_t count = rd32(m.data, static_cast<size_t>(toff));
                const uint32_t deflt = rd32(m.data, static_cast<size_t>(toff) + 4);
                if (static_cast<uint64_t>(toff) + 8ull +
                    static_cast<uint64_t>(count) * 4ull > m.data.size())
                    return nullptr;
                if (deflt >= fn.insts.size()) return nullptr;
                std::vector<uint32_t> targets;
                targets.reserve(count);
                for (uint32_t k = 0; k < count; ++k) {
                    const uint32_t t = rd32(m.data, static_cast<size_t>(toff) + 8 + k * 4);
                    if (t >= fn.insts.size()) return nullptr;
                    targets.push_back(t);
                }
                rv_load_slot(e, s1, RV_T0);          // t0 = idx
                rv_mov_imm(e, RV_T1, static_cast<int64_t>(count));
                const size_t oob = e.here();
                e.emit(rv64::bgeu(RV_T0, RV_T1, 0)); // idx >= count -> default
                branch_fixups.push_back({oob, static_cast<int64_t>(deflt), false});
                const size_t auipc_w = e.here();
                e.emit(rv64::auipc(RV_T6, 0));
                e.emit(rv64::addi(RV_T6, RV_T6, 0));
                const size_t skip = e.here();
                e.emit(rv64::jal(RV_ZERO, 0));
                const size_t table_w = e.here();
                for (uint32_t k = 0; k < count; ++k) emit_u64(e, 0);
                e.patch_j(skip, e.here());
                patch_auipc(e, auipc_w, table_w, RV_T6);
                table_fixups.push_back({table_w, std::move(targets)});
                e.emit(rv64::slli(RV_T0, RV_T0, 3));  // idx * 8
                e.emit(rv64::add(RV_T4, RV_T6, RV_T0));
                e.emit(rv64::ld(RV_T5, RV_T4, 0));    // byte delta
                e.emit(rv64::add(RV_T5, RV_T6, RV_T5));
                e.emit(rv64::jalr(RV_ZERO, RV_T5, 0)); // br t5
                break;
            }
            case IR_JUMP: {
                const size_t at = e.here();
                e.emit(rv64::jal(RV_ZERO, 0));
                branch_fixups.push_back({at, in.imm, true});
                break;
            }
            case IR_BRANCH_TRUE: case IR_BRANCH_FALSE: {
                rv_load_slot(e, s1);
                const size_t at = e.here();
                const bool nz = (in.opcode == IR_BRANCH_TRUE);
                e.emit(nz ? rv64::bne(RV_T0, RV_ZERO, 0)
                          : rv64::beq(RV_T0, RV_ZERO, 0));
                branch_fixups.push_back({at, in.imm, false});
                break;
            }
            case IR_CALL: {
                const uint32_t callee = static_cast<uint32_t>(in.imm);
                if (callee >= m.functions.size()) return nullptr;
                rv_inline_call(e, frame_stride(m), callee,
                               error_fixups, call_patches);
                // a0 holds the callee return value across the epilogue
                // (rv_epilogue restores s0/s1/ra/sp, never a0).
                e.emit(rv64::sd(RV_A0, RV_S0,
                                static_cast<int32_t>(slot_off(d))));
                if (in.flags & 1) {
                    e.emit(rv64::ld(RV_T0, RV_S0, kFullRetLoOff));
                    e.emit(rv64::sd(RV_T0, RV_S0,
                                    static_cast<int32_t>(slot_off(d + 1))));
                }
                break;
            }
            case IR_DISPATCH: {
                if (!std::getenv("JMS_NO_INLINE_DISPATCH")) {
                    rv_inline_dispatch(e, frame_stride(m),
                                       static_cast<uint32_t>(in.imm),
                                       static_cast<uint32_t>(in.src1), d,
                                       func_index, static_cast<uint32_t>(pc),
                                       error_fixups);
                    break;
                }
                error_fixups.push_back(rv_service_call(
                    e, func_index, static_cast<uint32_t>(pc)));
                break;
            }
            case IR_RET:
                if (in.flags & 1) {
                    rv_load_slot(e, s2, RV_T0);
                    e.emit(rv64::sd(RV_T0, RV_S0, kFullRetLoOff));
                }
                rv_load_slot(e, s1, RV_A0);
                e.emit(rv64::sd(RV_A0, RV_S0, kResultOff));
                rv_epilogue(e, holder_mask);
                break;
            case IR_RET_VOID:
                e.emit(rv64::addi(RV_A0, RV_ZERO, 0));
                e.emit(rv64::sd(RV_ZERO, RV_S0, kResultOff));
                rv_epilogue(e, holder_mask);
                break;
            default:
                // Everything else uses the exact service slow path.
                error_fixups.push_back(rv_service_call(
                    e, func_index, static_cast<uint32_t>(pc)));
                break;
        }
    }
    ir_word[fn.insts.size()] = e.here();
    for (const auto& fx : branch_fixups) {
        const size_t target = (fx.target_pc >= 0 &&
                               static_cast<size_t>(fx.target_pc) <= fn.insts.size())
                            ? ir_word[static_cast<size_t>(fx.target_pc)]
                            : ir_word[fn.insts.size()];
        if (fx.is_j) e.patch_j(fx.at, target);
        else e.patch_b(fx.at, target);
    }
    for (const auto& tf : table_fixups) {
        for (size_t k = 0; k < tf.targets.size(); ++k) {
            const int64_t bytes = (static_cast<int64_t>(ir_word[tf.targets[k]]) -
                                   static_cast<int64_t>(tf.table_word)) * 4;
            write_u64(e, tf.table_word + 2 * k, static_cast<uint64_t>(bytes));
        }
    }
    if (!error_fixups.empty()) {
        const size_t err = e.here();
        e.emit(rv64::addi(RV_T0, RV_ZERO, 2));
        e.emit(rv64::sw(RV_T0, RV_S0, kErrorOff));
        e.emit(rv64::sd(RV_ZERO, RV_S0, kResultOff));
        rv_epilogue(e, holder_mask);
        for (size_t at : error_fixups) e.patch_b(at, err);
    }

    auto nf = std::make_unique<NativeFunction>();
    nf->func_index = func_index;
    nf->code = e.bytes();
    nf->frame_slots = std::max<uint32_t>(fn.spill_count, 1);
    nf->frame_size = nf->frame_slots * backend_support::SLOT_BYTES;
    nf->call_patches = std::move(call_patches);
    nf->hash = native_code_hash(nf->code);
    return nf;
}

const JmsBackendHost* g_host = nullptr;

JmsBackendInfo make_info() {
    JmsBackendInfo info{};
    info.magic = JMS_BACKEND_ABI_MAGIC;
    info.abi_version = JMS_BACKEND_ABI_VERSION;
    info.ir_protocol_version = JMS_IR_PROTOCOL_VERSION;
    info.flags = JBF_HAS_EMITTER | JBF_FRAME_RESIDENT;
    std::memcpy(info.platform_id, "RV64", 4);
    std::memcpy(info.platform_fp, riscv_desc().platform_fp.data(), 16);
    info.translator_rev = 7;
    info.name = "riscv64/LP64D";
    info.subset_name = "RV64I/M deterministic subset";
    info.revision = "r7";
    return info;
}
const JmsBackendInfo kInfo = make_info();

int backend_init(const JmsBackendHost* host) {
    if (!host || host->abi_version != JMS_BACKEND_ABI_VERSION ||
        host->ir_protocol_version != JMS_IR_PROTOCOL_VERSION ||
        host->ir_layout_tag != JMS_IR_LAYOUT_TAG ||
        host->image_layout_tag != JMS_IMAGE_LAYOUT_TAG ||
        host->context_layout_tag != JMS_CONTEXT_LAYOUT_TAG) return 0;
    g_host = host;
    return 1;
}
const JmsBackendInfo* info() { return &kInfo; }
int supports(uint8_t op) { return rv_supports_opcode(op) ? 1 : 0; }
int needs_service(uint8_t op) {
    return backend_support::service_opcode(op) ? 1 : 0;
}
int translate(const void* msrt, uint32_t fn, int is_entry, JmsNativeCode* out) {
    auto nf = rv_translate(*static_cast<const LoadedMsrt*>(msrt), fn,
                           is_entry != 0);
    if (!nf) return 1;
    if (!nf->code.empty()) {
        out->code = static_cast<uint8_t*>(std::malloc(nf->code.size()));
        if (!out->code) return 2;
        std::memcpy(out->code, nf->code.data(), nf->code.size());
    }
    out->code_size = static_cast<uint32_t>(nf->code.size());
    out->frame_size = nf->frame_size;
    out->frame_slots = nf->frame_slots;
    out->hash = nf->hash;
    if (!nf->call_patches.empty()) {
        out->patches = static_cast<JmsCallPatch*>(
            std::malloc(nf->call_patches.size() * sizeof(JmsCallPatch)));
        if (!out->patches) { std::free(out->code); out->code = nullptr; return 2; }
        for (size_t i = 0; i < nf->call_patches.size(); ++i) {
            out->patches[i].at = static_cast<uint32_t>(nf->call_patches[i].first);
            out->patches[i].callee = nf->call_patches[i].second;
        }
        out->patch_count = static_cast<uint32_t>(nf->call_patches.size());
    }
    return 0;
}
void free_code(JmsNativeCode* c) {
    if (!c) return;
    std::free(c->code);
    std::free(c->patches);
    c->code = nullptr; c->patches = nullptr;
    c->code_size = 0; c->patch_count = 0;
}
int64_t execute(const JmsNativeCode* fn, void* ctx, void* frame_base) {
    return backend_support::execute_rwx(fn->code, fn->code_size, 0,
                                        ctx, frame_base, g_host);
}
// JAL rd=ra is PC-relative (±1 MiB); patch each call site to the callee's
// offset inside the concatenated code page.
int64_t execute_program(const JmsNativeCode* const* fns, uint32_t count,
                        uint32_t entry_index, void* ctx, void* frame_base,
                        uint32_t) {
    if (!ctx || entry_index >= count || !fns[entry_index]) return 0;
    std::vector<uint32_t> offsets(count, 0);
    std::vector<uint8_t> code;
    for (uint32_t i = 0; i < count; ++i) {
        offsets[i] = static_cast<uint32_t>(code.size());
        if (fns[i]) code.insert(code.end(), fns[i]->code,
                                fns[i]->code + fns[i]->code_size);
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (!fns[i]) continue;
        for (uint32_t k = 0; k < fns[i]->patch_count; ++k) {
            const JmsCallPatch& cp = fns[i]->patches[k];
            if (cp.callee >= count || !fns[cp.callee]) {
                if (g_host) g_host->error(g_host->host_ctx,
                                          "inline CALL target has no translated code");
                return 0;
            }
            const size_t at = offsets[i] + cp.at;
            if (at + 4 > code.size()) {
                if (g_host) g_host->error(g_host->host_ctx,
                                          "inline CALL patch outside the code page");
                return 0;
            }
            const int64_t rel = static_cast<int64_t>(offsets[cp.callee]) -
                               static_cast<int64_t>(at);
            if (!rv64::jal_fits(rel)) {
                if (g_host) g_host->error(g_host->host_ctx,
                                          "inline CALL target out of JAL range");
                return 0;
            }
            const uint32_t u = rv64::jal(RV_RA, static_cast<int32_t>(rel));
            for (int b = 0; b < 4; ++b)
                code[at + b] = static_cast<uint8_t>((u >> (8 * b)) & 0xFF);
        }
    }
    JmsContext* jctx = static_cast<JmsContext*>(ctx);
    const JmsDispatchDesc* dd = jctx->load_desc.dispatch;
    return backend_support::execute_rwx(code.data(), code.size(),
                                        offsets[entry_index], ctx, frame_base,
                                        g_host, offsets.data(), count,
                                        dd ? const_cast<void**>(dd->code_addrs)
                                           : nullptr);
}
int selftest() {
    return rv64::addi(1, 2, 3) == 0x00310093u &&
           rv64::ret() == 0x00008067u &&
           rv64::bgt(9, 8, 16) == rv64::blt(8, 9, 16) &&
           rv64::bgtu(9, 8, 16) == rv64::bltu(8, 9, 16);
}

const JmsBackendVTable kVTable = {
    &backend_init, &info, &supports, &needs_service,
    &translate, &free_code, &execute, &execute_program, &selftest
};

#ifndef JMS_BACKEND_DSO
struct Registrar {
    Registrar() { jms_backend_register_v1(&kVTable); }
} registrar;
#endif

} // namespace
} // namespace jms

#ifdef JMS_BACKEND_DSO
extern "C" JMS_BACKEND_EXPORT const jms::JmsBackendVTable* jms_backend_entry(
    uint32_t abi_version, uint32_t ir_protocol_version) {
    if (abi_version != jms::JMS_BACKEND_ABI_VERSION ||
        ir_protocol_version != jms::JMS_IR_PROTOCOL_VERSION) return nullptr;
    return &jms::kVTable;
}
#endif

extern "C" void jms_backend_link_riscv() {}
