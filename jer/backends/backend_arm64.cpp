#include "jer/native.h"
#include "jer/runtime.h"
#include "jer/backend_registry.h"
#include "jer/backends/aarch64.h"
#include "jer/backends/rwx.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>

namespace jms {
using backend_support::frame_stride;
using backend_support::kRegOff;
using backend_support::SLOT_BYTES;

namespace {

constexpr int32_t a64ResultOff = static_cast<int32_t>(offsetof(NativeContext, result));
constexpr int32_t a64FullRetLoOff =
    static_cast<int32_t>(offsetof(NativeContext, full_ret_lo));
constexpr int32_t a64ErrorOff  = static_cast<int32_t>(offsetof(NativeContext, error));
constexpr int32_t a64SelfOff   = static_cast<int32_t>(offsetof(NativeContext, service_self));
constexpr int32_t a64StepOff   = static_cast<int32_t>(offsetof(NativeContext, service_step));
constexpr int32_t a64StackBaseOff =
    static_cast<int32_t>(offsetof(NativeContext, load_desc.stack_base));
constexpr int32_t a64LDBaseOff =
    static_cast<int32_t>(offsetof(NativeContext, load_desc.blocks_base));
constexpr int32_t a64BSizeOff =
    static_cast<int32_t>(offsetof(MemoryPool::Block, size));
constexpr int32_t a64BDataOff =
    static_cast<int32_t>(offsetof(MemoryPool::Block, data));
constexpr int32_t a64BStateOff =
    static_cast<int32_t>(offsetof(MemoryPool::Block, state));
constexpr uint64_t a64BlockStride = sizeof(MemoryPool::Block);

// x19 = ctx (callee-saved), x20 = frame base (kept for ABI parity),
// x0/x1/x2/x3 = service args / scratch. AAPCS64 requires 16-byte SP
// alignment at public interfaces and callee-saved x19/x20/x29/x30 preserved.
constexpr uint8_t A64_CTX = 19, A64_FRAME = 20;

// IR slots >= kHolderBase (8) are variable holders. On x86 they live in
// callee-saved GPRs (r14/r15) or per-call frame layers, so a callee never
// clobbers the caller's holder. ARM64 keeps every IR slot in the single
// global ctx->regs[] array, so an inline BL CALL / BLR DISPATCH would let
// the callee overwrite the caller's live r8..r15. Save the holder slots
// referenced by this function on the hardware stack in its prologue and
// restore them in every epilogue, giving the same callee-saved semantics.
uint16_t a64_holder_mask(const LoadedFunction& fn) {
    uint16_t mask = 0;
    for (const IRInst& in : fn.insts) {
        const uint8_t ops[3] = {
            static_cast<uint8_t>(reg_index(in.dst)),
            static_cast<uint8_t>(reg_index(in.src1)),
            static_cast<uint8_t>(reg_index(in.src2))
        };
        for (int k = 0; k < 3; ++k) {
            // DISPATCH.src1 holds the di immediate, POOL_ALLOC.src1 the class.
            if ((k == 1) && (in.opcode == IR_DISPATCH ||
                             in.opcode == IR_POOL_ALLOC)) continue;
            if (ops[k] >= 8) mask |= static_cast<uint16_t>(1u << ops[k]);
        }
    }
    return mask;
}

// Only the C++ entry receives (ctx, frame_base) in x0/x1. Inline BL CALL
// targets inherit x19/x20 from their caller, so reloading them would destroy
// the live context. They still save x29/x30 because BL clobbers LR.
// When holder_mask != 0 the bottom 64 bytes of the frame hold the saved
// holder slots (8 x 8 bytes, 16-byte aligned), above which sit x19/x20 and
// x29/x30.
void a64_prologue(a64::Code& e, bool is_entry, uint16_t holder_mask) {
    const int32_t extra = holder_mask ? 64 : 0;
    const int32_t base = (is_entry ? 32 : 16) + extra;
    e.emit(a64::subi(31, 31, static_cast<uint16_t>(base)));
    e.emit(a64::stp_u(29, 30, 31, base - 16));
    if (is_entry) {
        e.emit(a64::stp_u(A64_CTX, A64_FRAME, 31, extra));
        // NOTE: `add x19,x0,x0` would DOUBLE x0 (2*ctx)! A64 mov-from-reg
        // uses the zero register as second source: add x19, x0, xzr.
        e.emit(a64::addreg(A64_CTX, 0, 31));          // x19 = x0 + 0 = ctx
        e.emit(a64::addreg(A64_FRAME, 1, 31));        // x20 = x1 + 0 = frame
    }
    int idx = 0;
    for (uint8_t i = 8; i < SLOT_COUNT; ++i) {
        if (!(holder_mask & (1u << i))) continue;
        // x1 is scratch here: x0 carries the incoming argument on non-entry
        // calls and must stay intact until the callee's first IR_LOAD.
        e.emit(a64::ldr_u(1, A64_CTX, kRegOff + i * 8));
        e.emit(a64::str_u(1, 31, idx * 8));
        ++idx;
    }
}
void a64_epilogue(a64::Code& e, bool is_entry, uint16_t holder_mask) {
    int idx = 0;
    for (uint8_t i = 8; i < SLOT_COUNT; ++i) {
        if (!(holder_mask & (1u << i))) continue;
        // x0 holds the return value here; restore holders via x1.
        e.emit(a64::ldr_u(1, 31, idx * 8));
        e.emit(a64::str_u(1, A64_CTX, kRegOff + i * 8));
        ++idx;
    }
    const int32_t extra = holder_mask ? 64 : 0;
    const int32_t base = (is_entry ? 32 : 16) + extra;
    if (is_entry)
        e.emit(a64::ldp_u(A64_CTX, A64_FRAME, 31, extra));
    e.emit(a64::ldp_u(29, 30, 31, base - 16));
    e.emit(a64::addi(31, 31, static_cast<uint16_t>(base)));
    e.emit(a64::RET);
}
// Inline CALL: x20 is the current frame layer base. Check it against
// ctx->load_desc.frame_limit, advance by one stride, BL to the callee (patched
// by Executor once all functions sit in the shared code page), then restore.
// The depth check is a single compare (no memory RMW chain), matching x86.
size_t a64_inline_call(a64::Code& e, uint32_t stride, uint32_t callee,
                       std::vector<size_t>& error_fixups,
                       std::vector<std::pair<size_t, uint32_t>>& call_patches) {
    const int32_t limit_off =
        static_cast<int32_t>(offsetof(NativeContext, load_desc.frame_limit));
    e.emit(a64::ldr_u(0, A64_CTX, limit_off));        // x0 = frame_limit
    e.emit(a64::cmp_reg(A64_FRAME, 0));               // cmp x20, x0
    const size_t depth_fix = e.here();
    e.emit(a64::b_cond(12, 0));                       // b.gt error (GT=12)
    error_fixups.push_back(depth_fix);
    e.emit(a64::addi(A64_FRAME, A64_FRAME, stride));  // x20 += stride
    const size_t bl_word = e.here();
    e.emit(a64::bl_imm(0));                           // patched by Executor
    call_patches.push_back({bl_word * 4, callee});    // byte offset in code
    e.emit(a64::subi(A64_FRAME, A64_FRAME, stride));  // x20 -= stride
    return bl_word;
}
// Load a 64-bit immediate with MOVZ/MOVK (4 x 16-bit lanes).
void a64_mov64(a64::Code& e, uint8_t rd, uint64_t v) {
    int lane = 0;
    while (lane < 4 && ((v >> (lane * 16)) & 0xFFFF) == 0) ++lane;
    if (lane == 4) { e.emit(a64::movz(rd, 0, 0)); return; }
    e.emit(a64::movz(rd, static_cast<uint16_t>(v >> (lane * 16)), lane));
    for (++lane; lane < 4; ++lane) {
        const uint16_t part = static_cast<uint16_t>(v >> (lane * 16));
        if (part) e.emit(a64::movk(rd, part, lane));
    }
}
// slot i -> xN (caller chooses the scratch so two operands can coexist).
void a64_load_slot(a64::Code& e, uint8_t i, uint8_t dst = 0) {
    e.emit(a64::ldr_u(dst, A64_CTX, kRegOff + i * 8));
}
// Fixed service call site: service_step(self, func, pc, slots).
// AAPCS64: x0=self, w1=func, w2=pc, x3=slots; result in w0 (0 = ok).
// Frame-resident slots already live in ctx->regs, so NO GPR sync is needed
// before or after the call -- the service writes the same array we read.
// Returns the slot index of the `cbnz w0, error` fixup.
size_t a64_service_call(a64::Code& e, uint32_t func_index, uint32_t pc) {
    e.emit(a64::ldr_u(0, A64_CTX, a64SelfOff));        // x0 = self
    e.emit(a64::movz(1, static_cast<uint16_t>(func_index), 0, false)); // w1 = func
    e.emit(a64::movz(2, static_cast<uint16_t>(pc), 0, false));         // w2 = pc
    e.emit(a64::addi(3, A64_CTX, kRegOff));            // x3 = &ctx->regs
    e.emit(a64::ldr_u(4, A64_CTX, a64StepOff));        // x4 = service_step
    e.emit(a64::blr(4));                               // call it
    const size_t fixup = e.here();
    e.emit(a64::cbnz(0, 0, false));                    // cbnz w0, error
    return fixup;
}
// x0 -> slot i
void a64_store_slot(a64::Code& e, uint8_t i) {
    e.emit(a64::str_u(0, A64_CTX, kRegOff + i * 8));
}

uint32_t rd32(const std::vector<uint8_t>& d, size_t off) {
    if (off + 4 > d.size()) return 0;
    return static_cast<uint32_t>(d[off]) |
           (static_cast<uint32_t>(d[off + 1]) << 8) |
           (static_cast<uint32_t>(d[off + 2]) << 16) |
           (static_cast<uint32_t>(d[off + 3]) << 24);
}
int64_t rd64(const std::vector<uint8_t>& d, size_t off) {
    if (off + 8 > d.size()) return 0;
    uint64_t v = 0;
    for (int b = 0; b < 8; ++b)
        v |= static_cast<uint64_t>(d[off + static_cast<size_t>(b)]) << (8 * b);
    return static_cast<int64_t>(v);
}
void emit_u64(a64::Code& e, uint64_t v) {
    e.emit(static_cast<uint32_t>(v));
    e.emit(static_cast<uint32_t>(v >> 32));
}
void write_u64(a64::Code& e, size_t word, uint64_t v) {
    e.w[word] = static_cast<uint32_t>(v);
    e.w[word + 1] = static_cast<uint32_t>(v >> 32);
}
// Address of a compile-time-proven stack-array element into x3, using
// ctx->load_desc.stack_base (no layout change). Scratch: x0/x1. Returns
// true when `in.imm` folded into the LDR/STR imm12 scaled by 8.
bool a64_stack_addr(a64::Code& e, const IRInst& in) {
    e.emit(a64::ldr_u(3, A64_CTX, a64StackBaseOff));        // x3 = stack_base
    if (!(in.flags & 1)) {
        a64_load_slot(e, static_cast<uint8_t>(reg_index(in.src2)), 0);
        e.emit(a64::addreg(3, 3, 0));                       // x3 += byte offset
    }
    if (in.imm >= 0 && in.imm <= 32760 && (in.imm % 8) == 0) return true;
    a64_mov64(e, 1, static_cast<uint64_t>(in.imm));
    e.emit(a64::addreg(3, 3, 1));
    return false;
}

// ---- Inline heap LOAD / STORE (phase 9) -----------------------------------
// Mirrors x86's emit_inline_load/emit_inline_store using the same
// ctx.load_desc + MemoryPool::Block layout (both covered by the triple
// compile-time layout fingerprints). Any failed check jumps to the fixed
// service call site, which reports the exact error and transparently reloads
// FLASH blocks. Scratch: x0=handle/result, x1=dynamic off, x2=Block*,
// x3=size/state/stride, x4=index/need, x5=data, x6=STORE value.
bool a64_heap_desc_ok() {
    return a64LDBaseOff >= 0 && a64LDBaseOff <= 32760 && (a64LDBaseOff % 8) == 0 &&
           a64BDataOff  >= 0 && a64BDataOff  <= 32760 && (a64BDataOff  % 8) == 0 &&
           a64BSizeOff  >= 0 && a64BSizeOff  <= 4095  && (a64BSizeOff  % 4) == 0 &&
           a64BStateOff >= 0 && a64BStateOff <= 4095;
}

void a64_heap_block(a64::Code& e, std::vector<size_t>& fails) {
    e.emit(a64::addreg(4, 0, 31, false));            // w4 = low32(handle)
    e.emit(a64::cmpi(4, 0, false));                  // cmp w4, #0
    const size_t zero = e.here();
    e.emit(a64::b_cond(0, 0));                       // b.eq slow
    fails.push_back(zero);
    e.emit(a64::subi(4, 4, 1));                      // x4 = idx - 1
    a64_mov64(e, 3, a64BlockStride);                 // x3 = sizeof(Block)
    e.emit(a64::mul(4, 4, 3));                       // x4 = (idx-1)*stride
    e.emit(a64::ldr_u(2, A64_CTX, a64LDBaseOff));    // x2 = blocks_base
    e.emit(a64::addreg(2, 2, 4));                    // x2 = Block*
    e.emit(a64::ldrb_u(3, 2, a64BStateOff));         // w3 = state
    e.emit(a64::cmpi(3, 0, false));                  // cmp w3, #0 (RAM)
    const size_t cold = e.here();
    e.emit(a64::b_cond(1, 0));                       // b.ne slow
    fails.push_back(cold);
}

void a64_heap_bounds(a64::Code& e, const IRInst& in,
                     std::vector<size_t>& fails) {
    e.emit(a64::ldr_u(3, 2, a64BSizeOff, false));    // w3 = Block.size
    if (in.imm < 0) {
        e.emit(a64::addreg(4, 1, 31, false));        // w4 = low32(off)
        e.emit(a64::addi(4, 4, 8, 0, false));        // w4 = off + 8 (32-bit)
        e.emit(a64::cmp_reg_w(4, 3));                // cmp w4, w3
        const size_t at = e.here();
        e.emit(a64::b_cond(8, 0));                   // b.hi slow
        fails.push_back(at);
    } else {
        const uint32_t need = static_cast<uint32_t>(in.imm + 8);
        if (need <= 4095)
            e.emit(a64::cmpi(3, static_cast<uint16_t>(need), false));
        else {
            a64_mov64(e, 4, need);
            e.emit(a64::cmp_reg_w(3, 4));
        }
        const size_t at = e.here();
        e.emit(a64::b_cond(3, 0));                   // b.lo slow (size < need)
        fails.push_back(at);
    }
    e.emit(a64::ldr_u(5, 2, a64BDataOff));           // x5 = Block.data
}

bool a64_inline_heap_load(a64::Code& e, const IRInst& in,
                          std::vector<size_t>& fails) {
    const bool dyn = (in.imm < 0);
    if (!dyn && (in.imm > 32760 || (in.imm % 8) != 0)) return false;
    if (!a64_heap_desc_ok()) return false;
    a64_load_slot(e, static_cast<uint8_t>(reg_index(in.src1)), 0); // x0 = handle
    if (dyn) a64_load_slot(e, static_cast<uint8_t>(reg_index(in.src2)), 1);
    a64_heap_block(e, fails);
    a64_heap_bounds(e, in, fails);
    if (dyn) {
        e.emit(a64::addreg(5, 5, 1));                // x5 += off (64-bit)
        e.emit(a64::ldr_u(0, 5, 0));
    } else {
        e.emit(a64::ldr_u(0, 5, static_cast<uint32_t>(in.imm)));
    }
    a64_store_slot(e, static_cast<uint8_t>(reg_index(in.dst)));  // dst = x0
    return true;
}

bool a64_inline_heap_store(a64::Code& e, const IRInst& in,
                           std::vector<size_t>& fails) {
    const bool dyn = (in.imm < 0);
    if (!dyn && (in.imm > 32760 || (in.imm % 8) != 0)) return false;
    if (!a64_heap_desc_ok()) return false;
    a64_load_slot(e, static_cast<uint8_t>(reg_index(in.src1)), 0); // x0 = handle
    a64_load_slot(e, static_cast<uint8_t>(reg_index(dyn ? in.dst : in.src2)), 6);
    if (dyn) a64_load_slot(e, static_cast<uint8_t>(reg_index(in.src2)), 1);
    a64_heap_block(e, fails);
    a64_heap_bounds(e, in, fails);
    if (dyn) {
        e.emit(a64::addreg(5, 5, 1));
        e.emit(a64::str_u(6, 5, 0));
    } else {
        e.emit(a64::str_u(6, 5, static_cast<uint32_t>(in.imm)));
    }
    return true;
}

// ---- Inline IR_DISPATCH (phase 11) ---------------------------------------
// JmsDispatchDesc::flat[owner * JMS_DISPATCH_DI_LIMIT + di] holds the fully
// resolved impl (explicit slot, extension chain, or @Lchange default; <0 =
// missing). code_addrs[impl] is the absolute entry published by execute_rwx.
// Hot path is a flat-table load + BLR to the target function; cold path calls
// service_dispatch to preserve exact EK_CHANGE error text and immediate
// $load/$unload visibility. Scratch: x0=desc/self, w1=owner_count/impl,
// x2=flat/code_addrs, x3=limit/stride, x4=target entry.
constexpr int32_t a64DispOff =
    static_cast<int32_t>(offsetof(NativeContext, service_dispatch));
constexpr int32_t a64LimitOff =
    static_cast<int32_t>(offsetof(NativeContext, load_desc.frame_limit));
constexpr int32_t a64DispatchOff =
    static_cast<int32_t>(offsetof(NativeContext, load_desc.dispatch));
constexpr int32_t a64FlatOff =
    static_cast<int32_t>(offsetof(JmsDispatchDesc, flat));
constexpr int32_t a64OwnerCntOff =
    static_cast<int32_t>(offsetof(JmsDispatchDesc, owner_count));
constexpr int32_t a64CodeAddrsOff =
    static_cast<int32_t>(offsetof(JmsDispatchDesc, code_addrs));
constexpr int32_t a64CodeCntOff =
    static_cast<int32_t>(offsetof(JmsDispatchDesc, code_count));
static_assert(a64SelfOff >= 0 && a64SelfOff <= 32760 && a64SelfOff % 8 == 0, "A64 self offset");
static_assert(a64DispOff >= 0 && a64DispOff <= 32760 && a64DispOff % 8 == 0, "A64 dispatch fn offset");
static_assert(a64LimitOff >= 0 && a64LimitOff <= 32760 && a64LimitOff % 8 == 0, "A64 limit offset");
static_assert(a64DispatchOff >= 0 && a64DispatchOff <= 32760 && a64DispatchOff % 8 == 0, "A64 desc offset");
static_assert(a64FlatOff >= 0 && a64FlatOff <= 32760 && a64FlatOff % 8 == 0, "A64 flat offset");
static_assert(a64OwnerCntOff >= 0 && a64OwnerCntOff <= 4095 && a64OwnerCntOff % 4 == 0, "A64 owner_count offset");
static_assert(a64CodeAddrsOff >= 0 && a64CodeAddrsOff <= 32760 && a64CodeAddrsOff % 8 == 0, "A64 code_addrs offset");
static_assert(a64CodeCntOff >= 0 && a64CodeCntOff <= 4095 && a64CodeCntOff % 4 == 0, "A64 code_count offset");

// Input: x0 = JmsDispatchDesc*, w1 = non-negative impl.
// Depth guard, frame switch and BLR mirror a64_inline_call exactly. On return
// x0 holds the callee's result, written into slot `d`.
void a64_dispatch_indirect(a64::Code& e, uint32_t stride, uint8_t d,
                           std::vector<size_t>& fails) {
    e.emit(a64::ldr_u(2, 0, a64CodeAddrsOff));        // x2 = code_addrs
    const size_t no_addrs = e.here();
    e.emit(a64::cbz(2, 0));                           // b.eq err
    fails.push_back(no_addrs);
    e.emit(a64::ldr_u(3, 0, a64CodeCntOff, false));   // w3 = code_count
    e.emit(a64::cmp_reg_w(3, 1));                     // cmp w3, w1
    const size_t bad_impl = e.here();
    e.emit(a64::b_cond(9, 0));                        // b.ls err
    fails.push_back(bad_impl);
    e.emit(a64::addshift(4, 2, 1, 3));                // x4 = code_addrs + impl*8
    e.emit(a64::ldr_u(4, 4, 0));                      // x4 = target entry
    const size_t null_addr = e.here();
    e.emit(a64::cbz(4, 0));                           // b.eq err
    fails.push_back(null_addr);
    e.emit(a64::ldr_u(3, A64_CTX, a64LimitOff));      // x3 = frame_limit
    e.emit(a64::cmp_reg(A64_FRAME, 3));               // cmp x20, x3
    const size_t depth = e.here();
    e.emit(a64::b_cond(12, 0));                       // b.gt err
    fails.push_back(depth);
    e.emit(a64::addi(A64_FRAME, A64_FRAME, stride));  // x20 += stride
    e.emit(a64::blr(4));                              // x0 = callee result
    e.emit(a64::subi(A64_FRAME, A64_FRAME, stride));  // x20 -= stride
    a64_store_slot(e, d);                             // dst slot = x0
}

void a64_inline_dispatch(a64::Code& e, uint32_t stride, uint32_t owner,
                         uint32_t di, uint8_t d, uint32_t func_index,
                         uint32_t pc, std::vector<size_t>& error_fixups) {
    const uint64_t flat_disp =
        (static_cast<uint64_t>(owner) * JMS_DISPATCH_DI_LIMIT + di) * sizeof(int32_t);
    std::vector<size_t> cold;
    // ---- hot path: desc->flat[owner*256 + di] ----------------------------
    e.emit(a64::ldr_u(0, A64_CTX, a64DispatchOff));   // x0 = desc
    const size_t j_fallback = e.here();
    e.emit(a64::cbz(0, 0));                           // cbz x0, service_step
    e.emit(a64::ldr_u(1, 0, a64OwnerCntOff, false));  // w1 = owner_count
    if (owner <= 4095)
        e.emit(a64::cmpi(1, static_cast<uint16_t>(owner), false));
    else {
        a64_mov64(e, 2, owner);
        e.emit(a64::cmp_reg_w(1, 2));
    }
    const size_t j_cold1 = e.here();
    e.emit(a64::b_cond(9, 0));                        // b.ls cold
    cold.push_back(j_cold1);
    e.emit(a64::ldr_u(2, 0, a64FlatOff));             // x2 = flat
    const size_t j_cold2 = e.here();
    e.emit(a64::cbz(2, 0));                           // cbz x2, cold
    cold.push_back(j_cold2);
    if (flat_disp <= 16380 && (flat_disp % 4) == 0) {
        e.emit(a64::ldr_u(1, 2, static_cast<uint32_t>(flat_disp), false));
    } else {
        a64_mov64(e, 3, flat_disp);
        e.emit(a64::addreg(2, 2, 3));
        e.emit(a64::ldr_u(1, 2, 0, false));
    }
    const size_t j_cold3 = e.here();
    e.emit(a64::cmpi(1, 0, false));                   // cmp w1, #0
    const size_t j_cold4 = e.here();
    e.emit(a64::b_cond(11, 0));                       // b.lt cold (missing tag)
    cold.push_back(j_cold4);
    const size_t j_have1 = e.branch(&a64::b_imm);

    // ---- cold resolver: service_dispatch(self, owner, di) -> impl --------
    const size_t cold_at = e.here();
    e.emit(a64::ldr_u(0, A64_CTX, a64SelfOff));       // x0 = self
    e.emit(a64::ldr_u(3, A64_CTX, a64DispOff));       // x3 = service_dispatch
    const size_t j_no_resolver = e.here();
    e.emit(a64::cbz(3, 0));                           // cbz x3, err
    error_fixups.push_back(j_no_resolver);
    a64_mov64(e, 1, owner);                           // w1 = owner
    a64_mov64(e, 2, di);                              // w2 = di
    e.emit(a64::blr(3));                              // call resolver
    e.emit(a64::cmpi(0, 0, false));                   // cmp w0, #0
    const size_t j_err = e.here();
    e.emit(a64::b_cond(11, 0));                       // b.lt err (impl < 0)
    error_fixups.push_back(j_err);
    e.emit(a64::addreg(1, 31, 0, false));             // w1 = w0 (impl >= 0)
    e.emit(a64::ldr_u(0, A64_CTX, a64DispatchOff));   // x0 = desc
    const size_t j_no_desc = e.here();
    e.emit(a64::cbz(0, 0));                           // cbz x0, err
    error_fixups.push_back(j_no_desc);

    // ---- depth guard + frame switch + indirect call ----------------------
    const size_t have_addr = e.here();
    a64_dispatch_indirect(e, stride, d, error_fixups);
    const size_t j_after = e.branch(&a64::b_imm);

    // ---- service_step fallback (desc unavailable) -----------------------
    const size_t fallback_step = e.here();
    error_fixups.push_back(a64_service_call(e, func_index, pc));
    const size_t done = e.here();

    for (size_t at : cold) e.patch_cbz(at, cold_at);
    e.patch_cbz(j_fallback, fallback_step);
    e.patch_branch(j_have1, have_addr, a64::B_IMM);
    e.patch_branch(j_after, done, a64::B_IMM);
}

} // namespace

std::unique_ptr<NativeFunction> a64_translate(const LoadedMsrt& m,
                                              uint32_t func_index,
                                              bool is_entry) {
    const LoadedFunction& fn = m.functions[func_index];
    // Whitelist: ALU ops emitted inline, plus any op whose effect lives in
    // the service layer (pool / logic stack / DIV / MOD / LOAD / STORE ...).
    // Phase 4 added local control flow; phase 5 adds inline BL CALL and frame
    // SPILL/RELOAD; phase 6 adds SDIV/MSUB/bitops; phase 7 adds code-page
    // literal pools for TABLE_ADD / TABLE_JUMP; phase 8 adds inline stack
    // arrays and SHL/SHR; phase 9 adds inline heap LOAD/STORE; phase 11 adds
    // inline IR_DISPATCH via the runtime flat resolved table + BLR.
    auto inline_op = [](uint8_t op) {
        switch (op) {
            case IR_NOP: case IR_MOV_IMM: case IR_MOV_IMM64: case IR_MOV_REG:
            case IR_ADD: case IR_SUB: case IR_MUL: case IR_RET: case IR_RET_VOID:
            case IR_JUMP: case IR_BRANCH_TRUE: case IR_BRANCH_FALSE:
            case IR_ICMP: case IR_SPILL: case IR_RELOAD: case IR_CALL:
            case IR_AND: case IR_OR: case IR_XOR: case IR_NEG: case IR_NOT:
            case IR_SHL: case IR_SHR:
            case IR_TABLE_ADD: case IR_TABLE_JUMP:
            case IR_STACK_LOAD: case IR_STACK_STORE: case IR_STACK_AREA:
                return true;
            default: return false;
        }
    };
    // Validate jump targets up front (absolute IR indices).
    for (const auto& in : fn.insts) {
        if ((in.opcode == IR_JUMP || in.opcode == IR_BRANCH_TRUE ||
             in.opcode == IR_BRANCH_FALSE) &&
            (in.imm < 0 || static_cast<size_t>(in.imm) > fn.insts.size()))
            return nullptr;
    }
    for (const auto& in : fn.insts) {
        if (!inline_op(in.opcode) && !backend_support::service_opcode(in.opcode))
            return nullptr;   // control flow / unsupported -- template handles it
    }
    // Service calls encode func_index and pc as 16-bit MOVZ immediates;
    // inline CALL advances x20 by a 12-bit stride; slots are frame-resident.
    if (func_index > 0xFFFF || fn.insts.size() > 0xFFFF) return nullptr;
    if (frame_stride(m) > 4095) return nullptr;

    // Inline STORE skips the service handler's write-undo logging; functions
    // with a write-logging try must keep all STOREs on the service path.
    bool has_wundo = false;
    for (const auto& x : fn.insts)
        if (x.opcode == IR_TRY_BEGIN && (x.flags & 1)) { has_wundo = true; break; }
    const bool inline_load = !std::getenv("JMS_NO_INLINE_LOAD");
    const bool inline_store = !has_wundo && !std::getenv("JMS_NO_INLINE_STORE");

    const uint16_t holder_mask = a64_holder_mask(fn);
    a64::Code e;
    a64_prologue(e, is_entry, holder_mask);
    std::vector<size_t> error_fixups;
    std::vector<std::pair<size_t, uint32_t>> call_patches;
    // Phase 4: map each IR pc to the word index of its first emitted insn,
    // and collect branch slots to patch once all targets are known.
    std::vector<size_t> ir_word(fn.insts.size() + 1, 0);
    struct A64BranchFix { size_t slot; int64_t target_pc; bool is_b; bool is_cond; };
    std::vector<A64BranchFix> branch_fixups;
    // Inline literal pools for dense dispatch: each entry is a byte delta
    // from `table_word` to the first emitted word of the target IR index.
    struct A64TableFix {
        size_t table_word;
        std::vector<uint32_t> targets;   // IR index per entry
    };
    std::vector<A64TableFix> table_fixups;
    std::vector<std::pair<size_t, size_t>> adr_fixups; // ADR word -> table word
    for (uint32_t pc = 0; pc < fn.insts.size(); ++pc) {
        ir_word[pc] = e.here();
        const IRInst& in = fn.insts[pc];
        const uint8_t d = static_cast<uint8_t>(reg_index(in.dst));
        const uint8_t s1 = static_cast<uint8_t>(reg_index(in.src1));
        switch (in.opcode) {
            case IR_NOP: case IR_STACK_AREA:
                e.emit(a64::NOP);   // compile-time hint, no runtime effect
                break;
            case IR_MOV_IMM: case IR_MOV_IMM64:
                a64_mov64(e, 0, static_cast<uint64_t>(in.imm));
                a64_store_slot(e, d);
                break;
            case IR_MOV_REG:
                if (d == s1) break;   // peephole no-op marker
                a64_load_slot(e, s1);
                a64_store_slot(e, d);
                break;
            case IR_ADD: case IR_SUB: case IR_MUL: {
                a64_load_slot(e, s1);                       // x0 = src1
                if (in.flags) {                             // folded constant
                    // ADDI/SUBI take an unsigned 12-bit immediate; anything
                    // larger (or negative) must be materialised in x1.
                    if ((in.opcode == IR_ADD || in.opcode == IR_SUB) &&
                        in.imm >= 0 && in.imm <= 4095) {
                        const uint16_t imm = static_cast<uint16_t>(in.imm);
                        if (in.opcode == IR_ADD) e.emit(a64::addi(0, 0, imm));
                        else e.emit(a64::subi(0, 0, imm));
                    } else {
                        a64_mov64(e, 1, static_cast<uint64_t>(in.imm));
                        if (in.opcode == IR_ADD) e.emit(a64::addreg(0, 0, 1));
                        else if (in.opcode == IR_SUB) e.emit(a64::subreg(0, 0, 1));
                        else e.emit(a64::mul(0, 0, 1));     // 64-bit multiply
                    }
                } else {
                    a64_load_slot(e, static_cast<uint8_t>(reg_index(in.src2)), 1); // x1 = src2
                    if (in.opcode == IR_ADD) e.emit(a64::addreg(0, 0, 1));
                    else if (in.opcode == IR_SUB) e.emit(a64::subreg(0, 0, 1));
                    else e.emit(a64::mul(0, 0, 1));
                }
                a64_store_slot(e, d);
                break;
            }
            case IR_DIV: case IR_MOD: {
                // Constant divisor c != 0, c != -1 cannot divide by zero or
                // overflow INT64_MIN/-1, so SDIV (and MSUB for MOD) is exact
                // over the whole 64-bit domain.
                if (in.flags && in.imm != 0 && in.imm != -1) {
                    a64_load_slot(e, s1);                   // x0 = dividend
                    a64_mov64(e, 1, static_cast<uint64_t>(in.imm)); // x1 = c
                    e.emit(a64::sdiv(2, 0, 1));             // x2 = a / c
                    if (in.opcode == IR_DIV)
                        e.emit(a64::addreg(0, 2, 31));      // x0 = x2 + 0
                    else
                        e.emit(a64::msub(0, 2, 1, 0));      // x0 = a - q*c
                    a64_store_slot(e, d);
                    break;
                }
                // Phase 10: register divisor inline SDIV/MSUB. JMS traps on
                // b == 0 and on INT64_MIN / -1 (x86 IDIV would #DE), so both
                // go to the service cold path which preserves the exact
                // "division/modulo by zero" / "integer overflow ..." message.
                if (!in.flags && !std::getenv("JMS_NO_INLINE_DIV")) {
                    a64_load_slot(e, s1, 0);                // x0 = dividend
                    a64_load_slot(e, static_cast<uint8_t>(reg_index(in.src2)), 1);
                    std::vector<size_t> cbz_fails, cond_fails;
                    const size_t zero = e.here();
                    e.emit(a64::cbz(1, 0));                 // cbz x1, slow
                    cbz_fails.push_back(zero);
                    a64_mov64(e, 2, 0x8000000000000000ULL); // x2 = INT64_MIN
                    e.emit(a64::cmp_reg(0, 2));
                    const size_t not_min = e.here();
                    e.emit(a64::b_cond(1, 0));              // b.ne hot
                    a64_mov64(e, 3, ~0ULL);                 // x3 = -1
                    e.emit(a64::cmp_reg(1, 3));
                    const size_t ovf = e.here();
                    e.emit(a64::b_cond(0, 0));              // b.eq slow
                    cond_fails.push_back(ovf);
                    e.patch_bcond(not_min, e.here());
                    e.emit(a64::sdiv(2, 0, 1));             // x2 = a / b
                    if (in.opcode == IR_DIV)
                        e.emit(a64::addreg(0, 2, 31));      // x0 = x2
                    else
                        e.emit(a64::msub(0, 2, 1, 0));      // x0 = a - q*b
                    a64_store_slot(e, d);
                    e.emit(a64::b_imm(0));                  // skip cold arm
                    const size_t skip = e.here() - 1;
                    const size_t slow = e.here();
                    error_fixups.push_back(a64_service_call(e, func_index, pc));
                    e.patch_branch(skip, e.here(), a64::B_IMM);
                    for (size_t ws : cbz_fails) e.patch_cbz(ws, slow);
                    for (size_t ws : cond_fails) e.patch_bcond(ws, slow);
                    break;
                }
                error_fixups.push_back(a64_service_call(e, func_index, pc));
                break;
            }
            case IR_AND: case IR_OR: case IR_XOR: {
                a64_load_slot(e, s1);                       // x0 = src1
                if (in.flags) a64_mov64(e, 1, static_cast<uint64_t>(in.imm));
                else a64_load_slot(e, static_cast<uint8_t>(reg_index(in.src2)), 1);
                if (in.opcode == IR_AND)      e.emit(a64::andreg(0, 0, 1));
                else if (in.opcode == IR_OR)  e.emit(a64::orrreg(0, 0, 1));
                else                          e.emit(a64::eorreg(0, 0, 1));
                a64_store_slot(e, d);
                break;
            }
            case IR_NEG:
                a64_load_slot(e, s1);
                e.emit(a64::subreg(0, 31, 0));              // neg x0,x0
                a64_store_slot(e, d);
                break;
            case IR_NOT:
                a64_load_slot(e, s1);
                e.emit(a64::ornreg(0, 31, 0));              // mvn x0,x0
                a64_store_slot(e, d);
                break;
            case IR_RET:
                if (in.flags & 1) {
                    a64_load_slot(e, static_cast<uint8_t>(reg_index(in.src2)), 1); // x1 = lo
                    e.emit(a64::str_u(1, A64_CTX, a64FullRetLoOff));
                }
                a64_load_slot(e, s1);                       // x0 = result (hi)
                e.emit(a64::str_u(0, A64_CTX, a64ResultOff)); // ctx->result
                a64_epilogue(e, is_entry, holder_mask);
                break;
            case IR_RET_VOID:
                e.emit(a64::movz(0, 0, 0));
                e.emit(a64::str_u(0, A64_CTX, a64ResultOff));
                a64_epilogue(e, is_entry, holder_mask);
                break;
            case IR_CALL: {
                const uint32_t callee = static_cast<uint32_t>(in.imm);
                if (callee >= m.functions.size()) return nullptr;
                a64_inline_call(e, frame_stride(m), callee,
                                error_fixups, call_patches);
                // x0 still holds the callee's return value across the
                // epilogue (ldp restores x19/x20/x29/x30, never x0).
                a64_store_slot(e, d);
                if (in.flags & 1) {
                    e.emit(a64::ldr_u(1, A64_CTX, a64FullRetLoOff));
                    e.emit(a64::str_u(1, A64_CTX, kRegOff + (d + 1) * 8));
                }
                break;
            }
            case IR_DISPATCH: {
                if (!std::getenv("JMS_NO_INLINE_DISPATCH")) {
                    a64_inline_dispatch(e, frame_stride(m),
                                        static_cast<uint32_t>(in.imm),
                                        static_cast<uint32_t>(in.src1), d,
                                        func_index, pc, error_fixups);
                    break;
                }
                error_fixups.push_back(a64_service_call(e, func_index, pc));
                break;
            }
            case IR_SPILL: case IR_RELOAD: {
                // Frame slots live at [x20 + imm*8]; x20 holds frame_base
                // (set in prologue). x86 uses r12 for the same purpose.
                // Unsigned-offset LDR/STR has imm12 scaled by 8 (max 32760).
                if (in.imm < 0 || in.imm > 4095) return nullptr;
                const int32_t off = static_cast<int32_t>(in.imm * 8);
                if (in.opcode == IR_SPILL) {
                    a64_load_slot(e, s1);                   // x0 = src slot
                    e.emit(a64::str_u(0, A64_FRAME, off));  // frame[imm] = x0
                } else {
                    e.emit(a64::ldr_u(0, A64_FRAME, off));  // x0 = frame[imm]
                    a64_store_slot(e, d);                   // dst slot = x0
                }
                break;
            }
            case IR_ICMP: {
                // JMS cmp_flag: 0== 1!= 2< 3<= 4> 5>=  -> A64 cond
                static const uint8_t kCond[6] = { 0, 1, 11, 13, 12, 10 };
                const uint8_t rel = in.flags & 0x07;
                const uint8_t cond = rel < 6 ? kCond[rel] : 0;
                a64_load_slot(e, s1);                       // x0 = lhs
                if (in.flags & 0x08) {
                    // CMP immediate accepts unsigned imm12 only; larger or
                    // negative constants must go through a register.
                    if (in.imm >= 0 && in.imm <= 4095) {
                        e.emit(a64::cmpi(0, static_cast<uint16_t>(in.imm)));
                    } else {
                        a64_mov64(e, 1, static_cast<uint64_t>(in.imm));
                        e.emit(a64::cmp_reg(0, 1));
                    }
                } else {
                    a64_load_slot(e, static_cast<uint8_t>(reg_index(in.src2)), 1);
                    e.emit(a64::cmp_reg(0, 1));
                }
                e.emit(a64::cset(0, cond));                 // w0 = 0/1
                a64_store_slot(e, d);
                break;
            }
            case IR_SHL: case IR_SHR: {
                // JMS semantics: shift count < 0 or >= 64 yields 0; otherwise
                // SHL is logical left and SHR is arithmetic right.
                const bool shl = (in.opcode == IR_SHL);
                a64_load_slot(e, s1);                       // x0 = value
                if (in.flags) {
                    if (in.imm < 0 || in.imm >= 64)
                        e.emit(a64::movz(0, 0, 0));
                    else
                        e.emit(shl ? a64::lsl_imm(0, 0, static_cast<uint8_t>(in.imm))
                                   : a64::asr_imm(0, 0, static_cast<uint8_t>(in.imm)));
                } else {
                    a64_load_slot(e, static_cast<uint8_t>(reg_index(in.src2)), 1);
                    e.emit(a64::cmpi(1, 64));
                    const size_t zero_slot = e.here();
                    e.emit(a64::b_cond(2, 0));              // b.hs zero
                    e.emit(shl ? a64::lslv(0, 0, 1) : a64::asrv(0, 0, 1));
                    e.emit(a64::b_imm(0));                  // skip zero arm
                    const size_t skip_slot = e.here() - 1;
                    e.patch_bcond(zero_slot, e.here());     // b.hs -> zero arm
                    e.emit(a64::movz(0, 0, 0));
                    e.patch_branch(skip_slot, e.here(), a64::B_IMM);
                }
                a64_store_slot(e, d);
                break;
            }
            case IR_LOAD: case IR_STORE: {
                const bool can_inline = (in.opcode == IR_LOAD) ? inline_load
                                                              : inline_store;
                std::vector<size_t> fails;
                bool ok = false;
                if (can_inline) {
                    ok = (in.opcode == IR_LOAD)
                       ? a64_inline_heap_load(e, in, fails)
                       : a64_inline_heap_store(e, in, fails);
                }
                if (ok) {
                    e.emit(a64::b_imm(0));             // skip cold service arm
                    const size_t skip = e.here() - 1;
                    const size_t slow = e.here();
                    error_fixups.push_back(a64_service_call(e, func_index, pc));
                    e.patch_branch(skip, e.here(), a64::B_IMM);
                    for (size_t ws : fails) e.patch_bcond(ws, slow);
                } else {
                    error_fixups.push_back(a64_service_call(e, func_index, pc));
                }
                break;
            }
            case IR_STACK_LOAD: {
                // v2 super-binding: compile-time-proven bounded local array.
                // Same unchecked indexed access as the x86 emitter; unproven
                // cases stay on IR_LOAD/STORE with the runtime bounds check.
                const bool folded = a64_stack_addr(e, in);
                e.emit(a64::ldr_u(0, 3, folded ? static_cast<uint32_t>(in.imm) : 0));
                a64_store_slot(e, d);
                break;
            }
            case IR_STACK_STORE: {
                a64_load_slot(e, d, 2);                     // x2 = value
                const bool folded = a64_stack_addr(e, in);
                e.emit(a64::str_u(2, 3, folded ? static_cast<uint32_t>(in.imm) : 0));
                break;
            }
            case IR_TABLE_ADD: {
                // Branchless dense dispatch: dst += deltas[idx], with any
                // index outside [0,count] selecting the default delta at
                // entry `count`. The delta table is emitted as a PC-relative
                // literal pool right in the instruction stream (ADR x4), so
                // no service round-trip or absolute relocation is needed.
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
                    deltas.push_back(rd64(m.data, static_cast<size_t>(toff) + 8 + k * 8));
                a64_load_slot(e, s1);                       // x0 = idx
                if (count <= 4095) e.emit(a64::cmpi(0, count));
                else { a64_mov64(e, 1, count); e.emit(a64::cmp_reg(0, 1)); }
                e.emit(a64::b_cond(8, 0));                  // b.hi default_idx
                const size_t hi_slot = e.here() - 1;
                e.emit(a64::b_imm(0));                      // b select_done
                const size_t done_slot = e.here() - 1;
                const size_t def_idx = e.here();
                a64_mov64(e, 0, count);                     // x0 = count
                e.patch_branch(done_slot, e.here(), a64::B_IMM);
                e.patch_bcond(hi_slot, def_idx);   // keep b.hi condition
                const size_t adr_w = e.here();
                e.emit(a64::adr(4, 0));
                const size_t skip = e.branch(&a64::b_imm);
                const size_t table_word = e.here();
                for (int64_t dv : deltas) emit_u64(e, static_cast<uint64_t>(dv));
                e.patch_branch(skip, e.here(), a64::B_IMM);
                adr_fixups.push_back({adr_w, table_word});
                e.emit(a64::addshift(3, 4, 0, 3));          // x3 = table + idx*8
                e.emit(a64::ldr_u(2, 3, 0));                // x2 = delta
                a64_load_slot(e, d, 0);                     // x0 = dst
                e.emit(a64::addreg(0, 0, 2));
                a64_store_slot(e, d);
                break;
            }
            case IR_TABLE_JUMP: {
                // Dense dispatch as an AArch64 indirect branch: one unsigned
                // bounds check (negative indices wrap to >= count), then
                // ADR + LDR(byte delta) + ADD + BR. No C++ service call, no
                // per-function relocation -- just a code-page literal pool.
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
                a64_load_slot(e, s1);                       // x0 = idx
                if (count <= 4095) e.emit(a64::cmpi(0, count));
                else { a64_mov64(e, 1, count); e.emit(a64::cmp_reg(0, 1)); }
                e.emit(a64::b_cond(2, 0));                  // b.hs default
                branch_fixups.push_back({e.here() - 1, deflt, false, true});
                const size_t adr_w = e.here();
                e.emit(a64::adr(4, 0));
                const size_t skip = e.branch(&a64::b_imm);
                const size_t table_word = e.here();
                for (uint32_t k = 0; k < count; ++k) emit_u64(e, 0);
                e.patch_branch(skip, e.here(), a64::B_IMM);
                adr_fixups.push_back({adr_w, table_word});
                table_fixups.push_back({table_word, std::move(targets)});
                e.emit(a64::addshift(3, 4, 0, 3));          // x3 = table + idx*8
                e.emit(a64::ldr_u(2, 3, 0));                // x2 = byte delta
                e.emit(a64::addreg(2, 4, 2));               // x2 = table + delta
                e.emit(a64::br(2));                         // br x2
                break;
            }
            case IR_JUMP: {
                const size_t slot = e.here();
                e.emit(a64::b_imm(0));              // patched below
                branch_fixups.push_back({slot, in.imm, true, false});
                break;
            }
            case IR_BRANCH_TRUE: case IR_BRANCH_FALSE: {
                // The condition slot holds a 0/1 bool (IR_ICMP SETcc, or a
                // service-written bool). Load it into w0 and use CBZ/CBNZ.
                a64_load_slot(e, s1);               // x0 = cond (0/1)
                const size_t slot = e.here();
                const bool nz = (in.opcode == IR_BRANCH_TRUE);
                // CBZ/CBNZ operate on Wt when x=false; the bool is a byte
                // widened to 64-bit, low 32 bits are enough for 0/1.
                e.emit(nz ? a64::cbnz(0, 0, false) : a64::cbz(0, 0, false));
                branch_fixups.push_back({slot, in.imm, false, false});
                break;
            }
            default: {
                // Any remaining op is a service-layer effect. Frame-resident
                // slots already live in ctx->regs, so the service sees and
                // writes exactly the array we load from -- no sync needed.
                error_fixups.push_back(a64_service_call(e, func_index, pc));
                break;
            }
        }
    }
    // Phase 4: patch local branches. ir_word[size()] is the fall-through
    // (implicit return) word index; targets are absolute IR indices.
    ir_word[fn.insts.size()] = e.here();
    e.emit(a64::movz(0, 0, 0));
    e.emit(a64::str_u(0, A64_CTX, a64ResultOff));
    a64_epilogue(e, is_entry, holder_mask);
    for (const auto& fx : branch_fixups) {
        const size_t target = (fx.target_pc >= 0 &&
                               static_cast<size_t>(fx.target_pc) <= fn.insts.size())
                            ? ir_word[static_cast<size_t>(fx.target_pc)]
                            : ir_word[fn.insts.size()];
        if (fx.is_cond) e.patch_bcond(fx.slot, target);
        else if (fx.is_b) e.patch_branch(fx.slot, target, a64::B_IMM);
        else e.patch_cbz(fx.slot, target);
    }
    // Patch PC-relative literal pools once every IR target word is known.
    for (const auto& adr : adr_fixups) {
        const int64_t bytes = (static_cast<int64_t>(adr.second) -
                               static_cast<int64_t>(adr.first)) * 4;
        if (!a64::adr_fits(bytes)) return nullptr;   // service fallback
        e.w[adr.first] = a64::adr(4, static_cast<int32_t>(bytes));
    }
    for (const A64TableFix& tf : table_fixups) {
        for (size_t k = 0; k < tf.targets.size(); ++k) {
            const int64_t bytes = (static_cast<int64_t>(ir_word[tf.targets[k]]) -
                                   static_cast<int64_t>(tf.table_word)) * 4;
            write_u64(e, tf.table_word + 2 * k, static_cast<uint64_t>(bytes));
        }
    }

    // Cold error block: service returned non-zero OR CALL depth exceeded ->
    // ctx->error = code, result 0, then the same epilogue. All cbnz/b.gt
    // fixups land here.
    {
        const size_t err = e.here();
        // Code 2 = service reported an error (code 1 is reserved for step
        // limit); runtime_result() consults service_self->last_error for the
        // precise message. Matches x86 emit_error_return(e, 2).
        e.emit(a64::movz(0, 2, 0, false));                    // w0 = 2
        e.emit(a64::str_u(0, A64_CTX, a64ErrorOff, false));   // str w0,[x19+error]
        e.emit(a64::movz(0, 0, 0));
        e.emit(a64::str_u(0, A64_CTX, a64ResultOff));
        a64_epilogue(e, is_entry, holder_mask);
        for (size_t at : error_fixups) e.patch_cbz(at, err);
    }

    auto nf = std::make_unique<NativeFunction>();
    nf->func_index = func_index;
    nf->code = e.bytes();
    nf->frame_slots = std::max<uint32_t>(fn.spill_count, 1);
    nf->frame_size = nf->frame_slots * SLOT_BYTES;
    nf->call_patches = std::move(call_patches);
    nf->hash = native_code_hash(nf->code);
    return nf;
}

// ---------------------------------------------------------------------------
// JER backend ABI v1 plugin: AArch64 (AAPCS64), frame-resident slots
// ---------------------------------------------------------------------------
namespace {

const JmsBackendHost* g_host = nullptr;

JmsBackendInfo make_info() {
    JmsBackendInfo info{};
    info.magic = JMS_BACKEND_ABI_MAGIC;
    info.abi_version = JMS_BACKEND_ABI_VERSION;
    info.ir_protocol_version = JMS_IR_PROTOCOL_VERSION;
    info.flags = JBF_HAS_EMITTER | JBF_FRAME_RESIDENT | JBF_AARCH64;
    std::memcpy(info.platform_id, "A64_", 4);
    std::memcpy(info.platform_fp, arm64_desc().platform_fp.data(), 16);
    info.translator_rev = 42;
    info.name = "arm64/AAPCS64";
    info.subset_name = "AArch64 deterministic subset";
    info.revision = "r42";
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
int supports(uint8_t op) {
    // Mirrors the phase-6 inline subset; anything else stays TRACK_UNRESOLVED.
    switch (op) {
        case IR_NOP: case IR_MOV_IMM: case IR_MOV_IMM64: case IR_MOV_REG:
        case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
        case IR_AND: case IR_OR: case IR_XOR: case IR_NEG: case IR_NOT:
        case IR_SHL: case IR_SHR:
        case IR_RET: case IR_RET_VOID:
        case IR_JUMP: case IR_BRANCH_TRUE: case IR_BRANCH_FALSE:
        case IR_ICMP: case IR_SPILL: case IR_RELOAD: case IR_CALL:
        case IR_TABLE_ADD: case IR_TABLE_JUMP:
        case IR_STACK_LOAD: case IR_STACK_STORE: case IR_STACK_AREA:
        case IR_LOAD: case IR_STORE:
            return 1;
        default:
            return backend_support::service_opcode(op) ? 1 : 0;
    }
}
int needs_service(uint8_t op) {
    return backend_support::service_opcode(op) ? 1 : 0;
}

int translate(const void* msrt, uint32_t fn, int is_entry, JmsNativeCode* out) {
    auto nf = a64_translate(*static_cast<const LoadedMsrt*>(msrt), fn, is_entry != 0);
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
    std::free(c->code); std::free(c->patches);
    c->code = nullptr; c->patches = nullptr;
    c->code_size = 0; c->patch_count = 0;
}
int64_t execute(const JmsNativeCode* fn, void* ctx, void* frame_base) {
    return backend_support::execute_rwx(fn->code, fn->code_size, 0,
                                        ctx, frame_base, g_host);
}

// AArch64 BL imm26 is word-relative from the BL's own address.
int64_t execute_program(const JmsNativeCode* const* funcs, uint32_t count,
                        uint32_t entry_index, void* ctx, void* frame_base,
                        uint32_t /*frame_stride*/) {
    if (!ctx || entry_index >= count || !funcs[entry_index]) return 0;
    std::vector<uint32_t> offsets(count, 0);
    std::vector<uint8_t> code;
    for (uint32_t i = 0; i < count; ++i) {
        offsets[i] = static_cast<uint32_t>(code.size());
        if (funcs[i]) code.insert(code.end(), funcs[i]->code,
                                  funcs[i]->code + funcs[i]->code_size);
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (!funcs[i]) continue;
        for (uint32_t k = 0; k < funcs[i]->patch_count; ++k) {
            const JmsCallPatch& cp = funcs[i]->patches[k];
            if (cp.callee >= count || !funcs[cp.callee]) {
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
            const int64_t words = (static_cast<int64_t>(offsets[cp.callee]) -
                                   static_cast<int64_t>(at)) / 4;
            const uint32_t u = a64::bl_imm(static_cast<int32_t>(words));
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

bool a64_encoder_selftest() {
    struct Case { uint32_t got, exp; const char* name; };
    const Case cases[] = {
        { a64::movz(0, 1),        0xD2800020u, "movz x0,#1" },
        { a64::movz(1, 0x1234),   0xD2824681u, "movz x1,#0x1234" },
        { a64::movk(0, 1, 1),     0xF2A00020u, "movk x0,#1,hw1" },
        { a64::addi(0, 1, 8),     0x91002020u, "add x0,x1,#8" },
        { a64::subi(2, 2, 1),     0xD1000442u, "sub x2,x2,#1" },
        { a64::cmpi(0, 7),        0xF1001C1Fu, "cmp x0,#7" },
        { a64::addreg(0, 1, 2),   0x8B020020u, "add x0,x1,x2" },
        { a64::subreg(0, 1, 2),   0xCB020020u, "sub x0,x1,x2" },
        { a64::mul(0, 1, 2),      0x9B027C20u, "mul x0,x1,x2" },
        { a64::sdiv(0, 0, 1),     0x9AC10C00u, "sdiv x0,x0,x1" },
        { a64::msub(0, 2, 1, 0),  0x9B018040u, "msub x0,x2,x1,x0" },
        { a64::andreg(0, 0, 1),   0x8A010000u, "and x0,x0,x1" },
        { a64::orrreg(0, 0, 1),   0xAA010000u, "orr x0,x0,x1" },
        { a64::eorreg(0, 0, 1),   0xCA010000u, "eor x0,x0,x1" },
        { a64::ornreg(0, 31, 0),  0xAA2003E0u, "mvn x0,x0" },
        { a64::lsl_imm(0, 0, 3),  0xD37DF000u, "lsl x0,x0,#3" },
        { a64::asr_imm(0, 0, 3),  0x9343FC00u, "asr x0,x0,#3" },
        { a64::lslv(0, 0, 1),     0x9AC12000u, "lslv x0,x0,x1" },
        { a64::asrv(0, 0, 1),     0x9AC12800u, "asrv x0,x0,x1" },
        { a64::ldr_u(0, 1, 8),    0xF9400420u, "ldr x0,[x1,#8]" },
        { a64::str_u(0, 1, 8),    0xF9000420u, "str x0,[x1,#8]" },
        { a64::stp_u(29, 30, 31, 16), 0xA9017BFDu, "stp x29,x30,[sp,#16]" },
        { a64::ldp_u(29, 30, 31, 16), 0xA9417BFDu, "ldp x29,x30,[sp,#16]" },
        { a64::blr(4),            0xD63F0080u, "blr x4" },
        { a64::br(2),             0xD61F0040u, "br x2" },
        { a64::adr(4, 0x1000),    0x10008004u, "adr x4,#0x1000" },
        { a64::adr(4, -4),        0x10FFFFE4u, "adr x4,#-4" },
        { a64::addshift(3, 4, 0, 3), 0x8B000C83u, "add x3,x4,x0,lsl#3" },
        { a64::cbnz(0, 4, false), 0x35000080u, "cbnz w0,+4" },
        { a64::cbnz(0, 4),        0xB5000080u, "cbnz x0,+4" },
        { a64::b_imm(1),          0x14000001u, "b +1word" },
        { a64::bl_imm(2),         0x94000002u, "bl +2words" },
        { a64::b_cond(0, 4),      0x54000080u, "b.eq +4words" },
        { a64::b_cond(12, 0),     0x5400000Cu, "b.gt +0" },
        { a64::cmp_reg(20, 0),    0xEB00029Fu, "cmp x20,x0" },
        { a64::ldrb_u(3, 2, 16),  0x39404043u, "ldrb w3,[x2,#16]" },
        { a64::cmp_reg_w(3, 4),   0x6B04007Fu, "cmp w3,w4" },
        { a64::cmpi(3, 32, false),0x7100807Fu, "cmp w3,#32" },
        { a64::str_u(0, 20, 16),  0xF9000A80u, "str x0,[x20,#16]" },
        { a64::ldr_u(0, 20, 24),  0xF9400E80u, "ldr x0,[x20,#24]" },
        { a64::RET,               0xD65F03C0u, "ret" },
        { a64::NOP,               0xD503201Fu, "nop" },
    };
    for (const auto& c : cases) {
        if (c.got != c.exp) {
            std::cerr << "selftest failed: AArch64 " << c.name
                      << " got 0x" << std::hex << c.got
                      << " expected 0x" << c.exp << std::dec << "\n";
            return false;
        }
    }
    // Branch patching: b at slot 0 -> slot 3 must encode imm19=3.
    a64::Code code;
    size_t at = code.branch(&a64::b_imm);
    code.emit(a64::NOP); code.emit(a64::NOP); code.emit(a64::RET);
    code.patch_branch(at, 3, a64::B_IMM);
    if (code.w[at] != 0x14000003u) {
        std::cerr << "selftest failed: AArch64 branch patch\n";
        return false;
    }
    // B.cond shares the imm19 field with CBNZ, so patch_cbz also repairs the
    // CALL depth guard's b.gt without destroying its condition code.
    a64::Code c3;
    c3.emit(a64::b_cond(12, 0));
    c3.patch_cbz(0, 5);
    if (c3.w[0] != 0x540000ACu) {
        std::cerr << "selftest failed: AArch64 b.gt patch\n";
        return false;
    }
    // Little-endian flatten: a64::RET -> C0 03 5F D6.
    a64::Code c2; c2.emit(a64::RET);
    const auto bs = c2.bytes();
    if (bs.size() != 4 || bs[0] != 0xC0 || bs[1] != 0x03 ||
        bs[2] != 0x5F || bs[3] != 0xD6) {
        std::cerr << "selftest failed: AArch64 little-endian bytes\n";
        return false;
    }
    return true;
}

int a64_selftest() { return a64_encoder_selftest() ? 1 : 0; }

const JmsBackendVTable kVTable = {
    &backend_init, &info, &supports, &needs_service,
    &translate, &free_code, &execute, &execute_program, &a64_selftest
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

extern "C" void jms_backend_link_arm64() {}
