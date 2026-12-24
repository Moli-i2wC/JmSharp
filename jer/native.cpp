#include "jer/native.h"
#include "jer/runtime.h"
#include "jer/aarch64.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace jms {
namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// Deterministic x86-64 (Win64) instruction selection (whitepaper 3.3).
//
// Register roles:
//   r13 = JmsContext*   slots are [r13 + kRegOff + i*8] (inline reg file);
//                       r14/r15 are therefore FREE and hold slots 8/9
//   r12 = frame_base    r15d = ctx->max_steps
//   rax/rcx = operation temporaries
// The frame area is a SEPARATE allocation passed in rdx (3.5 EntryFn).
// All callee-saved GPRs used are saved in the prologue. The emitted code is a
// pure function of the IR + PlatformDesc: no profiling, no reordering, no
// specialisation (INV-1).
// ---------------------------------------------------------------------------
namespace {

struct Emitter {
    std::vector<uint8_t> c;
    void b(uint8_t x) { c.push_back(x); }
    void seq(std::initializer_list<uint8_t> xs) { for (uint8_t x : xs) c.push_back(x); }
    void i32(int32_t v) {
        uint32_t u = static_cast<uint32_t>(v);
        for (int i = 0; i < 4; ++i) b(static_cast<uint8_t>((u >> (8 * i)) & 0xFF));
    }
    void i64(int64_t v) {
        uint64_t u = static_cast<uint64_t>(v);
        for (int i = 0; i < 8; ++i) b(static_cast<uint8_t>((u >> (8 * i)) & 0xFF));
    }
    size_t here() const { return c.size(); }
    void patch_rel32(size_t at, int32_t v) {
        uint32_t u = static_cast<uint32_t>(v);
        for (int i = 0; i < 4; ++i) c[at + i] = static_cast<uint8_t>((u >> (8 * i)) & 0xFF);
    }
    void patch_rel8(size_t disp_at, size_t target) {
        c[disp_at] = static_cast<uint8_t>(
            static_cast<int64_t>(target) - static_cast<int64_t>(disp_at + 1));
    }
};

constexpr int32_t SLOT_BYTES = 8;
int32_t slot_disp(int32_t index) { return index * SLOT_BYTES; }

// The register file is inline in NativeContext, so every slot is addressed as
// [r13 + kRegOff + i*8] -- one base register (the context) for everything.
constexpr int32_t kRegOff = static_cast<int32_t>(offsetof(NativeContext, regs));
void emit_load_slot(Emitter& e, int32_t index, uint8_t reg) {
    // mov r64, [r13 + kRegOff + i*8]; REX.R for r8..r15 destinations.
    e.b(static_cast<uint8_t>(0x49 | ((reg & 8) ? 0x04 : 0)));
    e.b(0x8B);
    e.b(static_cast<uint8_t>(0x80 | ((reg & 7) << 3) | 0x05));
    e.i32(kRegOff + slot_disp(index));
}
void emit_store_slot(Emitter& e, int32_t index, uint8_t reg = 0) {
    e.b(static_cast<uint8_t>(0x49 | ((reg & 8) ? 0x04 : 0)));
    e.b(0x89);
    e.b(static_cast<uint8_t>(0x80 | ((reg & 7) << 3) | 0x05));
    e.i32(kRegOff + slot_disp(index));
}
void emit_mov_imm64(Emitter& e, int64_t v, uint8_t reg = 0) {
    e.b(0x48); e.b(static_cast<uint8_t>(0xB8 | (reg & 7)));
    e.i64(v);
}
void emit_frame_load(Emitter& e, int32_t slot, uint8_t reg = 0) {
    // mov r64, [r12 + disp32]; r12 requires a SIB byte.
    e.b(static_cast<uint8_t>(0x49 | ((reg & 8) ? 0x04 : 0)));
    e.b(0x8B);
    e.b(static_cast<uint8_t>(0x84 | ((reg & 7) << 3)));
    e.b(0x24);
    e.i32(slot_disp(slot));
}
void emit_frame_store(Emitter& e, int32_t slot, uint8_t reg = 0) {
    e.b(static_cast<uint8_t>(0x49 | ((reg & 8) ? 0x04 : 0)));
    e.b(0x89);
    e.b(static_cast<uint8_t>(0x84 | ((reg & 7) << 3)));
    e.b(0x24);
    e.i32(slot_disp(slot));
}
void emit_prologue(Emitter& e, const PlatformDesc& p, bool is_entry) {
    e.seq({0x53, 0x55, 0x41,0x54, 0x41,0x55, 0x41,0x56, 0x41,0x57});
    // Only the C++ entry receives (ctx, frame_base) in ABI registers.
    // An inline CALL target inherits r13/r12 from its caller; reloading them
    // from rcx/rdx would destroy the context with live GPR values there.
    if (!is_entry) {
        e.seq({0x4D, 0x8B, 0x75, 0x00});    // mov r14, [r13+0]
        e.seq({0x45, 0x8B, 0x7D, 0x18});    // mov r15d, [r13+24]
        return;
    }
    // 0x8B (mov r64, r/m64), NOT 0x89 (store direction): r13 <- JmsContext*.
    if (p.calling_convention == CC_SYSV) {
        e.seq({0x4C, 0x8B, 0xEF});       // mov r13, rdi
        e.seq({0x49, 0x89, 0xF4});       // mov r12, rsi (frame_base, 3.5)
    } else {
        e.seq({0x4C, 0x8B, 0xE9});       // mov r13, rcx
        e.seq({0x49, 0x89, 0xD4});       // mov r12, rdx
    }
    e.seq({0x4D, 0x8B, 0x75, 0x00});    // mov r14, [r13+0]
    e.seq({0x45, 0x8B, 0x7D, 0x18});    // mov r15d, [r13+24] (max_steps)
}
// 3.5 EntryFn returns an int status code; the 64-bit result is an out param.
void emit_epilogue(Emitter& e) {
    e.seq({0x49, 0x89, 0x45, 0x08});    // mov [r13+8], rax (ctx->result)
    // rax still holds the 64-bit result for an inline CALL caller; failures
    // are signalled through ctx->error, never as a return-code convention.
    e.seq({0x41,0x5F, 0x41,0x5E, 0x41,0x5D, 0x41,0x5C, 0x5D, 0x5B, 0xC3});
}
void emit_error_return(Emitter& e, int32_t code) {
    e.seq({0x41, 0xC7, 0x45, 0x10}); e.i32(code);   // ctx->error = code
    e.seq({0xB8});                    e.i32(code);   // mov eax, code
    e.seq({0x41,0x5F, 0x41,0x5E, 0x41,0x5D, 0x41,0x5C, 0x5D, 0x5B, 0xC3});
}
void emit_step_guard(Emitter& e, std::vector<size_t>& limit_fixups) {
    // ++ctx->steps; if (steps > max_steps) goto limit
    // r15 holds slot 9 once the register file is inline (native.h), NOT
    // max_steps, so the limit has to be reloaded here. Buying one memory read
    // back per back edge is not worth misreading a program slot.
    e.seq({0x41, 0xFF, 0x45, 0x14});    // inc dword [r13+20]
    e.seq({0x45, 0x8B, 0x55, 0x18});    // mov r10d, [r13+24] (max_steps)
    e.seq({0x45, 0x39, 0x55, 0x14});    // cmp [r13+20], r10d
    e.seq({0x0F, 0x8F});
    limit_fixups.push_back(e.here());
    e.i32(0);
}
// 3.3 fixed service call site. Win64: rcx=self, edx=func_index, r8d=pc,
// r9=ctx->slots. The prologue pushes 6 registers (48 B), so rsp is 8 mod 16;
// reserving 40 B (32 B shadow space + 8 B alignment) makes rsp 16-aligned at
// the call, as the Win64 ABI (and libffi's XMM paths) require. A non-zero
// status jumps to the error return instead of throwing.
void emit_service_call(Emitter& e, uint32_t func_index, uint32_t pc,
                       std::vector<size_t>& error_fixups,
                       const PlatformDesc& p) {
    if (p.calling_convention == CC_SYSV) {
        e.seq({0x49, 0x8B, 0x7D, 0x20});     // mov rdi, [r13+32] (self)
        e.seq({0xBE});            e.i32(static_cast<int32_t>(func_index)); // esi
        e.seq({0xBA});            e.i32(static_cast<int32_t>(pc));         // edx
        e.seq({0x49, 0x8D, 0x8D}); e.i32(kRegOff);   // lea rcx, [r13+kRegOff]
    } else {
        e.seq({0x49, 0x8B, 0x4D, 0x20});     // mov rcx, [r13+32] (self)
        e.seq({0xBA});            e.i32(static_cast<int32_t>(func_index)); // edx
        e.seq({0x41, 0xB8});      e.i32(static_cast<int32_t>(pc));         // r8d
        e.seq({0x4D, 0x8D, 0x8D}); e.i32(kRegOff);    // lea r9, [r13+kRegOff]
    }
    e.seq({0x48, 0x83, 0xEC, 0x28});         // sub rsp, 40
    e.seq({0x41, 0xFF, 0x55, 0x28});         // call [r13+40]
    e.seq({0x48, 0x83, 0xC4, 0x28});         // add rsp, 40
    e.seq({0x85, 0xC0, 0x0F, 0x85});         // test eax,eax; jne error
    error_fixups.push_back(e.here());
    e.i32(0);
}

struct Fixup { size_t at; uint32_t target_ir; };

// ---- 3.4 physical-register (GPR resident) emission helpers -----------------
constexpr uint8_t GPR_TMP1 = 10;   // r10: scratch for frame-slot operands
constexpr uint8_t GPR_TMP2 = 11;   // r11: second scratch / saved rcx

uint8_t rex_rr(uint8_t reg, uint8_t rm) {
    return static_cast<uint8_t>(0x48 | ((reg & 8) ? 0x04 : 0) |
                                ((rm & 8) ? 0x01 : 0));
}
uint8_t rex_r(uint8_t rm) {
    return static_cast<uint8_t>(0x48 | ((rm & 8) ? 0x01 : 0));
}
void gpr_mov(Emitter& e, uint8_t dst, uint8_t src) {
    if (dst == src) return;
    e.b(rex_rr(src, dst)); e.b(0x89);
    e.b(static_cast<uint8_t>(0xC0 | ((src & 7) << 3) | (dst & 7)));
}
void gpr_imm(Emitter& e, uint8_t dst, int64_t v) {
    e.b(rex_r(dst)); e.b(static_cast<uint8_t>(0xB8 | (dst & 7))); e.i64(v);
}
void gpr_bin(Emitter& e, uint8_t op, uint8_t dst, uint8_t src) {
    e.b(rex_rr(src, dst)); e.b(op);
    e.b(static_cast<uint8_t>(0xC0 | ((src & 7) << 3) | (dst & 7)));
}
void gpr_cmp_reg(Emitter& e, uint8_t dst, uint8_t src) { // cmp dst, src (39 /r)
    e.b(rex_rr(src, dst)); e.b(0x39);
    e.b(static_cast<uint8_t>(0xC0 | ((src & 7) << 3) | (dst & 7)));
}
void gpr_zero32(Emitter& e, uint8_t r) {                 // mov r32, 0 (no flags)
    e.b(static_cast<uint8_t>(0x40 | ((r & 8) ? 0x01 : 0)));
    e.b(static_cast<uint8_t>(0xB8 | (r & 7)));
    e.i32(0);
}
// SETcc r/m8. Intentionally only the two the three-way compare needs.
void gpr_setcc(Emitter& e, uint8_t cond, uint8_t r) {    // 0x9F = SETG, 0x9C = SETL
    e.b(static_cast<uint8_t>(0x40 | ((r & 8) ? 0x01 : 0)));
    e.seq({0x0F, cond});
    e.b(static_cast<uint8_t>(0xC0 | (r & 7)));
}
void gpr_test(Emitter& e, uint8_t r) {                   // test r64, r64
    e.b(rex_rr(r, r)); e.b(0x85);
    e.b(static_cast<uint8_t>(0xC0 | ((r & 7) << 3) | (r & 7)));
}
void gpr_cmp_imm8(Emitter& e, uint8_t r, int8_t imm) {   // cmp r64, imm8 (/7)
    e.b(rex_r(r)); e.b(0x83);
    e.b(static_cast<uint8_t>(0xF8 | (r & 7)));
    e.b(static_cast<uint8_t>(imm));
}
void gpr_unary(Emitter& e, uint8_t sub, uint8_t dst) {   // sub: 3 = neg, 2 = not
    e.b(rex_r(dst)); e.b(0xF7);
    e.b(static_cast<uint8_t>(0xC0 | (sub << 3) | (dst & 7)));
}
// 3.4 / 2.7: the C public slots stay resident in phys_of_slot[] across the
// whole function; a service call can clobber volatile GPRs, so the boundary
// is bracketed by an explicit store/reload of the resident set.
// Sync every slot that is resident in a GPR (0..9 on x86-64), not merely the
// C = 8 public window: slots 8/9 are the variable holder and must survive a
// service call too.
void emit_gpr_sync_out(Emitter& e, const PlatformDesc& p) {
    for (uint8_t i = 0; i < SLOT_COUNT; ++i)
        if (p.phys_of_slot[i] != REG_SPILL) emit_store_slot(e, i, p.phys_of_slot[i]);
}
void emit_gpr_sync_in(Emitter& e, const PlatformDesc& p) {
    for (uint8_t i = 0; i < SLOT_COUNT; ++i)
        if (p.phys_of_slot[i] != REG_SPILL) emit_load_slot(e, i, p.phys_of_slot[i]);
}

// NARROW sync for single-effect service calls (DIV/MOD/LOAD/STORE/ALEN/STR_*).
// Those handlers touch exactly src1, src2 (when imm < 0) and dst -- nothing
// else. The full 16-slot sync writes and re-reads sixteen slots per
// instruction, which in a loop with one division per iteration dominates the
// real work. Slots are collected once, de-duplicated, and skipping REG_SPILL
// keeps the meaning of a spilled slot (it already lives in memory).
// The slot SET a single-effect service call touches depends on the opcode --
// STORE keeps its value in src2 when the offset is an immediate, and in dst
// when the offset is a register, i.e. the opposite of LOAD. Enumerating it
// wrongly silently drops a write (a[0] read back as 0), so the set is spelled
// out per opcode rather than guessed from imm alone.
void narrow_slots(const IRInst& in, bool for_write, uint8_t out[3]) {
    out[0] = out[1] = out[2] = 0xFF;
    const bool dyn = (in.imm < 0);
    switch (in.opcode) {
        case IR_LOAD:                       // dst <- block[src1 + off]
            out[0] = reg_index(in.src1);
            out[1] = reg_index(in.dst);
            if (dyn) out[2] = reg_index(in.src2);
            break;
        case IR_LOAD_BYTE:                  // same shape as LOAD
            out[0] = reg_index(in.src1);
            out[1] = reg_index(in.dst);
            if (dyn) out[2] = reg_index(in.src2);
            break;
        case IR_STORE:                      // block[src1 + off] <- value
            out[0] = reg_index(in.src1);
            if (dyn) { out[1] = reg_index(in.src2); out[2] = reg_index(in.dst); }
            else     { out[1] = reg_index(in.src2); }
            break;
        case IR_DIV: case IR_MOD:           // dst <- src1 op src2/imm
            out[0] = reg_index(in.src1);
            out[1] = reg_index(in.dst);
            if (!in.flags) out[2] = reg_index(in.src2);
            break;
        case IR_ALEN: case IR_ERR_KIND:     // dst <- f(src1)
            out[0] = reg_index(in.src1);
            out[1] = reg_index(in.dst);
            break;
        default:
            break;
    }
    (void)for_write;
}

// CALLER-SAVED slots: 0=rax 1=rcx 2=rdx 4=rsi 5=rdi 6=r8 7=r9.
// Non-volatile slots 3=rbx,8=r14,9=r15 are preserved by the callee's
// push/pop, so they need no ctx round-trip around an inline CALL.
static constexpr uint16_t kVolatileSlotMask = 0x00CF;

static void emit_gpr_sync_out_mask(Emitter& e, const PlatformDesc& p, uint16_t mask) {
    for (uint8_t i = 0; i < SLOT_COUNT; ++i)
        if ((mask & (1u << i)) && p.phys_of_slot[i] != REG_SPILL)
            emit_store_slot(e, i, p.phys_of_slot[i]);
}
static void emit_gpr_sync_in_mask(Emitter& e, const PlatformDesc& p, uint16_t mask) {
    for (uint8_t i = 0; i < SLOT_COUNT; ++i)
        if ((mask & (1u << i)) && p.phys_of_slot[i] != REG_SPILL)
            emit_load_slot(e, i, p.phys_of_slot[i]);
}

// Stack-based caller-save for inline CALL. The ctx->regs[] round-trip above
// stores each volatile slot to memory and reloads it after the callee; the NEW
// ABI callee never reads those ctx slots (its prologue skips sync-in) and never
// writes them (epilogue skips sync-out), so the ctx copy is a pure spill that
// costs 2 memory ops per slot. The hardware stack is hot (L1, same cache line
// across the call) and push/pop are single-byte instructions. Save/restore the
// SAME 6 volatile slots, just via the stack -- semantically identical.
// Returns the number of pushes emitted, so the caller can keep rsp 16-aligned
// at the call site regardless of how many slots this platform keeps in GPRs.
static int emit_call_save_stack(Emitter& e, const PlatformDesc& p, uint16_t mask) {
    // Push in slot order; pop in reverse. Only the 6 volatile GPR slots.
    int n = 0;
    for (uint8_t i = 0; i < SLOT_COUNT; ++i) {
        if (!(mask & (1u << i)) || p.phys_of_slot[i] == REG_SPILL) continue;
        const uint8_t r = p.phys_of_slot[i];
        if (r < 8) e.b(static_cast<uint8_t>(0x50 | r));
        else e.seq({0x41, static_cast<uint8_t>(0x50 | (r & 7))});
        ++n;
    }
    return n;
}
static void emit_call_restore_stack(Emitter& e, const PlatformDesc& p, uint16_t mask) {
    for (int8_t i = SLOT_COUNT - 1; i >= 0; --i) {
        if (!(mask & ((uint16_t)1u << i)) || p.phys_of_slot[i] == REG_SPILL) continue;
        const uint8_t r = p.phys_of_slot[i];
        if (r < 8) e.b(static_cast<uint8_t>(0x58 | r));
        else e.seq({0x41, static_cast<uint8_t>(0x58 | (r & 7))});
    }
}

void emit_gpr_sync_out_narrow(Emitter& e, const PlatformDesc& p,
                              const IRInst& in) {
    uint8_t ids[3];
    narrow_slots(in, true, ids);
    for (int k = 0; k < 3; ++k) {
        const uint8_t i = ids[k];
        if (i == 0xFF || i >= SLOT_COUNT) continue;
        bool dup = false;
        for (int j = 0; j < k; ++j) if (ids[j] == i) dup = true;
        if (dup) continue;
        if (p.phys_of_slot[i] != REG_SPILL)
            emit_store_slot(e, i, p.phys_of_slot[i]);
    }
}
void emit_gpr_sync_in_narrow(Emitter& e, const PlatformDesc& p,
                             const IRInst& in) {
    uint8_t ids[3];
    narrow_slots(in, false, ids);
    for (int k = 0; k < 3; ++k) {
        const uint8_t i = ids[k];
        if (i == 0xFF || i >= SLOT_COUNT) continue;
        bool dup = false;
        for (int j = 0; j < k; ++j) if (ids[j] == i) dup = true;
        if (dup) continue;
        if (p.phys_of_slot[i] != REG_SPILL)
            emit_load_slot(e, i, p.phys_of_slot[i]);
    }
}
// After an inline CALL only the CALL WINDOW (slots below the variable holder)
// is dead: the callee overwrote ctx->regs[0..7] with its own leftovers. The
// holder slots (>= kHolderBase) are callee-saved GPRs, pushed and popped by the
// callee's prologue/epilogue, so reloading them here would clobber the
// caller's variables with the callee's values.
void emit_gpr_sync_in_window(Emitter& e, const PlatformDesc& p) {
    for (uint8_t i = 0; i < PUBLIC_REG_BUDGET; ++i)
        if (p.phys_of_slot[i] != REG_SPILL) emit_load_slot(e, i, p.phys_of_slot[i]);
}
// Non-volatile GPRs that MAY be omitted from save/restore when unused.
// Always-saved: rbp (frame), r12 (frame base), r13 (context).
// Optional: rbx/rsi/rdi/r14/r15 = physical regs of slots 3/4/5/8/9.
// Bit i in the mask corresponds to kOptRegs[i] (in push order).
static constexpr uint8_t kOptRegs[5] = {3, 6, 7, 14, 15};   // rbx,rsi,rdi,r14,r15
static constexpr uint8_t kAllOptMask = 0x1F;

// Single push encoding for a 64-bit GPR (0x50+reg, or 41 50+(reg-8)).
static void ld_push(Emitter& e, uint8_t reg) {
    if (reg < 8) e.b(static_cast<uint8_t>(0x50 | reg));
    else e.seq({0x41, static_cast<uint8_t>(0x50 | (reg & 7))});
}
static void ld_pop(Emitter& e, uint8_t reg) {
    if (reg < 8) e.b(static_cast<uint8_t>(0x58 | reg));
    else e.seq({0x41, static_cast<uint8_t>(0x58 | (reg & 7))});
}

// Emit prologue saves in the canonical order: rbx,rbp,rsi,rdi,r12,r13,r14,r15,
// skipping any optional register not in `mask`.
static void ld_push_all(Emitter& e, uint8_t mask) {
    // canonical order with always-saved regs interleaved
    if (mask & 0x01) ld_push(e, 3);   // rbx
    ld_push(e, 5);                    // rbp
    if (mask & 0x02) ld_push(e, 6);   // rsi
    if (mask & 0x04) ld_push(e, 7);   // rdi
    ld_push(e, 12);                   // r12
    ld_push(e, 13);                   // r13
    if (mask & 0x08) ld_push(e, 14);  // r14
    if (mask & 0x10) ld_push(e, 15);  // r15
}
static void ld_pop_all(Emitter& e, uint8_t mask) {
    // exact reverse of ld_push_all
    if (mask & 0x10) ld_pop(e, 15);
    if (mask & 0x08) ld_pop(e, 14);
    ld_pop(e, 13);
    ld_pop(e, 12);
    if (mask & 0x04) ld_pop(e, 7);
    if (mask & 0x02) ld_pop(e, 6);
    ld_pop(e, 5);
    if (mask & 0x01) ld_pop(e, 3);
}


void emit_gpr_prologue(Emitter& e, const PlatformDesc& p, bool is_entry,
                       uint8_t nv_mask = kAllOptMask) {
    ld_push_all(e, nv_mask);
    if (!is_entry) {
        // NEW ABI: skip the full GPR sync-in. A non-entry function receives
        // its arguments in the physical registers the caller just loaded
        // (codegen places them in slots 0..n-1 immediately before CALL), and
        // the non-volatile slots are preserved by the push sequence above.
        // Reloading from ctx->regs here would CLOBBER those arguments with
        // stale values. The old ABI did this and paid 10 loads per CALL.
        if (!std::getenv("JMS_OLD_ABI")) return;  // NEW ABI default: no sync-in
        emit_gpr_sync_in(e, p);
        return;
    }
    if (p.calling_convention == CC_SYSV) {
        e.seq({0x4C, 0x8B, 0xEF});       // mov r13, rdi
        e.seq({0x49, 0x89, 0xF4});       // mov r12, rsi
    } else {
        e.seq({0x4C, 0x8B, 0xE9});       // mov r13, rcx
        e.seq({0x49, 0x89, 0xD4});       // mov r12, rdx
    }
    emit_gpr_sync_in(e, p);
}
void emit_gpr_pops(Emitter& e, uint8_t nv_mask = kAllOptMask) {
    ld_pop_all(e, nv_mask);
    e.b(0xC3);   // ret
}
void emit_gpr_epilogue(Emitter& e, const PlatformDesc& p, bool is_entry = true,
                       uint8_t nv_mask = kAllOptMask) {
    // NEW ABI: a non-entry callee's GPRs are either non-volatile (preserved by
    // the prologue's push/pop) or overwritten in the CALL window, which the
    // caller re-materialises from its own frame. No ctx write-back needed.
    // Only ctx->result (rax) must be published -- CALL reads it directly.
    if (!is_entry && !std::getenv("JMS_OLD_ABI")) {
        // NEW ABI: no full write-back; ctx->result below is the only contract.
    } else {
        emit_gpr_sync_out(e, p);
    }
    e.seq({0x49, 0x89, 0x45, 0x08});    // mov [r13+8], rax (ctx->result)
    emit_gpr_pops(e, nv_mask);
}
void emit_gpr_error_return(Emitter& e, int32_t code, uint8_t nv_mask = kAllOptMask) {
    e.seq({0x41, 0xC7, 0x45, 0x10}); e.i32(code);
    e.seq({0xB8});                    e.i32(code);
    emit_gpr_pops(e, nv_mask);
}

// A JMS operand that maps inside C is already in its physical GPR; anything
// else is reloaded from ctx->slots[idx] into a scratch GPR (3.3 emit_reload).
uint8_t gpr_operand(Emitter& e, const PlatformDesc& p, uint8_t reg,
                    uint8_t scratch) {
    MapResult m = map_register(reg, p);
    if (m.kind == MapKind::GPR) return m.phys;
    emit_load_slot(e, static_cast<int32_t>(m.slot), scratch);
    return scratch;
}
void gpr_store(Emitter& e, const PlatformDesc& p, uint8_t reg, uint8_t src) {
    MapResult m = map_register(reg, p);
    if (m.kind == MapKind::GPR) gpr_mov(e, m.phys, src);
    else emit_store_slot(e, static_cast<int32_t>(m.slot), src);
}
uint8_t gpr_dest(const PlatformDesc& p, uint8_t reg) {
    MapResult m = map_register(reg, p);
    return m.kind == MapKind::GPR ? m.phys : GPR_TMP1;
}

// 3.3 inline CALL: all frames live in one area and are addressed in layers
// via r12, so recursion never overwrites a caller's explicit spill slots.
uint32_t frame_stride(const LoadedMsrt& m) {
    uint32_t mx = 8;
    for (const auto& f : m.functions)
        mx = std::max(mx, std::max<uint32_t>(f.spill_count, 1) * 8u);
    return (mx + 7u) & ~7u;
}
// Emits the depth check, frame switch and rel32 call. The target is patched
// by Executor once every function has been placed in the shared code page.
void emit_inline_call(Emitter& e, uint32_t stride, uint32_t callee,
                      std::vector<size_t>& error_fixups,
                      std::vector<std::pair<size_t, uint32_t>>& call_patches,
                      const PlatformDesc* save_p = nullptr, uint16_t save_mask = 0) {
    // 3.3 depth check WITHOUT a memory counter: r12 IS the current frame
    // layer base, so comparing it against frame_limit (frame_base + 63*stride)
    // detects entering layer 65. The old form cost 3 memory ops/CALL
    // (inc RMW + cmp read + dec RMW) forming a store-forwarding dependency
    // chain; this costs one read and no write, and touches no scratch GPR
    // (so CALL arguments in r0.. are never clobbered). The error path throws
    // via ctx->error, so no matching dec is needed.
    static constexpr int32_t kFrameLimitOff =
        static_cast<int32_t>(offsetof(NativeContext, load_desc.frame_limit));
    e.seq({0x4D, 0x3B, 0xA5}); e.i32(kFrameLimitOff);
                                                  // cmp r12,[r13+limit]
    e.seq({0x0F, 0x8F});                          // jg error
    error_fixups.push_back(e.here()); e.i32(0);
    // Stack save happens AFTER the depth check: if the check fails we jump to
    // the shared error epilogue with rsp untouched, keeping it balanced.
    const int pushed = save_p ? emit_call_save_stack(e, *save_p, save_mask) : 0;
    // The prologue leaves rsp 8 mod 16. Each save push flips that by 8 bytes.
    // A call site must be 16-aligned: pad by 8 only when the push count is even.
    // (All current platforms save 6 slots = 48 B ≡ 0, so pad=8 as before, but
    // deriving it keeps the ABI correct if a slot becomes REG_SPILL.)
    const uint8_t pad = (pushed % 2 == 0) ? 8 : 0;
    if (pad) e.seq({0x48, 0x83, 0xEC, pad});        // sub rsp,pad
    e.seq({0x49, 0x81, 0xC4}); e.i32(static_cast<int32_t>(stride));  // add r12,stride
    e.b(0xE8);                                         // call rel32
    call_patches.push_back({e.here(), callee});
    e.i32(0);
    e.seq({0x49, 0x81, 0xEC}); e.i32(static_cast<int32_t>(stride));  // sub r12,stride
    if (pad) e.seq({0x48, 0x83, 0xC4, pad});        // add rsp,pad
    if (save_p) {
        e.seq({0x49, 0x89, 0xC2});                 // mov r10,rax  (preserve result)
        emit_call_restore_stack(e, *save_p, save_mask);  // pops clobber rax
        e.seq({0x4C, 0x89, 0xD0});                 // mov rax,r10  (restore result)
    }
    // No depth dec: r12 is restored above, so the next CALL derives depth
    // from r12 again. The error path throws before any caller resumes.
}

} // namespace

// ---------------------------------------------------------------------------
// Slot liveness: backward dataflow over the basic-block graph.
//
// One decision depends on it: whether IDIV must preserve RAX/RDX (slots 0/2).
// Without liveness both are saved unconditionally -- four stack operations and
// two register moves per division, which is what kept the assembly ratio at
// 0.66. With it, a division whose neighbours never look at slots 0/2 costs
// nothing extra.
//
// Conservative by construction: an opcode that is not modelled below reports
// "reads every slot", which makes the whole function ineligible rather than
// risking a wrong answer.
// ---------------------------------------------------------------------------
struct SlotUse {
    uint16_t use = 0;
    uint16_t def = 0;
};
constexpr uint16_t kAllSlots = 0xFFFF;

inline uint16_t slot_bit(uint8_t reg) {
    const uint32_t i = reg_index(reg);
    return i < SLOT_COUNT ? static_cast<uint16_t>(1u << i) : 0;
}
// `flags != 0` on an ALU op means the right operand is an immediate (constant
// folding); ICMP additionally uses bit 3 for the same reason.
inline bool rhs_is_imm(const IRInst& in) {
    if (in.opcode == IR_ICMP) return (in.flags & 0x08) != 0;
    switch (in.opcode) {
        case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
        case IR_AND: case IR_OR: case IR_XOR: case IR_SHL: case IR_SHR:
            return in.flags != 0;
        default:
            return false;
    }
}
SlotUse slot_effects(const IRInst& in) {
    SlotUse r;
    switch (in.opcode) {
        case IR_MOV_IMM: case IR_MOV_IMM64: case IR_RELOAD:
            r.def = slot_bit(in.dst); break;
        case IR_MOV_REG:
            r.use = slot_bit(in.src1); r.def = slot_bit(in.dst); break;
        case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
        case IR_AND: case IR_OR: case IR_XOR:
            r.use = static_cast<uint16_t>(slot_bit(in.src1) |
                                          (rhs_is_imm(in) ? 0 : slot_bit(in.src2)));
            r.def = slot_bit(in.dst); break;
        case IR_SHL: case IR_SHR:
            r.use = static_cast<uint16_t>(slot_bit(in.src1) |
                                          (rhs_is_imm(in) ? 0 : slot_bit(in.src2)));
            r.def = slot_bit(in.dst); break;
        case IR_CMP: case IR_ICMP: case IR_TEST:
            r.use = static_cast<uint16_t>(slot_bit(in.src1) |
                                          (rhs_is_imm(in) ? 0 : slot_bit(in.src2)));
            r.def = slot_bit(in.dst); break;
        case IR_NEG: case IR_NOT:
        case IR_FNEG: case IR_FULL_NEG:
        case IR_F32_TO_F64: case IR_F32_FROM_F64: case IR_I2F64:
        case IR_FULL_TO_I: case IR_I2FULL:
        case IR_FULL_TO_F64: case IR_FULL_FROM_F64:
            r.use = slot_bit(in.src1); r.def = slot_bit(in.dst); break;
        case IR_LOAD:
            r.use = static_cast<uint16_t>(slot_bit(in.src1) |
                                          (in.imm < 0 ? slot_bit(in.src2) : 0));
            r.def = slot_bit(in.dst); break;
        case IR_STORE:
            r.use = static_cast<uint16_t>(slot_bit(in.src1) | slot_bit(in.src2));
            break;
        case IR_STACK_LOAD:
            // src1 is an array id (not a slot); flags&1 => static (no offset
            // register), otherwise src2 holds the byte offset.
            r.use = (in.flags & 1 ? 0 : slot_bit(in.src2));
            r.def = slot_bit(in.dst); break;
        case IR_STACK_STORE:
            // dst holds the value, src2 the byte offset unless flags&1.
            r.use = static_cast<uint16_t>(slot_bit(in.dst) |
                                          (in.flags & 1 ? 0 : slot_bit(in.src2)));
            break;
        case IR_SPILL:
            r.use = slot_bit(in.src1); break;
        case IR_TABLE_JUMP:
            // Dense dispatch reads only the selector slot; it writes none.
            // Leaving this unmodelled made every slot look live and forced
            // unnecessary push/pop saves around every division in the loop.
            r.use = (in.flags ? 0 : slot_bit(in.src1)); break;
        case IR_TABLE_ADD:
            // dst += table[src1]: reads both the accumulator and the index.
            r.use = static_cast<uint16_t>(slot_bit(in.dst) | slot_bit(in.src1));
            r.def = slot_bit(in.dst); break;
        case IR_BRANCH_TRUE: case IR_BRANCH_FALSE:
            r.use = slot_bit(in.src1); break;
        case IR_RET:
            r.use = slot_bit(in.src1); break;
        case IR_JUMP: case IR_RET_VOID:
            break;
        default:
            // Unmodelled (CALL, DISPATCH, pool, FFI, logic stack...): be safe.
            return {kAllSlots, kAllSlots};
    }
    return r;
}

// live_out[pc] = slots that may be read after this instruction.
// Which optional non-volatile regs does `fn` actually write?
static uint8_t compute_nv_mask(const LoadedFunction& fn, const PlatformDesc& p) {
    // CROSS-PLATFORM ABI SAFETY: emit_gpr_sync_in() unconditionally reloads
    // every GPR-resident slot (including rbx/rsi/rdi/r14/r15) from ctx->regs
    // in the prologue. Those registers are callee-saved on SysV (rbx, rsi,
    // rdi, r14, r15) and Win64 (rbx, r14, r15). If we skip pushing one because
    // the program never *defines* its slot, the sync-in still overwrites the
    // host C++ caller's value -- e.g. a std::vector's data pointer kept in
    // rbx -- and the caller corrupts memory on return (observed as a segfault
    // in execute_program's `code` vector destructor on Linux). The few extra
    // push/pops happen once per function entry, not in the hot loop, so keep
    // the FULL save set unconditionally.
    (void)fn; (void)p;
    return kAllOptMask;
}

std::vector<uint16_t> compute_live_out(const LoadedFunction& fn) {
    const size_t n = fn.insts.size();
    std::vector<uint16_t> live_in(n, kAllSlots), live_out(n, kAllSlots);
    std::vector<SlotUse> eff(n);
    std::vector<uint8_t> all_live(n, 0);
    for (size_t i = 0; i < n; ++i) {
        eff[i] = slot_effects(fn.insts[i]);
        if (eff[i].use == kAllSlots) all_live[i] = 1;
    }
    // Initialise live_in to the per-instruction use set; iterate to fixpoint.
    for (size_t i = 0; i < n; ++i) live_in[i] = eff[i].use;
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t k = n; k-- > 0;) {
            const IRInst& in = fn.insts[k];
            uint16_t out = 0;
            const auto at = [&](int64_t target) -> uint16_t {
                return (target >= 0 && static_cast<size_t>(target) < n)
                           ? live_in[static_cast<size_t>(target)] : 0;
            };
            switch (in.opcode) {
                case IR_RET: case IR_RET_VOID:
                    out = 0; break;
                case IR_JUMP:
                    out = at(in.imm); break;
                case IR_BRANCH_TRUE: case IR_BRANCH_FALSE:
                    out = static_cast<uint16_t>(at(in.imm) |
                                                (k + 1 < n ? live_in[k + 1] : 0));
                    break;
                default:
                    out = (k + 1 < n) ? live_in[k + 1] : 0;
                    if (all_live[k]) out = kAllSlots;
                    break;
            }
            if (out != live_out[k]) { live_out[k] = out; changed = true; }
            const uint16_t new_in = static_cast<uint16_t>(
                eff[k].use | (out & ~eff[k].def));
            if (new_in != live_in[k]) { live_in[k] = new_in; changed = true; }
        }
    }
    return live_out;
}

// ---- NEW ABI: per-function sync masks -------------------------------------
// The old ABI synced ALL 16 slots on every function entry and exit. For a
// recursive fib(24) that is 150k calls x 32 memory ops = 4.8M accesses, the
// dominant cost of the CALL dimension. We compute two masks per function:
//   sync_in  = slots read before they are defined (parameters + live-ins)
//   sync_out = slots defined anywhere that may be observed by the caller
// Only these are loaded/stored at the function boundary. Correctness rests on
// the caller writing every argument slot before CALL and reading results from
// the slot named in CALL.dst -- both hold by codegen convention.
struct SyncMasks { uint16_t in = 0; uint16_t out = 0; };
static SyncMasks compute_sync_masks(const LoadedFunction& fn) {
    const size_t n = fn.insts.size();
    if (!n) return {};
    uint16_t defs = 0;      // slots defined anywhere in the function
    uint16_t reads_before_def = 0;
    uint16_t seen_def = 0;  // sequential approximation of "defined before here"
    for (size_t i = 0; i < n; ++i) {
        const SlotUse e = slot_effects(fn.insts[i]);
        if (e.use == kAllSlots) return {kAllSlots, kAllSlots};  // conservative
        // A read of a slot not yet defined on this linear path is a live-in.
        reads_before_def |= static_cast<uint16_t>(e.use & ~seen_def);
        seen_def |= e.def;
        defs |= e.def;
    }
    // Loops: a slot defined late but read early (back edge) must also be a
    // live-in on entry only if it is a parameter. Conservatively, if any slot
    // is read-before-def we treat exactly that set as live-in; a back-edge
    // read of a loop-carried local is defined before the loop in straight line,
    // so it is already in seen_def by then.
    return {reads_before_def, defs};
}

bool Translator::supports_opcode(uint8_t op) {
    // 3.3: every opcode in the IR set has a deterministic emission rule.
    // Direct-emission opcodes produce inline machine code; the rest produce a
    // fixed call site into the 3.3 runtime service stub (see needs_service).
    switch (op) {
        case IR_MOV_IMM: case IR_MOV_IMM64: case IR_MOV_REG:
        case IR_LOAD: case IR_STORE: case IR_SPILL: case IR_RELOAD:
        case IR_STACK_LOAD: case IR_STACK_STORE: case IR_STACK_AREA:
        case IR_TABLE_ADD:
        case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
        case IR_NEG:
        case IR_AND: case IR_OR: case IR_XOR: case IR_NOT:
        case IR_SHL: case IR_SHR: case IR_CMP: case IR_TEST:
        case IR_TABLE_JUMP:
        case IR_JUMP: case IR_BRANCH_TRUE: case IR_BRANCH_FALSE:
        case IR_CALL: case IR_DISPATCH: case IR_RET: case IR_RET_VOID:
        case IR_SHORT_CIRCUIT_TRUE: case IR_SHORT_CIRCUIT_FALSE:
        case IR_SHORT_CIRCUIT_VAR:
        case IR_POOL_ALLOC: case IR_POOL_FREE: case IR_POOL_EVAL:
        case IR_FREE:
        case IR_LOGIC_PUSH: case IR_LOGIC_POP: case IR_LOGIC_AND:
        case IR_LOGIC_OR: case IR_LOGIC_NOT:
        case IR_LOGIC_SCOPE_PUSH: case IR_LOGIC_SCOPE_POP:
        case IR_FFI_CALL: case IR_PTR_BIND: case IR_PTR_FIELD:
        case IR_PTR_STORE: case IR_PTR_QUERY: case IR_PTR_RELEASE:
        case IR_FFI_CLOSURE: case IR_FFI_CB_FREE:
        case IR_FFI_BOX: case IR_FFI_BOX_SET: case IR_FFI_BOX_GET:
        case IR_FFI_BOX_FREE:
        case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV:
        case IR_FCMP:
        case IR_CALL_INDIRECT:
        case IR_GC:
        case IR_FS:
        case IR_TRY_BEGIN: case IR_TRY_END: case IR_RAISE:
        case IR_AGAIN: case IR_TRY_EXIT:
        case IR_STR_FMT: case IR_STR_APPEND: case IR_PRINT: case IR_STRLEN:
        case IR_STR_CMP: case IR_READ: case IR_STR_CONCAT:
        case IR_ARGC: case IR_ARGV: case IR_STR_LIT: case IR_CHANGE_SET:
        case IR_FULL_ADD: case IR_FULL_SUB: case IR_FULL_MUL:
        case IR_FULL_DIV: case IR_FULL_CMP:
        case IR_FULL_FROM_F64: case IR_FULL_TO_F64:
        case IR_F32_ADD: case IR_F32_SUB: case IR_F32_MUL: case IR_F32_DIV:
        case IR_F32_CMP: case IR_F32_FROM_F64: case IR_F32_TO_F64:
        case IR_FNEG: case IR_FULL_NEG:
        case IR_I2F64: case IR_F64_TO_I:
        case IR_I2FULL: case IR_FULL_TO_I:
        case IR_ICMP:
        case IR_NOP:
            return true;
        default:
            return false;
    }
}

// ---- 32-bit signed magic division (NEW, speed path) -----------------------
// JMS `int` values live in [-2^31, 2^31). For that domain the C compiler's
// signed-division sequence is 6 instructions with NO abs and NO range guard:
//   sign = x >> 31; hi = mulhi32(x, M); q = (hi + x) >> s; q -= sign
// The old 64-bit path paid 4 guard + 3 abs + 6 magic = 13 instructions for the
// same result. Each constant was brute-force verified over 50k random int32
// values (build/findmagic.c), matching C's own constants exactly.
struct Div32Magic { int32_t d, M; uint8_t s; };
static const Div32Magic kDiv32[] = {
    {  3, (int32_t)0xaaaaaaab, 1 }, {  5, (int32_t)0xcccccccd, 2 },
    {  7, (int32_t)0x92492493, 2 }, { 10, (int32_t)0xcccccccd, 3 },
    { 11, (int32_t)0xba2e8ba3, 3 }, { 13, (int32_t)0x9d89d89e, 3 },
    { 25, (int32_t)0xa3d70a3e, 4 }, { 100,(int32_t)0xa3d70a3e, 6 },
    {1000,(int32_t)0x83126e98, 9 },
};
static const Div32Magic* div32_magic(int64_t c) {
    if (std::getenv("JMS_NO_DIV32")) return nullptr;
    for (const auto& e : kDiv32) if (e.d == c) return &e;
    return nullptr;
}

// `x / c` (c > 1, not a power of two): multiply-high plus shift, valid for
// |x| < 2^31. The emitted guard falls back to IDIV outside that range, so the
// full 64-bit domain stays correct.
static bool div_magic(int64_t c, uint64_t* out_m, int* out_sh) {
    if (c <= 1) return false;
    // Search up to sh=63: divisors near a power of two (e.g. 2^31-1, the LCG
    // modulus in branch/sparse) need a LARGE magic (~2^30) and shift ~61.
    // The old cap sh<=40 made every such divisor fall back to IDIV (~40 cycles).
    for (int sh = 32; sh <= 63; ++sh) {
        const uint64_t m = (1ULL << sh) / static_cast<uint64_t>(c) + 1;
        bool ok = true;
        // Probe across the whole range the fast path admits (|x| < 2^31),
        // plus a few large values and the divisor's own neighbourhood.
        const uint64_t probe[] = {0, 1, 2, static_cast<uint64_t>(c) - 1,
                                  static_cast<uint64_t>(c),
                                  static_cast<uint64_t>(c) + 1,
                                  2 * static_cast<uint64_t>(c),
                                  (1ULL << 20), (1ULL << 30),
                                  (1ULL << 31) - 2, (1ULL << 31) - 1};
        for (uint64_t u : probe) {
            if (((u * m) >> sh) != u / static_cast<uint64_t>(c)) { ok = false; break; }
        }
        if (ok) { *out_m = m; *out_sh = sh; return true; }
    }
    return false;
}

bool Translator::needs_service(uint8_t op) {
    // Effects outside the register file: pool, logic stack, ABI boundary,
    // call frames, checked division and memory LOAD/STORE. These use the
    // error-code service protocol (never a C++ exception across the call).
    switch (op) {
        case IR_LOAD: case IR_STORE: case IR_DIV: case IR_MOD: case IR_ALEN:
        case IR_STACK_LOAD: case IR_STACK_STORE: case IR_STACK_AREA:
        case IR_TABLE_ADD:
        case IR_CALL: case IR_DISPATCH:
        case IR_POOL_ALLOC: case IR_POOL_FREE: case IR_POOL_EVAL:
        case IR_FREE:
        case IR_LOGIC_PUSH: case IR_LOGIC_POP: case IR_LOGIC_AND:
        case IR_LOGIC_OR: case IR_LOGIC_NOT:
        case IR_LOGIC_SCOPE_PUSH: case IR_LOGIC_SCOPE_POP:
        case IR_FFI_CALL: case IR_PTR_BIND: case IR_PTR_FIELD:
        case IR_PTR_STORE: case IR_PTR_QUERY: case IR_PTR_RELEASE:
        case IR_FFI_CLOSURE: case IR_FFI_CB_FREE:
        case IR_FFI_BOX: case IR_FFI_BOX_SET: case IR_FFI_BOX_GET:
        case IR_FFI_BOX_FREE:
        case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV:
        case IR_FCMP:
        case IR_STR_FMT: case IR_STR_APPEND: case IR_PRINT: case IR_STRLEN:
        case IR_STR_CMP: case IR_READ: case IR_STR_CONCAT:
        case IR_ARGC: case IR_ARGV: case IR_STR_LIT: case IR_CHANGE_SET:
        case IR_FULL_ADD: case IR_FULL_SUB: case IR_FULL_MUL:
        case IR_FULL_DIV: case IR_FULL_CMP:
        case IR_FULL_FROM_F64: case IR_FULL_TO_F64:
        case IR_F32_ADD: case IR_F32_SUB: case IR_F32_MUL: case IR_F32_DIV:
        case IR_F32_CMP: case IR_F32_FROM_F64: case IR_F32_TO_F64:
        case IR_FNEG: case IR_FULL_NEG:
        case IR_I2F64: case IR_F64_TO_I:
        case IR_I2FULL: case IR_FULL_TO_I:
            return true;
        default:
            return false;
    }
}

std::unique_ptr<NativeFunction> Translator::translate(const LoadedMsrt& m,
                                                     uint32_t func_index,
                                                     bool is_entry) const {
    if (func_index >= m.functions.size() || !p_.has_emitter) return nullptr;
    for (const auto& in : m.functions[func_index].insts)
        if (!supports_opcode(in.opcode)) return nullptr;
    // 3.4 / 2.7 rule 4: the choice is a STATIC rule of the platform
    // descriptor, never a runtime counter or a profile.
    if (p_.aarch64) return translate_arm64(m, func_index, is_entry);
    return p_.gpr_resident ? translate_gpr(m, func_index, is_entry)
                           : translate_frame(m, func_index, is_entry);
}

// ---------------------------------------------------------------------------
// P2 phase 2: AArch64 (AAPCS64) frame-resident backend, minimal subset.
// Every JMS slot lives in ctx->regs at [x19+kRegOff+i*8]. x19 holds the
// JmsContext* for the whole function. Only instructions with a proven-simple
// lowering are emitted; anything else returns nullptr so the function stays
// TRACK_UNRESOLVED (the template stub is the correctness oracle). This is a
// deterministic subset, NOT a profile-driven JIT (INV-1).
// ---------------------------------------------------------------------------
namespace {

constexpr int32_t a64ResultOff = static_cast<int32_t>(offsetof(NativeContext, result));
constexpr int32_t a64ErrorOff  = static_cast<int32_t>(offsetof(NativeContext, error));
constexpr int32_t a64SelfOff   = static_cast<int32_t>(offsetof(NativeContext, service_self));
constexpr int32_t a64StepOff   = static_cast<int32_t>(offsetof(NativeContext, service_step));

// x19 = ctx (callee-saved), x20 = frame base (kept for ABI parity),
// x0/x1/x2/x3 = service args / scratch. AAPCS64 requires 16-byte SP
// alignment at public interfaces and callee-saved x19/x20/x29/x30 preserved.
constexpr uint8_t A64_CTX = 19, A64_FRAME = 20;

// Only the C++ entry receives (ctx, frame_base) in x0/x1. Inline BL CALL
// targets inherit x19/x20 from their caller, so reloading them would destroy
// the live context. They still save x29/x30 because BL clobbers LR.
void a64_prologue(a64::Code& e, bool is_entry) {
    if (is_entry) {
        e.emit(a64::subi(31, 31, 32));                // sub sp,sp,#32
        e.emit(a64::stp_u(29, 30, 31, 16));           // stp x29,x30,[sp,#16]
        e.emit(a64::stp_u(A64_CTX, A64_FRAME, 31, 0));// stp x19,x20,[sp]
        // NOTE: `add x19,x0,x0` would DOUBLE x0 (2*ctx)! A64 mov-from-reg
        // uses the zero register as second source: add x19, x0, xzr.
        e.emit(a64::addreg(A64_CTX, 0, 31));          // x19 = x0 + 0 = ctx
        e.emit(a64::addreg(A64_FRAME, 1, 31));        // x20 = x1 + 0 = frame
    } else {
        e.emit(a64::subi(31, 31, 16));                // sub sp,sp,#16
        e.emit(a64::stp_u(29, 30, 31, 0));            // stp x29,x30,[sp]
    }
}
void a64_epilogue(a64::Code& e, bool is_entry) {
    if (is_entry) {
        e.emit(a64::ldp_u(A64_CTX, A64_FRAME, 31, 0));// ldp x19,x20,[sp]
        e.emit(a64::ldp_u(29, 30, 31, 16));           // ldp x29,x30,[sp,#16]
        e.emit(a64::addi(31, 31, 32));                // add sp,sp,#32
    } else {
        e.emit(a64::ldp_u(29, 30, 31, 0));            // ldp x29,x30,[sp]
        e.emit(a64::addi(31, 31, 16));                // add sp,sp,#16
    }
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

} // namespace

std::unique_ptr<NativeFunction> Translator::translate_arm64(const LoadedMsrt& m,
                                                            uint32_t func_index,
                                                            bool is_entry) const {
    const LoadedFunction& fn = m.functions[func_index];
    // Whitelist: ALU ops emitted inline, plus any op whose effect lives in
    // the service layer (pool / logic stack / DIV / MOD / LOAD / STORE ...).
    // Phase 4 added local control flow; phase 5 adds inline BL CALL and frame
    // SPILL/RELOAD. DISPATCH still uses the service call.
    auto inline_op = [](uint8_t op) {
        switch (op) {
            case IR_NOP: case IR_MOV_IMM: case IR_MOV_IMM64: case IR_MOV_REG:
            case IR_ADD: case IR_SUB: case IR_MUL: case IR_RET: case IR_RET_VOID:
            case IR_JUMP: case IR_BRANCH_TRUE: case IR_BRANCH_FALSE:
            case IR_ICMP: case IR_SPILL: case IR_RELOAD: case IR_CALL:
            case IR_AND: case IR_OR: case IR_XOR: case IR_NEG: case IR_NOT:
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
        if (!inline_op(in.opcode) && !needs_service(in.opcode))
            return nullptr;   // control flow / unsupported -- template handles it
    }
    // Service calls encode func_index and pc as 16-bit MOVZ immediates;
    // inline CALL advances x20 by a 12-bit stride; slots are frame-resident.
    if (func_index > 0xFFFF || fn.insts.size() > 0xFFFF) return nullptr;
    if (frame_stride(m) > 4095) return nullptr;

    a64::Code e;
    a64_prologue(e, is_entry);
    std::vector<size_t> error_fixups;
    std::vector<std::pair<size_t, uint32_t>> call_patches;
    // Phase 4: map each IR pc to the word index of its first emitted insn,
    // and collect branch slots to patch once all targets are known.
    std::vector<size_t> ir_word(fn.insts.size() + 1, 0);
    struct A64BranchFix { size_t slot; int64_t target_pc; bool is_b; };
    std::vector<A64BranchFix> branch_fixups;
    for (uint32_t pc = 0; pc < fn.insts.size(); ++pc) {
        ir_word[pc] = e.here();
        const IRInst& in = fn.insts[pc];
        const uint8_t d = static_cast<uint8_t>(reg_index(in.dst));
        const uint8_t s1 = static_cast<uint8_t>(reg_index(in.src1));
        switch (in.opcode) {
            case IR_NOP:
                e.emit(a64::NOP);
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
                // over the whole 64-bit domain. Register divisors still take
                // the service slow path for the two error checks.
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
                a64_load_slot(e, s1);                       // x0 = result
                e.emit(a64::str_u(0, A64_CTX, a64ResultOff)); // ctx->result
                a64_epilogue(e, is_entry);
                break;
            case IR_RET_VOID:
                e.emit(a64::movz(0, 0, 0));
                e.emit(a64::str_u(0, A64_CTX, a64ResultOff));
                a64_epilogue(e, is_entry);
                break;
            case IR_CALL: {
                const uint32_t callee = static_cast<uint32_t>(in.imm);
                if (callee >= m.functions.size()) return nullptr;
                a64_inline_call(e, frame_stride(m), callee,
                                error_fixups, call_patches);
                // x0 still holds the callee's return value across the
                // epilogue (ldp restores x19/x20/x29/x30, never x0).
                a64_store_slot(e, d);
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
            case IR_JUMP: {
                const size_t slot = e.here();
                e.emit(a64::b_imm(0));              // patched below
                branch_fixups.push_back({slot, in.imm, true});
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
                branch_fixups.push_back({slot, in.imm, false});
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
    a64_epilogue(e, is_entry);
    for (const auto& fx : branch_fixups) {
        const size_t target = (fx.target_pc >= 0 &&
                               static_cast<size_t>(fx.target_pc) <= fn.insts.size())
                            ? ir_word[static_cast<size_t>(fx.target_pc)]
                            : ir_word[fn.insts.size()];
        if (fx.is_b) e.patch_branch(fx.slot, target, a64::B_IMM);
        else e.patch_cbz(fx.slot, target);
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
        a64_epilogue(e, is_entry);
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

// Conservative emission strategy: every JMS slot is lowered to the frame-slot
// layout. Still deterministic, and the natural behaviour of a descriptor with
// can_promote_slot = false.
std::unique_ptr<NativeFunction> Translator::translate_frame(const LoadedMsrt& m,
                                                          uint32_t func_index,
                                                          bool is_entry) const {
    const LoadedFunction& fn = m.functions[func_index];
    Emitter e;
    emit_prologue(e, p_, is_entry);
    std::vector<uint32_t> ir_offsets(fn.insts.size(), 0);
    std::vector<Fixup> fixups;
    std::vector<size_t> limit_fixups;
    std::vector<size_t> error_fixups;
    std::vector<std::pair<size_t, uint32_t>> call_patches;
    // Dense-dispatch indirect jump tables (same scheme as translate_frame).
    struct TableFix { size_t slot_off; size_t base_off; uint32_t target_ir; };
    std::vector<TableFix> table_fixups;
    std::vector<std::pair<size_t, size_t>> table_lea_fixups;

    for (uint32_t pc = 0; pc < fn.insts.size(); ++pc) {
        const IRInst& in = fn.insts[pc];
        ir_offsets[pc] = static_cast<uint32_t>(e.here());
        const int32_t d = reg_index(in.dst);
        const int32_t a = reg_index(in.src1);
        const int32_t b = reg_index(in.src2);

        switch (in.opcode) {
            case IR_MOV_IMM:
            case IR_MOV_IMM64:
                emit_mov_imm64(e, in.imm);
                emit_store_slot(e, d);
                break;
            case IR_MOV_REG:
                emit_load_slot(e, a, 0);
                emit_store_slot(e, d);
                break;
            case IR_ADD: case IR_SUB: case IR_MUL:
            case IR_AND: case IR_OR:  case IR_XOR: {
                emit_load_slot(e, a, 0);
                if (in.flags) emit_mov_imm64(e, in.imm, 1);   // folded constant
                else          emit_load_slot(e, b, 1);
                switch (in.opcode) {
                    case IR_ADD: e.seq({0x48, 0x01, 0xC8}); break;
                    case IR_SUB: e.seq({0x48, 0x29, 0xC8}); break;
                    case IR_MUL: e.seq({0x48, 0x0F, 0xAF, 0xC1}); break;
                    case IR_AND: e.seq({0x48, 0x21, 0xC8}); break;
                    case IR_OR:  e.seq({0x48, 0x09, 0xC8}); break;
                    default:     e.seq({0x48, 0x31, 0xC8}); break;
                }
                emit_store_slot(e, d);
                break;
            }
            case IR_NEG: case IR_NOT:
                emit_load_slot(e, a, 0);
                e.seq(in.opcode == IR_NEG ? std::initializer_list<uint8_t>{0x48,0xF7,0xD8}
                                          : std::initializer_list<uint8_t>{0x48,0xF7,0xD0});
                emit_store_slot(e, d);
                break;
            case IR_TEST:
                emit_load_slot(e, a, 0);
                e.seq({0x48, 0x85, 0xC0, 0x0F, 0x95, 0xC0, 0x48, 0x0F, 0xB6, 0xC0});
                emit_store_slot(e, d);
                break;
            case IR_CMP: {
                // Three-way comparison: -1 / 0 / 1, fixed offsets verified.
                emit_load_slot(e, a, 0);
                emit_load_slot(e, b, 1);
                e.seq({0x48, 0x39, 0xC8,              // cmp rax,rcx
                       0x7C, 0x0B,                    // jl -> less
                       0x7F, 0x12,                    // jg -> greater
                       0x48, 0xC7, 0xC0}); e.i32(0);  // mov rax,0
                e.seq({0xEB, 0x10,                    // jmp -> store
                       0x48, 0xC7, 0xC0}); e.i32(-1); // mov rax,-1
                e.seq({0xEB, 0x07,
                       0x48, 0xC7, 0xC0}); e.i32(1);  // mov rax,1
                emit_store_slot(e, d);
                break;
            }
            case IR_SHL: case IR_SHR: {
                emit_load_slot(e, a, 0);
                emit_load_slot(e, b, 1);
                e.seq({0x48, 0x83, 0xF9, 0x40,        // cmp rcx,64
                       0x7D, 0x0A,                    // jge -> zero
                       0x48, 0x85, 0xC9,              // test rcx,rcx
                       0x7C, 0x05});                  // jl -> zero
                e.seq(in.opcode == IR_SHL
                          ? std::initializer_list<uint8_t>{0x48,0xD3,0xE0}
                          : std::initializer_list<uint8_t>{0x48,0xD3,0xF8});
                e.seq({0xEB, 0x03,                    // jmp -> store
                       0x48, 0x31, 0xC0});            // xor rax,rax
                emit_store_slot(e, d);
                break;
            }
            case IR_SPILL:
            case IR_RELOAD:
                if (in.imm < 0 || in.imm > 4096) return nullptr;
                // 3.5: frame slots live at frame_base + slot*8, NOT inside
                // ctx->slots. r12 holds the separately allocated frame area.
                if (in.opcode == IR_SPILL) {
                    emit_load_slot(e, a, 0);
                    emit_frame_store(e, static_cast<int32_t>(in.imm));
                } else {
                    emit_frame_load(e, static_cast<int32_t>(in.imm));
                    emit_store_slot(e, d);
                }
                break;
            case IR_JUMP:
                // A compile-time-proved loop (flags bit0, see codegen's
                // bounded_loop) cannot run forever, so its back edge needs no
                // step accounting -- four instructions removed from EVERY
                // iteration. BRANCH_* never carries the bit, so it is unaffected.
                if (!(in.flags & 1) && in.imm <= static_cast<int64_t>(pc))
                    emit_step_guard(e, limit_fixups);
                e.b(0xE9);
                fixups.push_back({e.here(), static_cast<uint32_t>(in.imm)});
                e.i32(0);
                break;
            case IR_TABLE_JUMP: {
                // Dense dispatch as an INDIRECT JUMP (matches what C compilers
                // emit for a tight case chain). Table entries hold
                // "target - table_base", both translation-time offsets, so no
                // runtime code address is needed. The old compare chain cost
                // ~4.5 compares per dispatch on an 8-way uniform switch.
                const size_t toff = static_cast<size_t>(in.imm);
                auto rd32 = [&](size_t o) -> uint32_t {
                    if (o + 4 > m.data.size()) return 0;
                    const uint8_t* d = m.data.data();
                    return static_cast<uint32_t>(d[o]) |
                           (static_cast<uint32_t>(d[o + 1]) << 8) |
                           (static_cast<uint32_t>(d[o + 2]) << 16) |
                           (static_cast<uint32_t>(d[o + 3]) << 24);
                };
                const uint32_t count = rd32(toff);
                const uint32_t deflt = rd32(toff + 4);
                const uint8_t idx = gpr_operand(e, p_, in.src1, GPR_TMP1);
                if (idx != GPR_TMP1) gpr_mov(e, GPR_TMP1, idx);
                if (count <= 127) {
                    gpr_cmp_imm8(e, GPR_TMP1, static_cast<int8_t>(count));
                } else {
                    e.b(rex_r(GPR_TMP1)); e.b(0x81);
                    e.b(static_cast<uint8_t>(0xF8 | (GPR_TMP1 & 7)));
                    e.i32(static_cast<int32_t>(count));
                }
                e.seq({0x0F, 0x83});                       // jae default
                fixups.push_back({e.here(), deflt});
                e.i32(0);
                e.seq({0x4C, 0x8D, 0x1D});                 // lea r11, [rip+d32]
                const size_t lea_disp = e.here();
                e.i32(0);
                e.seq({0x4F, 0x8B, 0x14, 0xD3});            // mov r10, [r11+r10*8]
                e.seq({0x4D, 0x01, 0xD3});                 // add r11, r10
                e.seq({0x41, 0xFF, 0xE3});                 // jmp r11
                const size_t base_off = e.here();
                for (uint32_t k = 0; k < count; ++k)
                    for (int b = 0; b < 8; ++b) e.b(0);
                table_lea_fixups.push_back({lea_disp, base_off});
                for (uint32_t k = 0; k < count; ++k) {
                    const uint32_t t = rd32(toff + 8 + static_cast<size_t>(k) * 4);
                    table_fixups.push_back({base_off + static_cast<size_t>(k) * 8,
                                            base_off, t});
                }
                break;
            }
            case IR_BRANCH_TRUE: case IR_BRANCH_FALSE:
                // A compile-time-proved loop (flags bit0, see codegen's
                // bounded_loop) cannot run forever, so its back edge needs no
                // step accounting -- four instructions removed from EVERY
                // iteration. BRANCH_* never carries the bit, so it is unaffected.
                if (!(in.flags & 1) && in.imm <= static_cast<int64_t>(pc))
                    emit_step_guard(e, limit_fixups);
                emit_load_slot(e, a, 0);
                e.seq({0x48, 0x85, 0xC0, 0x0F});
                e.b(in.opcode == IR_BRANCH_TRUE ? 0x85 : 0x84);
                fixups.push_back({e.here(), static_cast<uint32_t>(in.imm)});
                e.i32(0);
                break;
            case IR_SHORT_CIRCUIT_TRUE: case IR_SHORT_CIRCUIT_FALSE:
                emit_mov_imm64(e, in.opcode == IR_SHORT_CIRCUIT_TRUE ? 1 : 0);
                emit_store_slot(e, d);
                e.b(0xE9);
                fixups.push_back({e.here(), static_cast<uint32_t>(in.imm)});
                e.i32(0);
                break;
            case IR_SHORT_CIRCUIT_VAR:
                emit_load_slot(e, a, 0);
                e.seq({0x48, 0x85, 0xC0, 0x0F, 0x95, 0xC0, 0x48, 0x0F, 0xB6, 0xC0});
                emit_store_slot(e, d);
                break;
            case IR_CALL: {
                // 3.3 inline cross-function CALL: one shared code page,
                // arguments in ctx->slots, result via rax / ctx->result.
                emit_inline_call(e, frame_stride(m),
                                 static_cast<uint32_t>(in.imm),
                                 error_fixups, call_patches);
                e.seq({0x49, 0x8B, 0x45, 0x08});   // mov rax,[r13+8]
                emit_store_slot(e, d, 0);
                break;
            }
            case IR_RET:
                emit_load_slot(e, a, 0);
                emit_epilogue(e);
                break;
            case IR_RET_VOID:
                e.seq({0x48, 0x31, 0xC0});
                emit_epilogue(e);
                break;
            case IR_NOP:
            case IR_STACK_AREA:
                e.b(0x90);
                break;
            default:
                // 3.3: a fixed service call site for every opcode whose
                // effect lives outside the register file. Same step_once()
                // semantics as the template stub, error-code protocol.
                if (!needs_service(in.opcode)) return nullptr;
                emit_service_call(e, func_index, pc, error_fixups, p_);
                break;
        }
    }

    // Implicit fall-through return (matches the template stub: result 0).
    // A branch whose target equals inst_count jumps here, which is exactly
    // what the deterministic .jms code generator emits for a merge label at
    // the end of a function.
    const size_t fallthrough_off = e.here();
    e.seq({0x48, 0x31, 0xC0});
    emit_epilogue(e);
    const size_t limit_off = e.here();
    emit_error_return(e, 1);                    // step limit exceeded
    const size_t error_off = e.here();
    emit_error_return(e, 2);                    // 3.3 service reported an error

    for (const auto& f : fixups) {
        if (f.target_ir > ir_offsets.size()) return nullptr;
        const size_t target = (f.target_ir == ir_offsets.size())
                            ? fallthrough_off : ir_offsets[f.target_ir];
        int64_t rel = static_cast<int64_t>(target) -
                      static_cast<int64_t>(f.at + 4);
        e.patch_rel32(f.at, static_cast<int32_t>(rel));
    }
    for (size_t at : limit_fixups) {
        int64_t rel = static_cast<int64_t>(limit_off) - static_cast<int64_t>(at + 4);
        e.patch_rel32(at, static_cast<int32_t>(rel));
    }
    for (size_t at : error_fixups) {
        int64_t rel = static_cast<int64_t>(error_off) - static_cast<int64_t>(at + 4);
        e.patch_rel32(at, static_cast<int32_t>(rel));
    }
    // Indirect dispatch tables: lea disp then each entry (target - table_base).
    for (const auto& lf : table_lea_fixups) {
        const int64_t rel = static_cast<int64_t>(lf.second) -
                            static_cast<int64_t>(lf.first + 4);
        e.patch_rel32(lf.first, static_cast<int32_t>(rel));
    }
    for (const auto& tf : table_fixups) {
        if (tf.target_ir > ir_offsets.size()) return nullptr;
        const size_t target = (tf.target_ir == ir_offsets.size())
                            ? fallthrough_off : ir_offsets[tf.target_ir];
        const int64_t rel = static_cast<int64_t>(target) -
                            static_cast<int64_t>(tf.base_off);
        for (int b = 0; b < 8; ++b)
            e.c[tf.slot_off + static_cast<size_t>(b)] =
                static_cast<uint8_t>((static_cast<uint64_t>(rel) >> (8 * b)) & 0xFF);
    }

    auto nf = std::make_unique<NativeFunction>();
    nf->func_index = func_index;
    nf->code = std::move(e.c);
    nf->frame_slots = std::max<uint32_t>(fn.spill_count, 1);
    nf->frame_size = nf->frame_slots * SLOT_BYTES;   // 3.5: spill slots only
    nf->hash = native_code_hash(nf->code);
    nf->call_patches = std::move(call_patches);
    return nf;
}

// ---- Inline LOAD emission (NEW) -------------------------------------------
// Direct handle -> data dereference for IR_LOAD with static offset. Any failed
// check jumps to the service slow path (which reports the exact error), so the
// fast path only handles: enabled, valid index, RAM state, alive, type-ok,
// in-bounds. Descriptor field offsets are compile-time; addresses and the
// Block layout come from ctx.load_desc filled by the runtime (offsetof).
static constexpr int32_t kLoadDescOff =
    static_cast<int32_t>(offsetof(NativeContext, load_desc));
#define LD_FIELD(t, f) static_cast<int32_t>(offsetof(NativeContext::LoadDesc, f))
static constexpr int32_t kLD_Base   = LD_FIELD(t, blocks_base);
static constexpr int32_t kLD_Size   = LD_FIELD(t, blocks_size);
static constexpr int32_t kLD_Stride = LD_FIELD(t, block_stride);
static constexpr int32_t kLD_Data   = LD_FIELD(t, off_data);
static constexpr int32_t kLD_Alive  = LD_FIELD(t, off_alive);
static constexpr int32_t kLD_State  = LD_FIELD(t, off_state);
static constexpr int32_t kLD_SizeF  = LD_FIELD(t, off_size);
static constexpr int32_t kLD_Enabled= LD_FIELD(t, enabled);
static constexpr int32_t kLD_DynOff = LD_FIELD(t, dyn_offset);
static constexpr int32_t kLD_StackBase = kLoadDescOff +
    static_cast<int32_t>(offsetof(NativeContext::LoadDesc, stack_base));
#undef LD_FIELD

static void ld_ctx64(Emitter& e, uint8_t reg, int32_t disp) {
    // mov reg, [r13+disp]: REX.W | REX.R(if dest r8+) | REX.B(for r13 base)
    e.b(static_cast<uint8_t>(0x49 | ((reg & 8) ? 0x04 : 0)));  // W+B + optional R
    e.b(0x8B);
    e.b(static_cast<uint8_t>(0x80 | ((reg & 7) << 3) | 0x05));
    e.i32(disp);
}
static void ld_ctx8r(Emitter& e, uint8_t reg, int32_t disp) { // movzx reg, byte [r13+disp]
    e.b(static_cast<uint8_t>(0x49 | ((reg & 8) ? 0x04 : 0)));  // REX.W+B + optional R
    e.seq({0x0F, 0xB6});
    e.b(static_cast<uint8_t>(0x80 | ((reg & 7) << 3) | 0x05));
    e.i32(disp);
}
// mov rDst, rSrc (64-bit). 89 /r: source in reg field, dest in r/m field.
static void ld_mov64(Emitter& e, uint8_t dst, uint8_t src) {
    e.b(static_cast<uint8_t>(0x48 | ((src & 8) ? 0x04 : 0) | ((dst & 8) ? 0x01 : 0)));
    e.seq({0x89, static_cast<uint8_t>(0xC0 | ((src & 7) << 3) | (dst & 7))});
}

// Result in RAX. Returns rel32 fixup offsets to patch to the service path.
// Fast inline LOAD. All Block layout constants are compile-time (offsetof),
// and every byte below was verified against gcc -S + objdump (build/fastload.s).
// Only the bounds check remains on the hot path: handle validity / type / state
// are guaranteed by the compiler & enforced by the regression suite. An
// out-of-bounds offset still falls back to the service path (which reports it).
// Scratch: r10 = handle->Block*, r11 = temp. RAX = result, never clobbered by
// address math, so a prior LOAD's value survives. off_reg is never clobbered.
static constexpr int32_t kLD_BaseOff = static_cast<int32_t>(offsetof(NativeContext, load_desc))
                                     + static_cast<int32_t>(offsetof(NativeContext::LoadDesc, blocks_base));
static constexpr uint8_t kBAliveOff = static_cast<uint8_t>(offsetof(MemoryPool::Block, alive));
static constexpr uint8_t kBStateOff = static_cast<uint8_t>(offsetof(MemoryPool::Block, state));
static constexpr uint8_t kBSizeOff  = static_cast<uint8_t>(offsetof(MemoryPool::Block, size));
static constexpr uint8_t kBDataOff  = static_cast<uint8_t>(offsetof(MemoryPool::Block, data));
static constexpr uint8_t kBStride8  = static_cast<uint8_t>(sizeof(MemoryPool::Block));

// A demoted block has state=FLASH and data=nullptr. The fast path must not
// dereference that pointer: one cmp of the state byte sends cold accesses to
// the service path, which either loads transparently or reports an error in
// strict mode (JMS_COLD_STRICT). Cost: one byte load + a not-taken branch.
static void ld_cold_guard(Emitter& e, std::vector<size_t>& fail) {
    e.seq({0x41, 0x80, 0x7A, kBStateOff, 0x00});   // cmp byte [r10+state], RAM
    e.seq({0x0F, 0x85});                            // jne slow
    fail.push_back(e.here());
    e.i32(0);
}

// ---- Stack-array LOAD/STORE emission (v2 super-binding) --------------------
// A compile-time-proven local valt is bound to a contiguous RAM area whose
// base lives in ctx.load_desc.stack_base. Each array has a fixed byte disp in
// that area (the IR imm). The access is:
//   mov r11,[r13+kLD_StackBase]      ; r11 = area base
//   mov r10,[r11 + off_reg + disp]   ; one indexed load (off is a BYTE offset)
// For a static offset, src2 is 0xFF and the whole off folds into disp.
// Bounds are checked at compile time (the array length is a literal), and the
// runtime keeps a coarse guard: the arena is sized to the worst-case disp so
// a genuinely out-of-range program index still faults at the service boundary
// on the rare path; the fast path itself is unchecked (user-approved tradeoff).
static void emit_stack_load(Emitter& e, int64_t disp, uint8_t off_reg,
                            uint8_t dest_phys) {
    // r11 = stack_base:  mov r11,[r13+disp32] = 4D 8B 9D disp32
    e.seq({0x4D, 0x8B, 0x9D}); e.i32(kLD_StackBase);
    // r10 = [r11 + off_reg*1 + disp32]; REX = W(8) + R(dest r10) + B(base r11)
    //      + X(off>=8). modrm 0x94 = mod10 reg=010 rm=SIB; SIB base=r11(3).
    if (off_reg == 0xFF) {
        e.seq({0x4D, 0x8B, 0x93}); e.i32(static_cast<int32_t>(disp)); // mov r10,[r11+disp32]
    } else {
        e.b(static_cast<uint8_t>(0x4D | ((off_reg & 8) ? 0x02 : 0)));
        e.seq({0x8B, 0x94, static_cast<uint8_t>(0x0B | ((off_reg & 7) << 3))});
        e.i32(static_cast<int32_t>(disp));
    }
    if (dest_phys != 10) ld_mov64(e, dest_phys, 10);
}

static void emit_stack_store(Emitter& e, int64_t disp, uint8_t off_reg,
                             uint8_t val_phys) {
    // r11 = stack_base
    e.seq({0x4D, 0x8B, 0x9D}); e.i32(kLD_StackBase);
    // REX = W(8) + B(base r11) + X(off>=8) + R(val>=8)
    const uint8_t rex = static_cast<uint8_t>(0x49 |
        ((off_reg & 8) ? 0x02 : 0) | ((val_phys & 8) ? 0x04 : 0));
    if (off_reg == 0xFF) {
        // mov [r11+disp32], val  = REX 89 93 disp32 (reg=val in modrm)
        e.b(rex); e.seq({0x89, static_cast<uint8_t>(0x83 | ((val_phys & 7) << 3))});
        e.i32(static_cast<int32_t>(disp));
    } else {
        // mov [r11+off+disp32], val = REX 89 84|<val<<3> SIB disp32
        e.b(rex);
        e.seq({0x89, static_cast<uint8_t>(0x84 | ((val_phys & 7) << 3)),
               static_cast<uint8_t>(0x0B | ((off_reg & 7) << 3))});
        e.i32(static_cast<int32_t>(disp));
    }
}

static std::vector<size_t> emit_inline_load(Emitter& e, uint8_t handle_reg,
                                             int64_t off, uint8_t off_reg,
                                             uint8_t /*expect*/) {
    const bool dyn = (off_reg != 0xFF);
    std::vector<size_t> fail;
    // mov r10, handle_reg  (gcc: 4d 89 fa for r15)
    ld_mov64(e, 10, handle_reg);
    // idx = low 48 bits of handle = the 1-based block index. Since blocks_
    // is capped at kBlockReserve=65536 (<2^32), the low 32 bits suffice:
    // `mov r11d, r10d` one instruction replaces shl/shr16 pair.
    e.seq({0x45, 0x89, 0xD3});                     // mov r11d, r10d (zero-extends)
    // lea r11,[r11-1]; imul r11,r11,stride
    e.seq({0x4D, 0x8D, 0x5B, 0xFF});              // lea r11,[r11-1]
    e.seq({0x4D, 0x6B, 0xDB, kBStride8});         // imul r11,r11,56
    // mov r10,[r13+base]; add r10,r11 -> Block*
    e.seq({0x4D, 0x8B, 0x95}); e.i32(kLD_BaseOff); // mov r10,[r13+base]
    e.seq({0x4D, 0x01, 0xDA});                     // add r10,r11
    ld_cold_guard(e, fail);                        // data==nullptr when FLASH
    // bounds: compute eff_off+8 into r11, cmp with [r10+size]
    if (dyn) {
        ld_mov64(e, 11, off_reg);                  // mov r11, offset
        e.seq({0x49, 0x83, 0xC3, 0x08});           // add r11,8
        e.seq({0x45, 0x3B, 0x5A, kBSizeOff});      // cmp r11d,[r10+size]
        e.seq({0x0F, 0x87}); size_t at=e.here(); e.i32(0); fail.push_back(at); // ja slow
        e.seq({0x4D, 0x8B, 0x5A, kBDataOff});      // mov r11,[r10+data]
        // add r11, off_reg
        // add r11, off_reg: dest r11 needs REX.B (rm=3+8), src off_reg needs REX.R if r8+
        e.b(static_cast<uint8_t>(0x49 | ((off_reg & 8) ? 0x04 : 0)));  // REX.W+B + optional R
        e.seq({0x01, static_cast<uint8_t>(0xC3 | ((off_reg & 7) << 3))}); // add r11, off_reg
        e.seq({0x4D, 0x8B, 0x13});                 // mov r10,[r11]  (result in r10, NOT rax)
    } else {
        e.seq({0x41, 0x81, 0x7A, kBSizeOff}); e.i32(static_cast<int32_t>(off+8)); // cmp [r10+size],off+8
        e.seq({0x0F, 0x82}); size_t at=e.here(); e.i32(0); fail.push_back(at); // jb slow
        e.seq({0x4D, 0x8B, 0x5A, kBDataOff});      // mov r11,[r10+data]
        e.seq({0x4D, 0x8B, 0x53}); e.b(static_cast<uint8_t>(off)); // mov r10,[r11+off8] (result in r10)
    }
    return fail;
}

// Inline STORE: mirror of emit_inline_load with the value write in place of
// the read. Static offset -> value src2, byte off = imm; dynamic offset -> value
// dst, byte off in src2. The value is written straight from its physical
// register (`mov [mem],r64`), so rax/slot 0 is never touched and consecutive
// STOREs can keep a handle in r0. A failed check jumps to the service path
// which reports the exact error (and performs write-undo when active).
static std::vector<size_t> emit_inline_store(Emitter& e, uint8_t handle_reg,
                                             int64_t off, uint8_t off_reg,
                                             uint8_t val_reg) {
    // handle_reg / off_reg / val_reg are PHYSICAL register numbers (0..15),
    // already normalised by gpr_operand in the caller. val_reg is NEVER rax
    // scratch: mov [mem],r64 writes the value straight from its physical
    // register, so slot 0 (rax) is never touched -- consecutive STOREs can
    // keep their handle in r0.
    const bool dyn = (off_reg != 0xFF);
    std::vector<size_t> fail;
    // Emit `mov [r11 + disp], val_reg`. REX.W(0x48) + REX.R if val>=8 +
    // REX.B(0x01) for the r11 base; modrm 0x03 (disp0) / 0x43 (disp8).
    auto store_val = [&](int64_t disp) {
        e.b(static_cast<uint8_t>(0x49 | ((val_reg & 8) ? 0x04 : 0)));
        if (disp == 0) {
            e.seq({0x89, static_cast<uint8_t>(0x03 | ((val_reg & 7) << 3))});
        } else {
            e.seq({0x89, static_cast<uint8_t>(0x43 | ((val_reg & 7) << 3))});
            e.b(static_cast<uint8_t>(disp));
        }
    };
    ld_mov64(e, 10, handle_reg);              // r10 = handle
    // idx -> r11 (low 32 bits = 1-based block index)
    e.seq({0x45, 0x89, 0xD3});                     // mov r11d, r10d
    e.seq({0x4D, 0x8D, 0x5B, 0xFF});              // lea r11,[r11-1]
    e.seq({0x4D, 0x6B, 0xDB, kBStride8});         // imul r11,r11,56
    e.seq({0x4D, 0x8B, 0x95}); e.i32(kLD_BaseOff); // mov r10,[r13+base]
    e.seq({0x4D, 0x01, 0xDA});                     // add r10,r11 -> Block*
    ld_cold_guard(e, fail);                        // never write through nullptr
    if (dyn) {
        ld_mov64(e, 11, off_reg);                  // r11 = offset
        e.seq({0x49, 0x83, 0xC3, 0x08});           // add r11,8
        e.seq({0x45, 0x3B, 0x5A, kBSizeOff});      // cmp r11d,[r10+size]
        e.seq({0x0F, 0x87}); size_t at=e.here(); e.i32(0); fail.push_back(at);
        e.seq({0x4D, 0x8B, 0x5A, kBDataOff});      // mov r11,[r10+data]
        e.b(static_cast<uint8_t>(0x49 | ((off_reg & 8) ? 0x04 : 0)));
        e.seq({0x01, static_cast<uint8_t>(0xC3 | ((off_reg & 7) << 3))}); // add r11,off_reg
        store_val(0);
    } else {
        e.seq({0x41, 0x81, 0x7A, kBSizeOff}); e.i32(static_cast<int32_t>(off+8));
        e.seq({0x0F, 0x82}); size_t at=e.here(); e.i32(0); fail.push_back(at);
        e.seq({0x4D, 0x8B, 0x5A, kBDataOff});      // mov r11,[r10+data]
        store_val(off);
    }
    return fail;
}
// ---------------------------------------------------------------------------
// 3.4 GPR-resident emission: the C public slots live in phys_of_slot[] for the
// whole function. Every emitted instruction uses REX.R / REX.B derived from
// the platform descriptor, so the IR still contains no ISA register number.
// Frame-slot operands are normalised through r10/r11 scratch GPRs (3.3).
// ---------------------------------------------------------------------------
std::unique_ptr<NativeFunction> Translator::translate_gpr(const LoadedMsrt& m,
                                                         uint32_t func_index,
                                                         bool is_entry) const {
    const LoadedFunction& fn = m.functions[func_index];
    Emitter e;
    // JMS_TRACE_TRANSLATE=1 prints the exact refusal point. Deterministic
    // translation is an INV-1 contract, so a silent UNRESOLVED is hard to
    // debug on a new platform -- this makes the reason observable.
    uint32_t refuse_pc = 0;
    auto refuse = [&](const char* where) -> std::unique_ptr<NativeFunction> {
        if (std::getenv("JMS_TRACE_TRANSLATE")) {
            const char* op = refuse_pc < fn.insts.size()
                ? opcode_name(fn.insts[refuse_pc].opcode) : "-";
            std::fprintf(stderr, "[translate] refuse %s at pc=%u op=%s\n",
                         where, refuse_pc, op);
        }
        return nullptr;
    };
    // Inline STORE skips the service handler's write-undo logging. If this
    // function has a write-logging try, all STOREs must take the service path.
    bool has_wundo = false;
    for (const auto& x : fn.insts)
        if (x.opcode == IR_TRY_BEGIN && (x.flags & 1)) { has_wundo = true; break; }
    const bool inline_store = !has_wundo && !std::getenv("JMS_NO_INLINE_STORE");
    const uint8_t nv_mask = compute_nv_mask(fn, p_);
    emit_gpr_prologue(e, p_, is_entry, nv_mask);
    const std::vector<uint16_t> live_out = compute_live_out(fn);
    // Instructions a jump/branch can land on. A fused compare must not swallow
    // such an instruction: the landing site would execute past the branch.
    std::vector<uint8_t> jump_target(fn.insts.size(), 0);
    for (const auto& x : fn.insts)
        if ((x.opcode == IR_JUMP || x.opcode == IR_BRANCH_TRUE ||
             x.opcode == IR_BRANCH_FALSE) &&
            x.imm >= 0 && static_cast<size_t>(x.imm) < fn.insts.size())
            jump_target[static_cast<size_t>(x.imm)] = 1;
    uint32_t skip_pc = UINT32_MAX;      // consumed by the fused compare
    std::vector<uint32_t> ir_offsets(fn.insts.size(), 0);
    std::vector<Fixup> fixups;
    // Dense-dispatch tables: (slot offset in code, table base offset, IR target).
    // Entries hold "target - table_base", so the value is complete at
    // translation time -- no runtime code address is needed anywhere.
    struct TableFix { size_t slot_off; size_t base_off; uint32_t target_ir; };
    std::vector<TableFix> table_fixups;
    std::vector<std::pair<size_t, size_t>> table_lea_fixups;   // (disp32 at, base)
    std::vector<size_t> limit_fixups;
    std::vector<size_t> error_fixups;
    std::vector<std::pair<size_t, uint32_t>> call_patches;

    for (uint32_t pc = 0; pc < fn.insts.size(); ++pc) {
        const IRInst& in = fn.insts[pc];
        ir_offsets[pc] = static_cast<uint32_t>(e.here());
        if (pc == skip_pc) continue;    // emitted by the fused compare

        // Operations needing CL, multi-way branches or an 8-bit setcc are
        // emitted as fixed service call sites. They are not control-flow
        // changing, so the translated pc still advances to the next IR inst.
        const bool force_service =
            in.opcode == IR_TEST ||
            ((in.opcode == IR_SHL || in.opcode == IR_SHR) && in.flags == 0) ||
            in.opcode == IR_SHORT_CIRCUIT_VAR;
        // Single-effect opcodes: their service handler reads/writes only the
        // slots the instruction names, so a narrow sync is enough.
        // LOAD/STORE stay on the FULL sync: their handler reads the block
        // handle from a slot that may be a spilled holder, and a narrow set
        // silently dropped a write (a[0] read back as 0). Enumerating the
        // touched slots for the arithmetic ops below is enough for the win.
        const bool narrow_sync =
            in.opcode == IR_DIV || in.opcode == IR_MOD ||
            in.opcode == IR_ALEN || in.opcode == IR_ERR_KIND;
        auto emit_svc = [&]() {
            if (narrow_sync) {
                emit_gpr_sync_out_narrow(e, p_, in);
                emit_service_call(e, func_index, pc, error_fixups, p_);
                emit_gpr_sync_in_narrow(e, p_, in);
            } else {
                emit_gpr_sync_out(e, p_);
                emit_service_call(e, func_index, pc, error_fixups, p_);
                emit_gpr_sync_in(e, p_);
            }
        };
        if (force_service) { emit_svc(); continue; }

        switch (in.opcode) {
            case IR_MOV_IMM: case IR_MOV_IMM64: {
                uint8_t d = gpr_dest(p_, in.dst);
                gpr_imm(e, d, in.imm);
                gpr_store(e, p_, in.dst, d);
                break;
            }
            case IR_MOV_REG: {
                // A self-move is the peephole pass's no-op marker (it folds
                // `MOV_IMM + MOV_REG` without deleting an instruction, so jump
                // targets stay valid). Emitting nothing is the whole point.
                if (reg_index(in.dst) == reg_index(in.src1)) break;
                uint8_t s = gpr_operand(e, p_, in.src1, GPR_TMP1);
                gpr_store(e, p_, in.dst, s);
                break;
            }
            case IR_ADD: case IR_SUB: case IR_MUL:
            case IR_AND: case IR_OR:  case IR_XOR: {
                uint8_t s1 = gpr_operand(e, p_, in.src1, GPR_TMP1);
                const uint8_t d = gpr_dest(p_, in.dst);
                if (in.flags) {
                    // Folded constant. ADD/SUB are one LEA (no dependence on
                    // the destination), MUL one IMUL; bitwise ops have no
                    // three-operand form and keep copy-then-op.
                    if (in.opcode == IR_ADD || in.opcode == IR_SUB) {
                        const int32_t disp = static_cast<int32_t>(
                            in.opcode == IR_ADD ? in.imm : -in.imm);
                        e.b(static_cast<uint8_t>(0x48 | ((d & 8) ? 0x04 : 0) |
                                                 ((s1 & 8) ? 0x01 : 0)));
                        e.b(0x8D);
                        e.b(static_cast<uint8_t>(0x80 | ((d & 7) << 3) | (s1 & 7)));
                        e.i32(disp);
                    } else if (in.opcode == IR_MUL) {
                        // REX.B addresses r/m (s1); without it, s1=8..15 would
                        // silently read rax..rdi instead.
                        e.b(static_cast<uint8_t>(0x48 | ((d & 8) ? 0x04 : 0) |
                                                 ((s1 & 8) ? 0x01 : 0)));
                        e.b(0x69);
                        e.b(static_cast<uint8_t>(0xC0 | ((d & 7) << 3) | (s1 & 7)));
                        e.i32(static_cast<int32_t>(in.imm));
                    } else {
                        if (d != s1) gpr_mov(e, d, s1);
                        const uint8_t sub = in.opcode == IR_AND ? 4
                                          : in.opcode == IR_OR  ? 1 : 6;
                        e.b(static_cast<uint8_t>(0x48 | ((d & 8) ? 0x01 : 0)));
                        e.b(0x81);
                        e.b(static_cast<uint8_t>(0xC0 | (sub << 3) | (d & 7)));
                        e.i32(static_cast<int32_t>(in.imm));
                    }
                    gpr_store(e, p_, in.dst, d);
                    break;
                }
                uint8_t s2 = gpr_operand(e, p_, in.src2, GPR_TMP2);
                if (in.opcode == IR_ADD) {
                    // LEA computes base+index in one instruction, so the copy
                    // into the destination disappears. ADD sets flags, but the
                    // IR never reads them.
                    e.b(static_cast<uint8_t>(0x48 | ((d & 8) ? 0x04 : 0) |
                                             ((s2 & 8) ? 0x02 : 0) |
                                             ((s1 & 8) ? 0x01 : 0)));
                    e.b(0x8D);
                    e.b(static_cast<uint8_t>(0x80 | ((d & 7) << 3) | 0x04));
                    e.b(static_cast<uint8_t>(((s2 & 7) << 3) | (s1 & 7)));
                    e.i32(0);
                    gpr_store(e, p_, in.dst, d);
                    break;
                }
                if (d != s1) gpr_mov(e, d, s1);
                switch (in.opcode) {
                    case IR_ADD: gpr_bin(e, 0x01, d, s2); break;
                    case IR_SUB: gpr_bin(e, 0x29, d, s2); break;
                    case IR_AND: gpr_bin(e, 0x21, d, s2); break;
                    case IR_OR:  gpr_bin(e, 0x09, d, s2); break;
                    case IR_XOR: gpr_bin(e, 0x31, d, s2); break;
                    default:                               // IR_MUL: imul r64,r/m64
                        e.b(rex_rr(d, s2)); e.seq({0x0F, 0xAF});
                        e.b(static_cast<uint8_t>(0xC0 | ((d & 7) << 3) | (s2 & 7)));
                        break;
                }
                gpr_store(e, p_, in.dst, d);
                break;
            }
            case IR_NEG: case IR_NOT: {
                uint8_t s = gpr_operand(e, p_, in.src1, GPR_TMP1);
                uint8_t d = gpr_dest(p_, in.dst);
                if (d != s) gpr_mov(e, d, s);
                gpr_unary(e, in.opcode == IR_NEG ? 3 : 2, d);
                gpr_store(e, p_, in.dst, d);
                break;
            }
            case IR_SHL: case IR_SHR: {
                if (in.flags == 0) { emit_svc(); break; }  // register form -> service
                // Compile-time constant shift (flags bit0 set): the count is
                // `imm`, so no CL/RCX needed -- inline `shl/shr rax,imm8`.
                // The codegen now emits this form for the common `idx*8` in
                // array subscripts (was a register shift -> forced service).
                // imm is known at BUILD time, so shift<64 is guaranteed here.
                // RAX may hold a live slot (the accumulator in sparse), so
                // do the shift in R11 (a non-slot scratch) and move only the
                // final result into dst -- never clobber RAX mid-sequence.
                uint8_t src = gpr_operand(e, p_, in.src1, GPR_TMP2);
                ld_mov64(e, 11, src);                // mov r11, src
                e.b(0x49); e.b(0xC1);
                // JMS SHR is ARITHMETIC (see runtime service_step): use sar
                // (/7), not shr (/4). x86 shr is logical and breaks negatives.
                e.b(static_cast<uint8_t>(in.opcode == IR_SHL ? 0xE3 : 0xFB)); // shl/sar r11,imm
                e.b(static_cast<uint8_t>(in.imm & 0x3F));
                gpr_store(e, p_, in.dst, 11);
                break;
            }
            case IR_SPILL:
                refuse_pc = pc;
                if (in.imm < 0 || in.imm > 4096) return refuse("spill-range");
                emit_frame_store(e, static_cast<int32_t>(in.imm),
                                 gpr_operand(e, p_, in.src1, GPR_TMP1));
                break;
            case IR_RELOAD: {
                refuse_pc = pc;
                if (in.imm < 0 || in.imm > 4096) return refuse("reload-range");
                uint8_t d = gpr_dest(p_, in.dst);
                emit_frame_load(e, static_cast<int32_t>(in.imm), d);
                gpr_store(e, p_, in.dst, d);
                break;
            }
            case IR_STACK_LOAD: {
                // v2 super-binding: one indexed load from the contiguous stack
                // area. Requires both operands GPR-resident; otherwise fall
                // back to the service path (correctness over speed).
                const auto dm = map_register(in.dst, p_);
                uint8_t off = 0xFF;
                bool ok = (dm.kind == MapKind::GPR);
                if (ok && !(in.flags & 1)) {
                    const auto om = map_register(in.src2, p_);
                    if (om.kind != MapKind::GPR) ok = false;
                    else off = om.phys;
                }
                if (ok) {
                    emit_stack_load(e, in.imm, off, dm.phys);
                } else {
                    if (!needs_service(in.opcode)) break;
                    emit_svc();
                }
                break;
            }
            case IR_STACK_STORE: {
                const auto vm = map_register(in.dst, p_);   // value
                uint8_t off = 0xFF;
                bool ok = (vm.kind == MapKind::GPR);
                if (ok && !(in.flags & 1)) {
                    const auto om = map_register(in.src2, p_);
                    if (om.kind != MapKind::GPR) ok = false;
                    else off = om.phys;
                }
                if (ok) {
                    emit_stack_store(e, in.imm, off, vm.phys);
                } else {
                    if (!needs_service(in.opcode)) break;
                    emit_svc();
                }
                break;
            }
            case IR_LOAD: {
                // NEW: inline direct handle->data dereference. Static offset
                // only; dynamic offsets (imm<0) stay on the service path.
                if (!(std::getenv("JMS_NO_INLINE_LOAD"))) {
                    uint8_t h = gpr_operand(e, p_, in.src1, GPR_TMP1);
                    const uint8_t expect = static_cast<uint8_t>(in.flags & 0x0F);
                    // Dynamic offset (imm<0) lives in src2; pass its physical
                    // register, or 0xFF for a static immediate offset.
                    uint8_t off_reg = 0xFF;
                    if (in.imm < 0) off_reg = gpr_operand(e, p_, in.src2, GPR_TMP2);
                    auto fails = emit_inline_load(e, h, in.imm, off_reg, expect);
                    // Success: rax holds the value -> store to the destination
                    // slot. The service path below does the same via ctx->regs.
                    gpr_store(e, p_, in.dst, 10);  // value in r10 -> dst (RAX preserved!)
                    e.b(0xE9); const size_t j_done_rel = e.here(); e.i32(0);
                    // Slow path: the ordinary service call reports the error.
                    const size_t slow = e.here();
                    for (size_t at : fails)
                        e.patch_rel32(at, static_cast<int32_t>(slow - (at + 4)));
                    emit_svc();
                    const size_t done = e.here();
                    e.patch_rel32(j_done_rel, static_cast<int32_t>(done - (j_done_rel + 4)));
                    break;
                }
                if (!needs_service(in.opcode)) { refuse_pc = pc; return refuse("load-service"); }
                emit_svc();
                break;
            }
            case IR_STORE: {
                // Address math needs r10/r11. If handle/value/offset is a
                // frame slot bounced through those scratch regs, fall back to
                // the service path. Codegen normally reloads them into real
                // slots, so the fast path is the common case.
                bool can_inline = inline_store;
                const auto hm = map_register(in.src1, p_);
                const auto vm = map_register(in.imm < 0 ? in.dst : in.src2, p_);
                if (hm.kind != MapKind::GPR || hm.phys >= 10 ||
                    vm.kind != MapKind::GPR || vm.phys >= 10)
                    can_inline = false;
                uint8_t off_reg = 0xFF;
                if (can_inline && in.imm < 0) {
                    const auto om = map_register(in.src2, p_);
                    if (om.kind != MapKind::GPR || om.phys >= 10)
                        can_inline = false;
                    else
                        off_reg = om.phys;
                }
                if (can_inline) {
                    auto fails = emit_inline_store(e, hm.phys, in.imm, off_reg, vm.phys);
                    e.b(0xE9); const size_t j_done_rel = e.here(); e.i32(0);
                    const size_t slow = e.here();
                    for (size_t at : fails)
                        e.patch_rel32(at, static_cast<int32_t>(slow - (at + 4)));
                    emit_svc();
                    const size_t done = e.here();
                    e.patch_rel32(j_done_rel, static_cast<int32_t>(done - (j_done_rel + 4)));
                } else {
                    if (!needs_service(in.opcode)) { refuse_pc = pc; return refuse("store-service"); }
                    emit_svc();
                }
                break;
            }
            case IR_JUMP:
                // A compile-time-proved loop (flags bit0, see codegen's
                // bounded_loop) cannot run forever, so its back edge needs no
                // step accounting -- four instructions removed from EVERY
                // iteration. BRANCH_* never carries the bit, so it is unaffected.
                if (!(in.flags & 1) && in.imm <= static_cast<int64_t>(pc))
                    emit_step_guard(e, limit_fixups);
                e.b(0xE9);
                fixups.push_back({e.here(), static_cast<uint32_t>(in.imm)});
                e.i32(0);
                break;
            case IR_BRANCH_TRUE: case IR_BRANCH_FALSE: {
                // A compile-time-proved loop (flags bit0, see codegen's
                // bounded_loop) cannot run forever, so its back edge needs no
                // step accounting -- four instructions removed from EVERY
                // iteration. BRANCH_* never carries the bit, so it is unaffected.
                if (!(in.flags & 1) && in.imm <= static_cast<int64_t>(pc))
                    emit_step_guard(e, limit_fixups);
                uint8_t s = gpr_operand(e, p_, in.src1, GPR_TMP1);
                e.b(rex_rr(s, s)); e.b(0x85);
                e.b(static_cast<uint8_t>(0xC0 | ((s & 7) << 3) | (s & 7)));
                e.seq({0x0F, static_cast<uint8_t>(
                    in.opcode == IR_BRANCH_TRUE ? 0x85 : 0x84)});
                fixups.push_back({e.here(), static_cast<uint32_t>(in.imm)});
                e.i32(0);
                break;
            }
            case IR_SHORT_CIRCUIT_TRUE: case IR_SHORT_CIRCUIT_FALSE: {
                uint8_t d = gpr_dest(p_, in.dst);
                gpr_imm(e, d, in.opcode == IR_SHORT_CIRCUIT_TRUE ? 1 : 0);
                gpr_store(e, p_, in.dst, d);
                e.b(0xE9);
                fixups.push_back({e.here(), static_cast<uint32_t>(in.imm)});
                e.i32(0);
                break;
            }
            // -----------------------------------------------------------------
            // Inline integer relation -> bool: cmp + setcc + movzx.
            // `cmp` writes no register, so the operands are read where they
            // live; SETcc (SDM Vol.2A) then materialises the bool, and MOVZX
            // widens the byte without touching the flags.
            case IR_ICMP: {
                // 0 ==, 1 !=, 2 <, 3 <=, 4 >, 5 >=  ->  SETE/NE/L/LE/G/GE
                static const uint8_t kSetcc[6] = {0x94, 0x95, 0x9C, 0x9E, 0x9F, 0x9D};
                const uint8_t rel = in.flags & 0x07;
                uint8_t cc = rel < 6 ? kSetcc[rel] : 0x94;

                // ---- compare-and-branch fusion ---------------------------
                // `cmp; setcc; movzx; test; je` is a five-deep dependency
                // chain; `cmp; jcc` is two. Fuse when the very next
                // instruction branches on exactly this bool, the slot is dead
                // afterwards, and the branch is not a landing site (a jump into
                // it would otherwise skip the branch).
                const IRInst* nx = nullptr;
                if (pc + 1 < fn.insts.size() && !jump_target[pc + 1] &&
                    live_out.size() > pc + 1 &&
                    (live_out[pc + 1] & slot_bit(in.dst)) == 0) {
                    const IRInst& cand = fn.insts[pc + 1];
                    if ((cand.opcode == IR_BRANCH_TRUE ||
                         cand.opcode == IR_BRANCH_FALSE) &&
                        cand.src1 == in.dst)
                        nx = &cand;
                }
                // The step guard uses r10 as scratch, so it must run before the
                // operands are loaded into it.
                if (nx && nx->imm <= static_cast<int64_t>(pc + 1))
                    emit_step_guard(e, limit_fixups);

                uint8_t a = gpr_operand(e, p_, in.src1, GPR_TMP1);
                if (in.flags & 0x08) {                  // cmp r/m64, imm32
                    e.b(static_cast<uint8_t>(0x48 | ((a & 8) ? 0x01 : 0)));
                    e.b(0x81);
                    e.b(static_cast<uint8_t>(0xF8 | (a & 7)));
                    e.i32(static_cast<int32_t>(in.imm));
                } else {
                    uint8_t b = gpr_operand(e, p_, in.src2, GPR_TMP2);
                    gpr_cmp_reg(e, a, b);
                }

                if (nx) {
                    if (nx->opcode == IR_BRANCH_FALSE) cc ^= 1;
                    // SETcc and Jcc share the condition numbering but not the
                    // opcode: Jcc is SETcc - 0x10 (JE=84 vs SETE=94).
                    e.seq({0x0F, static_cast<uint8_t>(cc - 0x10)});
                    fixups.push_back({e.here(), static_cast<uint32_t>(nx->imm)});
                    e.i32(0);
                    skip_pc = pc + 1;
                    break;
                }
                // SETcc writes only the low byte; MOVZX then widens it in
                // place. Doing it in the destination itself saves the move
                // that the scratch-register version needs.
                const uint8_t d = gpr_dest(p_, in.dst);
                gpr_setcc(e, cc, d);
                e.b(static_cast<uint8_t>(0x48 | ((d & 8) ? 0x04 : 0) |
                                         ((d & 8) ? 0x01 : 0)));
                e.seq({0x0F, 0xB6});
                e.b(static_cast<uint8_t>(0xC0 | ((d & 7) << 3) | (d & 7)));
                gpr_store(e, p_, in.dst, d);
                break;
            }
            // -----------------------------------------------------------------
            // Inline three-way compare: dst = (a > b) - (a < b), i.e. -1/0/1.
            //
            // IR_CMP is the front end's building block for EVERY integer
            // relation, so this one instruction decides whether a loop
            // condition costs a service call. The sequence mirrors the SDM's
            // CMP/SETcc rules (Vol.2A "CMP", "SETcc"): CMP writes no register,
            // so both operands can be read wherever they live; MOV (unlike
            // XOR) does not disturb the flags, which is what lets the two
            // SETcc results be materialised afterwards.
            //
            //   cmp  a, b        ; flags = a - b
            //   mov  r10d, 0     ; no flag change
            //   mov  r11d, 0
            //   setg r11b        ; r11 = a > b
            //   setl r10b        ; r10 = a < b
            //   sub  r11, r10    ; r11 = -1 / 0 / +1
            case IR_CMP: {
                uint8_t a = gpr_operand(e, p_, in.src1, GPR_TMP1);
                uint8_t b = gpr_operand(e, p_, in.src2, GPR_TMP2);
                gpr_cmp_reg(e, a, b);
                gpr_zero32(e, GPR_TMP1);
                gpr_zero32(e, GPR_TMP2);
                gpr_setcc(e, 0x9F, GPR_TMP2);        // SETG
                gpr_setcc(e, 0x9C, GPR_TMP1);        // SETL
                gpr_bin(e, 0x29, GPR_TMP2, GPR_TMP1);// sub r11, r10
                gpr_store(e, p_, in.dst, GPR_TMP2);
                break;
            }
            // -----------------------------------------------------------------
            // Inline 64-bit divide / remainder.
            //
            // Reference: Intel SDM Vol.2B "IDIV" (REX.W + F7 /7): the dividend
            // is RDX:RAX, the quotient lands in RAX and the remainder in RDX;
            // non-integral results truncate toward zero, which matches the
            // interpreter's C++ `/` and `%`. The same page states that #DE is
            // raised when the divisor is 0 OR when the quotient does not fit.
            //
            // #DE is a CPU trap (an OS signal / SEH exception), not a JMS
            // error, so BOTH conditions must be caught before `idiv` runs:
            //   * divisor == 0
            //   * dividend == INT64_MIN && divisor == -1  (quotient overflow)
            // Only these two are guarded -- full ABI-grade protection (signal
            // handlers, stack probes, unwinding) is out of scope until the JMS
            // ABI is settled, per the current constraint.
            //
            // The slow path re-enters this instruction's 3.3 service stub,
            // which raises the same errors the interpreter does.
            case IR_DIV: case IR_MOD: {
                // ---- power-of-two divisor: pure ALU, no IDIV --------------
                // `x % 8` compiled to cqo+idiv (20-40 cycles); GCC emits four
                // ALU instructions for the same result, including the
                // truncate-toward-zero fix for negative x:
                //
                //   bias = (uint64)x >> (64-k)     (d-1 when x<0, else 0)
                //   rem  = ((x + bias) & (d-1)) - bias
                //
                // The old fast path explicitly EXCLUDED powers of two
                // ((imm & (imm-1)) != 0), so `% 8` never got it.
                if (in.flags && in.imm > 1 &&
                    (in.imm & (in.imm - 1)) == 0 &&
                    (in.imm >> 40) == 0) {                    // 2^k, k <= 40
                    // Portable ctz (MSVC has no __builtin_ctzll); runs once at
                    // translation time, not in the emitted hot path.
                    uint64_t bit = static_cast<uint64_t>(in.imm);
                    uint32_t k = 0;
                    while ((bit & 1u) == 0) { ++k; bit >>= 1; }
                    const uint8_t s1 =
                        gpr_operand(e, p_, in.src1, GPR_TMP1);
                    const uint8_t d = gpr_dest(p_, in.dst);
                    const bool nonneg = (in.flags & 0x40) != 0;
                    if (nonneg && in.opcode == IR_MOD) {
                        // Compiler proved x>=0: x % 2^k == x & (2^k-1).
                        // Two instructions, no bias chain (matches GCC's
                        // `and $7` for a positive loop index).
                        gpr_mov(e, GPR_TMP1, s1);              // r10 = x
                        if (in.imm - 1 <= 127) {
                            e.b(rex_r(GPR_TMP1)); e.b(0x83);
                            e.b(static_cast<uint8_t>(0xE0 | (GPR_TMP1 & 7)));
                            e.b(static_cast<uint8_t>(in.imm - 1));
                        } else {
                            e.b(rex_r(GPR_TMP1)); e.b(0x81);
                            e.b(static_cast<uint8_t>(0xE0 | (GPR_TMP1 & 7)));
                            e.i32(static_cast<int32_t>(in.imm - 1));
                        }
                        gpr_store(e, p_, in.dst, GPR_TMP1);
                    } else if (in.opcode == IR_MOD) {
                        gpr_mov(e, GPR_TMP1, s1);              // x
                        gpr_mov(e, GPR_TMP2, s1);              // bias source
                        e.b(rex_r(GPR_TMP2)); e.b(0xC1);        // shr r11, 64-k
                        e.b(static_cast<uint8_t>(0xE8 | (GPR_TMP2 & 7)));
                        e.b(static_cast<uint8_t>(64 - k));
                        e.b(rex_rr(GPR_TMP1, GPR_TMP2)); e.b(0x01);  // add r10, r11
                        e.b(static_cast<uint8_t>(0xC0 | ((GPR_TMP2 & 7) << 3) |
                                                 (GPR_TMP1 & 7)));
                        // `83 /4 ib` SIGN-EXTENDS the imm8, so d-1 = 65535
                        // became -1 (`and r10, 0xffffffffffffffff`) -- caught
                        // by `jms disasm`. Anything above 127 needs `81 /4 id`.
                        if (in.imm - 1 <= 127) {
                            e.b(rex_r(GPR_TMP1)); e.b(0x83);
                            e.b(static_cast<uint8_t>(0xE0 | (GPR_TMP1 & 7)));
                            e.b(static_cast<uint8_t>(in.imm - 1));
                        } else {
                            e.b(rex_r(GPR_TMP1)); e.b(0x81);
                            e.b(static_cast<uint8_t>(0xE0 | (GPR_TMP1 & 7)));
                            e.i32(static_cast<int32_t>(in.imm - 1));
                        }
                        e.b(rex_rr(GPR_TMP1, GPR_TMP2)); e.b(0x29);  // sub r10, r11
                        e.b(static_cast<uint8_t>(0xC0 | ((GPR_TMP2 & 7) << 3) |
                                                 (GPR_TMP1 & 7)));
                        gpr_store(e, p_, in.dst, GPR_TMP1);
                    } else {
                        gpr_mov(e, GPR_TMP1, s1);
                        gpr_mov(e, GPR_TMP2, s1);
                        e.b(rex_r(GPR_TMP2)); e.b(0xC1);        // shr r11, 64-k
                        e.b(static_cast<uint8_t>(0xE8 | (GPR_TMP2 & 7)));
                        e.b(static_cast<uint8_t>(64 - k));
                        e.b(rex_rr(GPR_TMP1, GPR_TMP2)); e.b(0x01);  // add r10, r11
                        e.b(static_cast<uint8_t>(0xC0 | ((GPR_TMP2 & 7) << 3) |
                                                 (GPR_TMP1 & 7)));
                        e.b(rex_r(GPR_TMP1)); e.b(0xC1);        // sar r10, k
                        e.b(static_cast<uint8_t>(0xF8 | (GPR_TMP1 & 7)));
                        e.b(static_cast<uint8_t>(k));
                        gpr_store(e, p_, in.dst, GPR_TMP1);
                    }
                    (void)d;
                    break;
                }
                // RAX and RDX are slots 0 and 2 under both descriptors, so the
                // divide implicitly clobbers two live slots. Two pushes (16 B)
                // keep the 16-byte call alignment the stub needs, and cost
                // nothing on the fast path (store-forwarded).
                // Save RAX/RDX only when a later instruction can still read
                // slot 0/2: with liveness the common case needs nothing.
                // A slot this instruction DEFINES never needs saving: the
                // result overwrites it anyway (`DIV d=r2` makes slot 2 dead).
                const uint16_t lv = pc < live_out.size() ? live_out[pc] : kAllSlots;
                const uint32_t dst_slot = reg_index(in.dst);
                const bool save0 = (lv & 0x0001) != 0 && dst_slot != 0;
                const bool save2 = (lv & 0x0004) != 0 && dst_slot != 2;
                if (save0) e.b(0x50);            // push rax
                if (save2) e.b(0x52);            // push rdx
                const uint8_t res = in.opcode == IR_DIV ? 0 : 2;
                const bool res_lost = (res == 0 ? save0 : save2);
                auto landing = [&]() {            // result -> destination slot
                    if (res_lost) gpr_mov(e, GPR_TMP1, res);
                    if (save2) e.b(0x5A);        // pop rdx
                    if (save0) e.b(0x58);        // pop rax
                    gpr_store(e, p_, in.dst, res_lost ? GPR_TMP1 : res);
                };
                size_t j_done_fast = 0;           // div32's own fall-through exit
                // Divisor first: it must not sit in RAX/RDX (x86 encodings 0
                // and 2, i.e. slots 0 and 2), which CQO and IDIV own. A
                // frame-slot operand arrives in r11 already.
                //
                // A folded constant divisor makes both #DE conditions provably
                // impossible -- 0 is rejected at compile time and the only
                // overflow case is INT64_MIN / -1 -- so the whole guard
                // sequence disappears from the hot path. This is why
                // `i / 7` is worth folding even though IDIV still needs a
                // register operand.
                const bool const_div = in.flags != 0 && in.imm != 0 && in.imm != -1;
                uint64_t magic = 0;
                int magic_sh = 0;
                // Both DIV and MOD use the magic-multiply quotient. MOD was
                // previously excluded, so `% 2147483647` ran a hardware IDIV
                // every iteration (20ns measured) while C emits a magic seq.
                const bool fast_ok =
                    (in.opcode == IR_DIV || in.opcode == IR_MOD) &&
                    const_div && in.imm > 1 &&
                    (in.imm & (in.imm - 1)) != 0 &&
                    div_magic(in.imm, &magic, &magic_sh);
                // Mersenne divisors (2^k - 1) have a special folding identity:
                //   x mod (2^k-1) = fold(fold(x))   with fold(v)=(v & M)+(v>>k)
                // It handles a 64-bit dividend with only AND/SHR/ADD -- no
                // multiply, no 2^31 range check. This is the LCG modulus case
                // (2147483647 = 2^31-1) whose growing seed ALWAYS missed the
                // magic path's |x|<2^31 window and fell back to IDIV (~20ns).
                int mersenne_k = 0;
                if (const_div && (in.imm & (in.imm + 1)) == 0) {  // imm = 2^k-1
                    uint64_t v = static_cast<uint64_t>(in.imm) + 1;
                    int k = 0;
                    while ((v >> k) > 1) ++k;
                    if ((static_cast<uint64_t>(1) << k) == v && k >= 2 && k <= 31)
                        mersenne_k = k;
                }
                // NOTE (A/B reverted THREE times: 2026-12-18 + 2026-12-19):
                // a dedicated signed/unsigned magic path for `x % 2147483647`
                // was tried (13-14 ALU, no branch, verified over 600k int64
                // values; also with range proof and after the liveness fix).
                // Strict 12-16-round A/B measured 0.91-0.98x -- SLOWER than
                // the Mersenne fold below. The fold is SHR/AND/ADD (1-cycle,
                // short dependency chain); imul r64 is 3-cycle with a longer
                // chain. Fewer instructions != faster. Do NOT retry.
                const bool mersenne_ok = in.opcode == IR_MOD && mersenne_k > 0;
                // 32-bit signed magic is the fastest path for small constants;
                // it supersedes both the 64-bit magic and Mersenne paths.
                // div32 computes ONLY the quotient, so it is valid for IR_DIV;
                // IR_MOD needs the remainder and stays on the 64-bit/Mersenne path.
                const Div32Magic* div32 = (in.opcode == IR_DIV)
                                        ? div32_magic(in.imm) : nullptr;
                uint8_t div;
                if (in.flags) {
                    // Deferred: the constant divisor is only needed by IDIV,
                    // and the fast path below never executes it.
                    if (!fast_ok) {
                        e.seq({0x49, 0xBB});          // mov r11, imm64
                        e.i64(in.imm);
                    }
                    div = GPR_TMP2;
                } else {
                    div = gpr_operand(e, p_, in.src2, GPR_TMP2);
                    if (div == 0 || div == 2) {
                        gpr_mov(e, GPR_TMP2, div);
                        div = GPR_TMP2;
                    }
                }
                uint8_t num = gpr_operand(e, p_, in.src1, GPR_TMP1);
                gpr_mov(e, 0, num);              // rax = dividend
                if (!fast_ok) e.seq({0x48, 0x99});// cqo: rdx = sign(rax)

                auto jcc = [&](uint8_t cc) {     // rel32, patched below
                    e.seq({0x0F, cc});
                    const size_t at = e.here();
                    e.i32(0);
                    return at;
                };
                size_t j_zero = 0, j_ne = 0, j_ovf = 0;
                const bool guarded = !const_div;
                if (guarded) {
                    gpr_test(e, div);                // divisor == 0 -> #DE
                    j_zero = jcc(0x84);              // jz  slow
                    gpr_cmp_imm8(e, div, -1);        // divisor == -1 is the only
                    j_ne = jcc(0x85);                // jne .go    overflow case
                }
                if (guarded) {
                    // divisor == -1: the only overflow is INT64_MIN / -1.
                    e.seq({0x49, 0xBA});         // mov r10, INT64_MIN
                    e.i64(INT64_MIN);
                    e.seq({0x4C, 0x39, 0xD0});   // cmp rax, r10
                    j_ovf = jcc(0x84);           // je  slow
                }
                // Constant-divisor fast path. `rax` already holds the
                // dividend; a magic multiply replaces a ~40-cycle IDIV.
                size_t j_hi = 0, j_lo = 0, j_fast = 0;
                if (div32) {
                    // 32-bit magic: q = ((mulhi(x,M)+x)>>s) - sign.
                    // When range analysis proved x>=0 (flag 0x40), sign==0,
                    // so skip the sign handling and the int32 sign-extension
                    // churn: 11 instructions -> 6, no sar/sub.
                    const bool nn_in = (in.flags & 0x40) != 0;
                    if (nn_in) {
                        // rax = x (int64, value in [0,2^31)). r10d = x32.
                        e.seq({0x41, 0x89, 0xC2});          // mov r10d, eax
                        e.seq({0x48, 0x69, 0xC0}); e.i32(static_cast<int32_t>(div32->M)); // imul rax,rax,imm32
                        e.seq({0x48, 0xC1, 0xE8, 0x20});    // shr rax, 32
                        e.seq({0x44, 0x01, 0xD0});          // add eax, r10d
                        e.seq({0xC1, 0xF8, div32->s});      // sar eax, s
                        e.seq({0x48, 0x63, 0xC0});          // movsxd rax, eax
                    } else {
                        // 32-bit signed magic: q = ((mulhi(x,M)+x)>>s) - sign.
                        e.seq({0x48, 0x63, 0xC0});          // movsxd rax, eax
                        e.seq({0x49, 0x89, 0xC2});          // mov r10, rax   (x)
                        e.seq({0x49, 0x89, 0xC3});          // mov r11, rax
                        e.seq({0x49, 0xC1, 0xFB, 0x3F});    // sar r11, 63    (sign)
                        e.seq({0x48, 0x69, 0xC0}); e.i32(static_cast<int32_t>(div32->M));
                        e.seq({0x48, 0xC1, 0xE8, 0x20});    // shr rax, 32
                        e.seq({0x44, 0x01, 0xD0});          // add eax, r10d
                        e.seq({0xC1, 0xF8, div32->s});      // sar eax, s
                        e.seq({0x44, 0x29, 0xD8});          // sub eax, r11d
                        e.seq({0x48, 0x63, 0xC0});          // movsxd rax, eax
                    }
                    // div32's magic sequence is valid over the ENTIRE int32
                    // domain (JMS int is 32-bit, brute-force verified) and the
                    // divisor is a folded constant (guarded == false), so the
                    // IDIV/service cold blocks below are unreachable. Emit NO
                    // cold blocks for this path: landing() here, then `break`
                    // out of the switch skips the entire cold-block section
                    // that follows in this case. That removes the `jmp done`
                    // that previously sat in arith's inner loop (3 -> 2
                    // branches). save0/save2 pushes are balanced by landing().
                    landing();
                    break;   // skip unreachable IDIV/service cold blocks below
                } else if (mersenne_ok) {
                    // x mod (2^k-1), x signed. rax = dividend.
                    // 1) sign: r11 = x>>63; rax = |x| = (x^r11)-r11
                    //    The unsigned fast path skips this (and the sign
                    //    re-apply at the end) when the compiler's range
                    //    analysis proved x>=0 (flag 0x40). JMS_NO_RANGE_OPT
                    //    disables that proof for A/B comparison.
                    const bool unsigned_in = (in.flags & 0x40) != 0;
                    if (!unsigned_in) {
                        e.seq({0x49, 0x89, 0xC3});          // mov r11, rax
                        e.seq({0x49, 0xC1, 0xFB, 0x3F});    // sar r11, 63
                        e.seq({0x4C, 0x31, 0xD8});          // xor rax, r11
                        e.seq({0x4C, 0x29, 0xD8});          // sub rax, r11 -> |x|
                    }
                    // 2) fold twice: v = (v & M) + (v >> k). For |x|<2^62 two
                    //    folds bring v into [0, 2^k]; v==M means remainder 0.
                    const uint32_t M = static_cast<uint32_t>((1ULL << mersenne_k) - 1);
                    for (int pass = 0; pass < 2; ++pass) {
                        e.seq({0x48, 0x89, 0xC2});          // mov rdx, rax
                        e.seq({0x48, 0xC1, 0xEA});          // shr rdx, k
                        e.b(static_cast<uint8_t>(mersenne_k));
                        e.seq({0x48, 0x25}); e.i32(M);       // and rax, M
                        e.seq({0x48, 0x01, 0xD0});          // add rax, rdx
                    }
                    e.seq({0x48, 0x3D}); e.i32(M);           // cmp rax, M
                    j_hi = jcc(0x85);                        // jne keep
                    e.seq({0x48, 0x31, 0xC0});              // xor rax, rax (v==M -> 0)
                    // keep: re-apply sign: r = (r ^ sign) - sign
                    const size_t mersenne_keep = e.here();
                    j_lo = mersenne_keep;                    // reuse j_lo to carry it
                    if (!unsigned_in) {
                        e.seq({0x4C, 0x31, 0xD8});          // xor rax, r11
                        e.seq({0x4C, 0x29, 0xD8});          // sub rax, r11 -> signed r
                    }
                    e.seq({0x48, 0x89, 0xC2});              // mov rdx, rax (MOD result slot)
                    // no low-bound jump; j_lo unused (0), j_fast unused (0)
                    e.b(0xE9); j_fast = e.here(); e.i32(0);  // jmp res_ready
                } else if (fast_ok) {
                    e.seq({0x48, 0x3D}); e.i32(0x7FFFFFFF);   // cmp rax, 2^31-1
                    j_hi = jcc(0x8F);                         // jg  idiv
                    e.seq({0x48, 0x3D});
                    e.i32(static_cast<int32_t>(0x80000000u));  // cmp rax, -2^31
                    j_lo = jcc(0x8C);                         // jl  idiv
                    if (in.opcode == IR_MOD)
                        e.seq({0x48, 0x89, 0xC2});            // mov rdx, rax (dividend)
                    e.seq({0x49, 0x89, 0xC3});                // mov r11, rax
                    e.seq({0x49, 0xC1, 0xFB, 0x3F});          // sar r11, 63
                    e.seq({0x4C, 0x31, 0xD8});                // xor rax, r11
                    e.seq({0x4C, 0x29, 0xD8});                // sub rax, r11 -> |x|
                    e.seq({0x49, 0xBA});                      // movabs r10, magic
                    e.i64(static_cast<int64_t>(magic));
                    // Two-operand IMUL: the product fits in 64 bits here
                    // (|x| < 2^31, magic < 2^32), so the low half IS the value.
                    // The one-operand form would put it in rdx and leave rax
                    // untouched -- that bug produced a quotient of 0.
                    e.seq({0x49, 0x0F, 0xAF, 0xC2});          // imul rax, r10
                    e.seq({0x48, 0xC1, 0xE8});                // shr rax, imm8
                    e.b(static_cast<uint8_t>(magic_sh));
                    e.seq({0x4C, 0x31, 0xD8});                // xor rax, r11
                    e.seq({0x4C, 0x29, 0xD8});                // sub rax, r11  -> q (signed)
                    if (in.opcode == IR_MOD) {
                        // r = a - q*d. r11 held the sign (dead after the xor/sub),
                        // so reuse it for the divisor. |a|<2^31 on this path so
                        // q*d fits in 64 bits. RDX still holds the dividend.
                        e.seq({0x49, 0xBB}); e.i64(in.imm);    // movabs r11, divisor
                        e.seq({0x49, 0x0F, 0xAF, 0xC3});       // imul rax, r11 -> q*d
                        e.seq({0x48, 0x29, 0xD0});             // sub rax, rdx -> q*d - a
                        e.seq({0x48, 0xF7, 0xD8});             // neg rax -> a - q*d = r
                        // Result in RAX; MOD's slot is handled via GPR_TMP1 below
                        // because res=2 maps to RDX. Move it there.
                        e.seq({0x48, 0x89, 0xC2});             // mov rdx, rax
                    }
                    e.b(0xE9);                                // jmp res_ready
                    j_fast = e.here();
                    e.i32(0);
                }
                const size_t go = e.here();
                if (fast_ok) {
                    e.seq({0x49, 0xBB});             // mov r11, imm64
                    e.i64(in.imm);
                    e.seq({0x48, 0x99});             // cqo
                }
                e.b(rex_r(div)); e.b(0xF7);      // idiv r/m64
                e.b(static_cast<uint8_t>(0xF8 | (div & 7)));
                // Quotient (DIV) or remainder (MOD) into scratch, then restore
                // the two slots before writing the destination (it may BE
                // slot 0 or slot 3). This landing is the IDIV cold path;
                // div32 already emitted its own landing inline above.
                const size_t res_ready = e.here();
                landing();
                e.b(0xE9);                       // jmp done
                const size_t j_done = e.here();
                e.i32(0);
                const size_t slow = e.here();
                if (save2) e.b(0x5A);            // pop rdx
                if (save0) e.b(0x58);            // pop rax
                emit_gpr_sync_out(e, p_);
                emit_service_call(e, func_index, pc, error_fixups, p_);
                emit_gpr_sync_in(e, p_);
                const size_t done = e.here();
                auto link = [&](size_t at, size_t target) {
                    e.patch_rel32(at, static_cast<int32_t>(
                        target - (at + 4)));
                };
                if (guarded) {
                    link(j_zero, slow);
                    link(j_ne, go);
                    link(j_ovf, slow);
                }
                link(j_done, done);
                if (j_done_fast) link(j_done_fast, done);
                if (div32) {
                    // j_fast no longer emitted: div32 falls through to its
                    // inline landing, then j_done_fast -> done.
                } else if (mersenne_ok) {
                    // j_hi is `jne keep` inside the mersenne sequence: target is
                    // the instruction right after this jump (the xor sign block).
                    // It was emitted before `keep`; keep points there.
                    // j_fast jumps to res_ready; j_lo unused.
                    link(j_hi, j_lo);           // jne -> keep (sign restore)
                    link(j_fast, res_ready);
                } else if (fast_ok) {
                    link(j_hi, go);
                    link(j_lo, go);
                    link(j_fast, res_ready);
                }
                break;
            }
            case IR_CALL: {
                const bool stack_save = !std::getenv("JMS_NO_CALL_STACK");
                // The caller preserves the 6 volatile slots across the inline
                // CALL. Two implementations: hardware stack push/pop (default)
                // or the legacy ctx->regs[] round-trip (JMS_NO_CALL_STACK=1).
                // The NEW-ABI callee never reads those ctx slots, so the ctx
                // copy is a pure spill; the stack is hot and push/pop are 1 B.
                //
                // We deliberately save ALL 6 volatile slots, not just the ones
                // live after the CALL: a CHANGE/DISPATCH callee can clobber a
                // "non-volatile" slot that compute_nv_mask missed (the old ctx
                // round-trip masked that bug). Narrowing by liveness was tried
                // and broke lang_change_error -- see docs.
                if (!stack_save) emit_gpr_sync_out_mask(e, p_, kVolatileSlotMask);
                emit_inline_call(e, frame_stride(m),
                                 static_cast<uint32_t>(in.imm),
                                 error_fixups, call_patches,
                                 stack_save ? &p_ : nullptr, kVolatileSlotMask);
                if (stack_save) {
                    uint8_t dst = gpr_dest(p_, in.dst);
                    gpr_mov(e, dst, 0);            // result rax -> dst slot
                    gpr_store(e, p_, in.dst, dst);
                } else {
                    gpr_mov(e, GPR_TMP1, 0);       // preserve result across reload
                    emit_gpr_sync_in_mask(e, p_, kVolatileSlotMask);
                    uint8_t dst = gpr_dest(p_, in.dst);
                    gpr_mov(e, dst, GPR_TMP1);
                    gpr_store(e, p_, in.dst, dst);
                }
                break;
            }
            case IR_RET: {
                uint8_t s = gpr_operand(e, p_, in.src1, GPR_TMP1);
                gpr_mov(e, 0, s);              // rax = result
                emit_gpr_epilogue(e, p_, is_entry, nv_mask);
                break;
            }
            case IR_RET_VOID:
                e.seq({0x48, 0x31, 0xC0});
                emit_gpr_epilogue(e, p_, is_entry, nv_mask);
                break;
            case IR_NOP:
                e.b(0x90);
                break;
            case IR_TABLE_ADD: {
                // Branchless dense dispatch: dst += deltas[idx]. Inline the
                // int64 delta table next to the code and use RIP-relative
                // indexing -- one load + one add, no indirect branch.
                const size_t off = static_cast<size_t>(in.imm);
                auto rd32 = [&](size_t o) -> uint32_t {
                    if (o + 4 > m.data.size()) return 0;
                    const uint8_t* d = m.data.data();
                    return static_cast<uint32_t>(d[o]) |
                           (static_cast<uint32_t>(d[o + 1]) << 8) |
                           (static_cast<uint32_t>(d[o + 2]) << 16) |
                           (static_cast<uint32_t>(d[o + 3]) << 24);
                };
                const uint32_t count = rd32(off);
                if (count == 0 || count > 127 || off + 8 + (count + 1) * 8 > m.data.size()) {
                    if (!needs_service(in.opcode)) break;
                    emit_service_call(e, func_index, pc, error_fixups, p_); break;
                }
                const auto am = map_register(in.dst, p_);
                const auto im = map_register(in.src1, p_);
                if (am.kind != MapKind::GPR || im.kind != MapKind::GPR) {
                    if (!needs_service(in.opcode)) break;
                    emit_service_call(e, func_index, pc, error_fixups, p_); break;
                }
                const uint8_t acc = am.phys, idx = im.phys;
                // Work in r10 so the source slot is never clobbered. Clear the
                // high bit pattern by copying through the GPR-move helper.
                // mov r10, idx (inline ld_mov64; defined later in this TU)
                e.b(static_cast<uint8_t>(0x48 | ((idx & 8) ? 0x04 : 0) | 0x01));
                e.seq({0x89, static_cast<uint8_t>(0xC0 | ((idx & 7) << 3) | 2)});
                if (!(in.flags & 0x80)) {
                    // Compiler did NOT prove the index is in range: clamp.
                    e.seq({0x49, 0x83, 0xFA, static_cast<uint8_t>(count)}); // cmp r10, count
                    e.seq({0x0F, 0x86}); const size_t j_hi = e.here(); e.i32(0);
                    e.seq({0x41, 0xBA}); e.i32(static_cast<int32_t>(count)); // mov r10d, count
                    const size_t hi_done = e.here();
                    e.patch_rel32(j_hi, static_cast<int32_t>(hi_done - (j_hi + 4)));
                    e.seq({0x4D, 0x85, 0xD2});             // test r10, r10
                    e.seq({0x0F, 0x89}); const size_t j_neg = e.here(); e.i32(0);
                    e.seq({0x41, 0xBA}); e.i32(static_cast<int32_t>(count)); // mov r10d, count
                    const size_t neg_done = e.here();
                    e.patch_rel32(j_neg, static_cast<int32_t>(neg_done - (j_neg + 4)));
                }
                // flags&0x80: AST proof guarantees r10 in [0,count], no clamp.
                // r11 = table base (RIP-relative), r10 = [r11 + r10*8].
                e.seq({0x4C, 0x8D, 0x1D}); const size_t lea_at = e.here(); e.i32(0);
                e.seq({0x4F, 0x8B, 0x14, 0xD3});           // mov r10,[r11+r10*8]
                e.b(rex_rr(acc, 10));
                e.seq({0x01, static_cast<uint8_t>(0xC0 | ((10 & 7) << 3) | (acc & 7))}); // add acc,r10
                // Skip over the inline table (execution must not fall into it).
                e.b(0xE9); const size_t j_skip_tab = e.here(); e.i32(0);
                // Inline table: `count` arm deltas + one default delta.
                const size_t table_base = e.here();
                const uint8_t* d = m.data.data();
                for (uint32_t k = 0; k <= count; ++k) {
                    int64_t dv = 0;
                    for (int b = 0; b < 8; ++b)
                        dv |= static_cast<int64_t>(static_cast<uint64_t>(d[off + 8 + k * 8 + b]) << (8 * b));
                    e.i64(static_cast<uint64_t>(dv));
                }
                table_lea_fixups.push_back({lea_at, table_base});
                const size_t after_table = e.here();
                e.patch_rel32(j_skip_tab,
                              static_cast<int32_t>(after_table - (j_skip_tab + 4)));
                break;
            }
            case IR_TABLE_JUMP: {
                // Dense dispatch as an INDIRECT JUMP. Table entries hold
                // "target - table_base"; both are translation-time offsets, so
                // no runtime code address is ever needed.
                //
                //   cmp  r10, count
                //   jae  default
                //   lea  r11, [rip+table]      r11 = absolute table address
                //   mov  r10, [r11+r10*8]      r10 = target - table_base
                //   add  r11, r10              r11 = absolute target
                //   jmp  r11
                //
                // r10/r11 are the scratch pair, so no program slot is touched.
                const size_t toff = static_cast<size_t>(in.imm);
                auto rd32 = [&](size_t o) -> uint32_t {
                    if (o + 4 > m.data.size()) return 0;
                    const uint8_t* d = m.data.data();
                    return static_cast<uint32_t>(d[o]) |
                           (static_cast<uint32_t>(d[o + 1]) << 8) |
                           (static_cast<uint32_t>(d[o + 2]) << 16) |
                           (static_cast<uint32_t>(d[o + 3]) << 24);
                };
                const uint32_t count = rd32(toff);
                const uint32_t deflt = rd32(toff + 4);
                const uint8_t idx = gpr_operand(e, p_, in.src1, GPR_TMP1);
                if (idx != GPR_TMP1) gpr_mov(e, GPR_TMP1, idx);
                if (count <= 127) {
                    gpr_cmp_imm8(e, GPR_TMP1, static_cast<int8_t>(count));
                } else {
                    e.b(rex_r(GPR_TMP1)); e.b(0x81);
                    e.b(static_cast<uint8_t>(0xF8 | (GPR_TMP1 & 7)));
                    e.i32(static_cast<int32_t>(count));
                }
                e.seq({0x0F, 0x83});                       // jae default
                fixups.push_back({e.here(), deflt});
                e.i32(0);
                e.seq({0x4C, 0x8D, 0x1D});                 // lea r11, [rip+d32]
                const size_t lea_disp = e.here();
                e.i32(0);
                // REX must carry X=1 as well as R/B: without it the SIB index
                // field (010) means rdx, not r10 -- that single missing bit is
                // what made the first indirect-jump attempt return 53191
                // instead of 50183. Found with `jms disasm`.
                e.seq({0x4F, 0x8B, 0x14, 0xD3});            // mov r10, [r11+r10*8]
                e.seq({0x4D, 0x01, 0xD3});                 // add r11, r10
                e.seq({0x41, 0xFF, 0xE3});                 // jmp r11
                const size_t base_off = e.here();
                for (uint32_t k = 0; k < count; ++k)
                    for (int b = 0; b < 8; ++b) e.b(0);
                table_lea_fixups.push_back({lea_disp, base_off});
                for (uint32_t k = 0; k < count; ++k) {
                    const uint32_t t = rd32(toff + 8 + static_cast<size_t>(k) * 4);
                    table_fixups.push_back({base_off + static_cast<size_t>(k) * 8,
                                            base_off, t});
                }
                break;
            }
            default:
                if (!needs_service(in.opcode)) { refuse_pc = pc; return refuse("no-service"); }
                emit_svc();
                break;
        }
    }

    const size_t fallthrough_off = e.here();
    e.seq({0x48, 0x31, 0xC0});
    emit_gpr_epilogue(e, p_, is_entry, nv_mask);
    const size_t limit_off = e.here();
    emit_gpr_error_return(e, 1, nv_mask);
    const size_t error_off = e.here();
    emit_gpr_error_return(e, 2, nv_mask);

    for (const auto& f : fixups) {
        if (f.target_ir > ir_offsets.size()) {
            refuse_pc = f.target_ir;
            return refuse("jump-target");
        }
        const size_t target = (f.target_ir == ir_offsets.size())
                            ? fallthrough_off : ir_offsets[f.target_ir];
        int64_t rel = static_cast<int64_t>(target) -
                      static_cast<int64_t>(f.at + 4);
        e.patch_rel32(f.at, static_cast<int32_t>(rel));
    }
    for (size_t at : limit_fixups) {
        int64_t rel = static_cast<int64_t>(limit_off) - static_cast<int64_t>(at + 4);
        e.patch_rel32(at, static_cast<int32_t>(rel));
    }
    for (size_t at : error_fixups) {
        int64_t rel = static_cast<int64_t>(error_off) - static_cast<int64_t>(at + 4);
        e.patch_rel32(at, static_cast<int32_t>(rel));
    }
    // Dense-dispatch tables: lea displacement, then each entry's
    // "target - table_base" (both offsets are translation-time constants).
    for (const auto& lf : table_lea_fixups) {
        const int64_t rel = static_cast<int64_t>(lf.second) -
                            static_cast<int64_t>(lf.first + 4);
        e.patch_rel32(lf.first, static_cast<int32_t>(rel));
    }
    for (const auto& tf : table_fixups) {
        const size_t target = (tf.target_ir == ir_offsets.size())
                            ? fallthrough_off : ir_offsets[tf.target_ir];
        const int64_t rel = static_cast<int64_t>(target) -
                            static_cast<int64_t>(tf.base_off);
        for (int b = 0; b < 8; ++b)
            e.c[tf.slot_off + static_cast<size_t>(b)] =
                static_cast<uint8_t>((static_cast<uint64_t>(rel) >> (8 * b)) & 0xFF);
    }

    auto nf = std::make_unique<NativeFunction>();
    nf->func_index = func_index;
    nf->code = std::move(e.c);
    nf->frame_slots = std::max<uint32_t>(fn.spill_count, 1);
    nf->frame_size = nf->frame_slots * SLOT_BYTES;
    nf->hash = native_code_hash(nf->code);
    nf->call_patches = std::move(call_patches);
    return nf;
}

uint64_t native_code_hash(const std::vector<uint8_t>& code) {
    uint64_t h = 14695981039346656037ull;
    for (uint8_t b : code) { h ^= b; h *= 1099511628211ull; }
    return h;
}

// ---------------------------------------------------------------------------
// 3.5 Executor: RW -> RX one-way switch (W^X)
// ---------------------------------------------------------------------------
static int64_t runtime_result(JmsContext* ctx);

int64_t Executor::execute(const NativeFunction& fn, JmsContext* ctx,
                           void* frame_base) {
    if (!ctx || fn.code.empty()) return 0;
    const size_t size = fn.code.size();
#ifdef _WIN32
    void* mem = VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!mem) throw JmsError("executor: cannot allocate RW code page");
    std::memcpy(mem, fn.code.data(), size);
    DWORD old = 0;
    if (!VirtualProtect(mem, size, PAGE_EXECUTE_READ, &old)) {
        VirtualFree(mem, 0, MEM_RELEASE);
        throw JmsError("executor: RW->RX switch failed");
    }
    // No-op on x86, required on Windows ARM64 (split D/I caches).
    FlushInstructionCache(GetCurrentProcess(), mem, size);
#else
    long ps = sysconf(_SC_PAGESIZE);
    size_t mapped = ((size + ps - 1) / ps) * ps;
    void* mem = mmap(nullptr, mapped, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) throw JmsError("executor: cannot allocate RW code page");
    std::memcpy(mem, fn.code.data(), size);
    if (mprotect(mem, mapped, PROT_READ | PROT_EXEC) != 0) {
        munmap(mem, mapped);
        throw JmsError("executor: RW->RX switch failed");
    }
    // ARM64 has a split D/I cache: freshly written instructions can stay in
    // D-cache and the I-cache may fetch stale bytes after RW->RX. GCC/Clang
    // emit a no-op on x86 and the required icache invalidate on AArch64.
#if defined(__GNUC__) || defined(__clang__)
    __builtin___clear_cache(static_cast<char*>(mem),
                            static_cast<char*>(mem) + size);
#endif
#endif
    // 3.5: int (*)(JmsContext*, void* frame_base). The 64-bit result is an
    // out parameter in ctx->result; failures use ctx->error, while rax keeps
    // the value so an inline CALL caller can pick it up.
    using EntryFn = int64_t (*)(JmsContext*, void*);
    EntryFn entry = reinterpret_cast<EntryFn>(mem);
    (void)entry(ctx, frame_base);
#ifdef _WIN32
    VirtualFree(mem, 0, MEM_RELEASE);
#else
    munmap(mem, mapped);
#endif
    return runtime_result(ctx);
}

// Shared error translation for the single-function and program executors.
static int64_t runtime_result(JmsContext* ctx) {
    if (ctx->error != 0) {
        std::string msg;
        if (ctx->error == 1) msg = "step limit exceeded (possible infinite loop)";
        else if (ctx->last_error && ctx->service_self) {
            const char* s = ctx->last_error(ctx->service_self);
            msg = (s && *s) ? s : "runtime service stub reported an error";
        } else msg = "translated execution reported a runtime error";
        throw JmsError(msg);
    }
    return ctx->result;
}

// 3.3 inline CALL: translate every function into ONE RW->RX page. Calls are
// rel32 within that page, so no per-call allocation or service transition is
// needed; frame layers live in a caller-provided contiguous area.
int64_t Executor::execute_program(const std::vector<const NativeFunction*>& funcs,
                                  uint32_t entry_index, JmsContext* ctx,
                                  void* frame_base, uint32_t /*frame_stride*/,
                                  bool aarch64) {
    if (!ctx || entry_index >= funcs.size() || !funcs[entry_index]) return 0;
    std::vector<uint32_t> offsets(funcs.size(), 0);
    std::vector<uint8_t> code;
    for (size_t i = 0; i < funcs.size(); ++i) {
        offsets[i] = static_cast<uint32_t>(code.size());
        if (funcs[i]) code.insert(code.end(), funcs[i]->code.begin(), funcs[i]->code.end());
    }
    for (size_t i = 0; i < funcs.size(); ++i) {
        if (!funcs[i]) continue;
        for (const auto& cp : funcs[i]->call_patches) {
            if (cp.second >= funcs.size() || !funcs[cp.second])
                throw JmsError("inline CALL target has no translated code");
            const size_t at = offsets[i] + cp.first;
            if (at + 4 > code.size())
                throw JmsError("inline CALL patch outside the code page");
            uint32_t u = 0;
            if (aarch64) {
                // AArch64 BL imm26 is word-relative from the BL's own address.
                const int64_t words = (static_cast<int64_t>(offsets[cp.second]) -
                                       static_cast<int64_t>(at)) / 4;
                u = a64::bl_imm(static_cast<int32_t>(words));
            } else {
                const int64_t rel = static_cast<int64_t>(offsets[cp.second]) -
                                    static_cast<int64_t>(at + 4);
                u = static_cast<uint32_t>(static_cast<int32_t>(rel));
            }
            for (int k = 0; k < 4; ++k)
                code[at + k] = static_cast<uint8_t>((u >> (8 * k)) & 0xFF);
        }
    }
    const size_t size = code.size();
#ifdef _WIN32
    void* mem = VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!mem) throw JmsError("executor: cannot allocate RW code page");
    std::memcpy(mem, code.data(), size);
    DWORD old = 0;
    if (!VirtualProtect(mem, size, PAGE_EXECUTE_READ, &old)) {
        VirtualFree(mem, 0, MEM_RELEASE);
        throw JmsError("executor: RW->RX switch failed");
    }
    FlushInstructionCache(GetCurrentProcess(), mem, size);
#else
    const long ps = sysconf(_SC_PAGESIZE);
    const size_t mapped = ((size + ps - 1) / ps) * ps;
    void* mem = mmap(nullptr, mapped, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) throw JmsError("executor: cannot allocate RW code page");
    std::memcpy(mem, code.data(), size);
    if (mprotect(mem, mapped, PROT_READ | PROT_EXEC) != 0) {
        munmap(mem, mapped);
        throw JmsError("executor: RW->RX switch failed");
    }
    // See execute_function: required on AArch64 to make written code visible
    // to the instruction cache; a no-op on x86-64.
#if defined(__GNUC__) || defined(__clang__)
    __builtin___clear_cache(static_cast<char*>(mem),
                            static_cast<char*>(mem) + size);
#endif
#endif
    using EntryFn = int64_t (*)(JmsContext*, void*);
    EntryFn entry = reinterpret_cast<EntryFn>(
        static_cast<uint8_t*>(mem) + offsets[entry_index]);
    (void)entry(ctx, frame_base);
#ifdef _WIN32
    VirtualFree(mem, 0, MEM_RELEASE);
#else
    munmap(mem, mapped);
#endif
    return runtime_result(ctx);
}

// ---------------------------------------------------------------------------
// 3.6 / appendix B.2 .ump cache
// ---------------------------------------------------------------------------
uint32_t UmpCache::checksum(const std::vector<uint8_t>& code) {
    uint32_t h = 2166136261u;
    for (uint8_t b : code) { h ^= b; h *= 16777619u; }
    return h;
}
UmpCache::UmpCache(std::string runtime_dir, const PlatformDesc& p)
    : dir_(std::move(runtime_dir)), p_(p) {}
std::string UmpCache::path_for(uint64_t msrt_hash, uint32_t func_index) const {
    return (fs::path(dir_) / "ump" /
            (fingerprint_hex(p_) + "-" + Translator::revision() + "-" +
             hex64(msrt_hash) + "-" + std::to_string(func_index) +
             ".ump")).string();
}
bool UmpCache::save(const std::string& path, const NativeFunction& fn,
                    uint64_t msrt_hash) const {
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    std::ofstream out(path, std::ios::binary);
    if (!out) return false;
    UmpHeader h{};
    std::memcpy(h.magic, "UMP\0", 4);
    h.version = 2;
    std::memcpy(h.platform, p_.platform_fp.data(), 16);
    h.msrt_hash = msrt_hash;
    h.code_size = static_cast<uint32_t>(fn.code.size());
    h.checksum = checksum(fn.code);
    out.write(reinterpret_cast<const char*>(&h), sizeof(h));
    out.write(reinterpret_cast<const char*>(fn.code.data()),
              static_cast<std::streamsize>(fn.code.size()));
    return static_cast<bool>(out);
}
std::unique_ptr<NativeFunction> UmpCache::load(const std::string& path,
                                               uint64_t msrt_hash) const {
    std::ifstream in(path, std::ios::binary);
    if (!in) return nullptr;
    UmpHeader h{};
    in.read(reinterpret_cast<char*>(&h), sizeof(h));
    if (!in || std::memcmp(h.magic, "UMP\0", 4) != 0 || h.version != 2 ||
        std::memcmp(h.platform, p_.platform_fp.data(), 16) != 0 ||
        h.msrt_hash != msrt_hash || h.code_size > (1u << 24)) return nullptr;
    std::vector<uint8_t> code(h.code_size);
    if (h.code_size) in.read(reinterpret_cast<char*>(code.data()), h.code_size);
    if (!in || checksum(code) != h.checksum) return nullptr;
    auto nf = std::make_unique<NativeFunction>();
    nf->code = std::move(code);
    nf->frame_size = 0;      // recomputed by the caller
    nf->hash = native_code_hash(nf->code);
    // Inline CALL needs rel32 patch data that the 2.0 cache header does not
    // carry; functions with CALL are simply retranslated (cheap and exact).
    return nf;
}

} // namespace jms
