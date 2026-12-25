#pragma once
// AArch64 (AAPCS64) instruction encoder for the JER native backend.
//
// This is PHASE 1 of the ARM64 emitter (plan_list/P2): a self-contained,
// deterministic encoder whose correctness can be verified on ANY host via
// selftest byte assertions -- no ARM64 cross-toolchain or QEMU required.
// The x86-64 emitter in native.cpp is a byte stream with rel32 fixups;
// AArch64 is fixed-width (4 bytes) with PC-relative fields in instruction
// slots, so the encoder exposes explicit word/BL patch helpers instead.
//
// Encoding sources: ARM ARM DDI 0487 (A64 instruction set). Every formula
// below is cross-checked against canonical GNU-as output in selftest.
#include <cstdint>
#include <vector>

namespace jms {
namespace a64 {

inline constexpr uint32_t MOVZ_W = 0x52800000u;  // 32-bit
inline constexpr uint32_t MOVZ_X = 0xD2800000u;  // 64-bit
// MOVK verified with capstone: 0xF2800000 (0xE3000000 is NOT a valid A64 op).
inline constexpr uint32_t MOVK_W = 0x32800000u;
inline constexpr uint32_t MOVK_X = 0xF2800000u;
inline constexpr uint32_t ADDI_W = 0x11000000u;
inline constexpr uint32_t ADDI_X = 0x91000000u;
inline constexpr uint32_t SUBI_W = 0x11000000u;
inline constexpr uint32_t SUBI_X = 0xD1000000u;
inline constexpr uint32_t CMPI_X = 0xF1000000u;  // SUBS (CMP); 0xB100... is CMN
inline constexpr uint32_t CMP_REG = 0xEB000000u; // SUBS XZR,Xn,Xm
inline constexpr uint32_t CSINC_W = 0x1A800400u; // CSET = CSINC Wd,WZR,WZR,inv(cond)
inline constexpr uint32_t ADDREG_W = 0x0B000000u;
inline constexpr uint32_t ADDREG_X = 0x8B000000u;
inline constexpr uint32_t SUBREG_W = 0x4B000000u;
inline constexpr uint32_t SUBREG_X = 0xCB000000u;
inline constexpr uint32_t MADD_W = 0x1B000000u;
inline constexpr uint32_t MADD_X = 0x9B000000u;
inline constexpr uint32_t MSUB_X = 0x9B008000u;  // Rd = Ra - Rn*Rm
inline constexpr uint32_t SDIV_X = 0x9AC00C00u;  // signed 64-bit divide
inline constexpr uint32_t ANDREG_X = 0x8A000000u;
inline constexpr uint32_t ORRREG_X = 0xAA000000u;
inline constexpr uint32_t EORREG_X = 0xCA000000u;
inline constexpr uint32_t ORNREG_X = 0xAA200000u; // ORN Rn=ZR => MVN
inline constexpr uint32_t UBFM_X = 0xD3400000u;   // LSL (immediate) alias
inline constexpr uint32_t SBFM_X = 0x93400000u;   // ASR (immediate) alias
inline constexpr uint32_t LSLV_X = 0x9AC02000u;   // variable LSL
inline constexpr uint32_t ASRV_X = 0x9AC02800u;   // variable ASR
// NOTE: verified with capstone. Unsigned-offset STR/LDR are 0xF9/0xFD...
// (0xF8... is the PRE-INDEX family and silently writes back the base!).
inline constexpr uint32_t LDR_U_W = 0xB9400000u;  // unsigned offset, scale 4
inline constexpr uint32_t LDRB_U_W = 0x39400000u; // unsigned byte, scale 1
inline constexpr uint32_t CMP_REG_W = 0x6B000000u;// SUBS WZR,Wn,Wm
inline constexpr uint32_t LDR_U_X = 0xF9400000u;  // unsigned offset, scale 8
inline constexpr uint32_t STR_U_W = 0xB9000000u;
inline constexpr uint32_t STR_U_X = 0xF9000000u;
inline constexpr uint32_t B_IMM = 0x14000000u;
inline constexpr uint32_t BL_IMM = 0x94000000u;
inline constexpr uint32_t B_COND = 0x54000000u;
inline constexpr uint32_t RET = 0xD65F03C0u;
inline constexpr uint32_t NOP = 0xD503201Fu;
inline constexpr uint32_t STP_PRE = 0xA9BF0000u;  // store pair, pre-index
inline constexpr uint32_t LDP_POST = 0xA8C10000u; // load pair, post-index
inline constexpr uint32_t STP_U = 0xA9000000u;    // store pair, unsigned offset
inline constexpr uint32_t LDP_U = 0xA9400000u;    // load pair, unsigned offset (0xA8C0... is post-index)
inline constexpr uint32_t BLR = 0xD63F0000u;      // branch with link to reg
inline constexpr uint32_t BR = 0xD61F0000u;       // branch to reg (indirect jump)
inline constexpr uint32_t ADR_X = 0x10000000u;    // PC-relative address, 64-bit
inline constexpr uint32_t CBNZ_W = 0x35000000u;   // cbnz Wt (32-bit)
inline constexpr uint32_t CBNZ_X = 0xB5000000u;   // cbnz Xt (64-bit)

inline uint32_t movz(uint8_t rd, uint16_t imm, uint8_t hw = 0, bool x = true) {
    return (x ? MOVZ_X : MOVZ_W) | (uint32_t(hw & 3) << 21) |
           (uint32_t(imm) << 5) | rd;
}
inline uint32_t movk(uint8_t rd, uint16_t imm, uint8_t hw, bool x = true) {
    return (x ? MOVK_X : MOVK_W) | (uint32_t(hw & 3) << 21) |
           (uint32_t(imm) << 5) | rd;
}
inline uint32_t addi(uint8_t rd, uint8_t rn, uint16_t imm, uint8_t sh = 0,
                     bool x = true) {
    return (x ? ADDI_X : ADDI_W) | (uint32_t(sh & 1) << 22) |
           (uint32_t(imm & 0xFFF) << 10) | (uint32_t(rn & 31) << 5) | (rd & 31);
}
inline uint32_t subi(uint8_t rd, uint8_t rn, uint16_t imm, uint8_t sh = 0,
                     bool x = true) {
    return (x ? SUBI_X : SUBI_W) | (uint32_t(sh & 1) << 22) |
           (uint32_t(imm & 0xFFF) << 10) | (uint32_t(rn & 31) << 5) | (rd & 31);
}
inline uint32_t cmpi(uint8_t rn, uint16_t imm, bool x = true) {
    return (x ? CMPI_X : (CMPI_X & ~0x80000000u)) |
           (uint32_t(imm & 0xFFF) << 10) | (uint32_t(rn & 31) << 5) | 31;
}
inline uint32_t addreg(uint8_t rd, uint8_t rn, uint8_t rm, bool x = true) {
    return (x ? ADDREG_X : ADDREG_W) | (uint32_t(rm & 31) << 16) |
           (uint32_t(rn & 31) << 5) | (rd & 31);
}
inline uint32_t subreg(uint8_t rd, uint8_t rn, uint8_t rm, bool x = true) {
    return (x ? SUBREG_X : SUBREG_W) | (uint32_t(rm & 31) << 16) |
           (uint32_t(rn & 31) << 5) | (rd & 31);
}
// RD = RN * RM  (MADD with RA = XZR/WZR)
inline uint32_t mul(uint8_t rd, uint8_t rn, uint8_t rm, bool x = true) {
    return (x ? MADD_X : MADD_W) | (uint32_t(rm & 31) << 16) |
           (31u << 10) | (uint32_t(rn & 31) << 5) | (rd & 31);
}
// Rd = Ra - Rn * RM (MSUB; with Ra=Rd gives the remainder after SDIV).
inline uint32_t msub(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ra) {
    return MSUB_X | (uint32_t(rm & 31) << 16) | (uint32_t(ra & 31) << 10) |
           (uint32_t(rn & 31) << 5) | (rd & 31);
}
inline uint32_t sdiv(uint8_t rd, uint8_t rn, uint8_t rm) {
    return SDIV_X | (uint32_t(rm & 31) << 16) |
           (uint32_t(rn & 31) << 5) | (rd & 31);
}
inline uint32_t andreg(uint8_t rd, uint8_t rn, uint8_t rm) {
    return ANDREG_X | (uint32_t(rm & 31) << 16) |
           (uint32_t(rn & 31) << 5) | (rd & 31);
}
inline uint32_t orrreg(uint8_t rd, uint8_t rn, uint8_t rm) {
    return ORRREG_X | (uint32_t(rm & 31) << 16) |
           (uint32_t(rn & 31) << 5) | (rd & 31);
}
inline uint32_t eorreg(uint8_t rd, uint8_t rn, uint8_t rm) {
    return EORREG_X | (uint32_t(rm & 31) << 16) |
           (uint32_t(rn & 31) << 5) | (rd & 31);
}
inline uint32_t ornreg(uint8_t rd, uint8_t rn, uint8_t rm) {
    return ORNREG_X | (uint32_t(rm & 31) << 16) |
           (uint32_t(rn & 31) << 5) | (rd & 31);
}
// LSL/ASR immediate (sh in 0..63); aliases of UBFM/SBFM verified with capstone.
inline uint32_t lsl_imm(uint8_t rd, uint8_t rn, uint8_t sh) {
    const uint32_t immr = (64u - (sh & 63u)) & 63u;
    const uint32_t imms = 63u - (sh & 63u);
    return UBFM_X | (immr << 16) | (imms << 10) |
           (uint32_t(rn & 31) << 5) | (rd & 31);
}
inline uint32_t asr_imm(uint8_t rd, uint8_t rn, uint8_t sh) {
    return SBFM_X | ((uint32_t(sh) & 63u) << 16) | (63u << 10) |
           (uint32_t(rn & 31) << 5) | (rd & 31);
}
inline uint32_t lslv(uint8_t rd, uint8_t rn, uint8_t rm) {
    return LSLV_X | (uint32_t(rm & 31) << 16) |
           (uint32_t(rn & 31) << 5) | (rd & 31);
}
inline uint32_t asrv(uint8_t rd, uint8_t rn, uint8_t rm) {
    return ASRV_X | (uint32_t(rm & 31) << 16) |
           (uint32_t(rn & 31) << 5) | (rd & 31);
}
inline uint32_t ldr_u(uint8_t rt, uint8_t rn, uint32_t byte_off, bool x = true) {
    const uint32_t scale = x ? 8 : 4;
    const uint32_t imm12 = (byte_off / scale) & 0xFFF;
    return (x ? LDR_U_X : LDR_U_W) | (imm12 << 10) |
           (uint32_t(rn & 31) << 5) | (rt & 31);
}
inline uint32_t str_u(uint8_t rt, uint8_t rn, uint32_t byte_off, bool x = true) {
    const uint32_t scale = x ? 8 : 4;
    const uint32_t imm12 = (byte_off / scale) & 0xFFF;
    return (x ? STR_U_X : STR_U_W) | (imm12 << 10) |
           (uint32_t(rn & 31) << 5) | (rt & 31);
}
inline uint32_t ldrb_u(uint8_t rt, uint8_t rn, uint32_t byte_off) {
    return LDRB_U_W | ((byte_off & 0xFFF) << 10) |
           (uint32_t(rn & 31) << 5) | (rt & 31);
}
inline uint32_t cmp_reg_w(uint8_t rn, uint8_t rm) {
    return CMP_REG_W | (uint32_t(rm & 31) << 16) |
           (uint32_t(rn & 31) << 5) | 31;
}
// word-relative branch offsets (each AArch64 instruction = 1 word = 4 bytes)
inline uint32_t b_imm(int32_t words) {
    return B_IMM | (static_cast<uint32_t>(words) & 0x03FFFFFFu);
}
inline uint32_t bl_imm(int32_t words) {
    return BL_IMM | (static_cast<uint32_t>(words) & 0x03FFFFFFu);
}
// cond: 0=EQ 1=NE 2=CS 3=CC 4=MI 5=PL 6=VS 7=VC 8=HI 9=LS 10=GE 11=LT 12=GT 13=LE
inline uint32_t b_cond(uint8_t cond, int32_t words) {
    return B_COND | ((static_cast<uint32_t>(words) & 0x7FFFFu) << 5) |
           (cond & 15);
}
// STP/LDP pair, unsigned offset scaled by 8 (imm7 in [-64,63]).
inline uint32_t stp_u(uint8_t rt1, uint8_t rt2, uint8_t rn, int32_t byte_off,
                      bool x = true) {
    const uint32_t imm7 = static_cast<uint32_t>(byte_off / 8) & 0x7Fu;
    return (x ? STP_U : (STP_U & ~0x80000000u)) | (imm7 << 15) |
           (uint32_t(rt2 & 31) << 10) | (uint32_t(rn & 31) << 5) | (rt1 & 31);
}
inline uint32_t ldp_u(uint8_t rt1, uint8_t rt2, uint8_t rn, int32_t byte_off,
                      bool x = true) {
    const uint32_t imm7 = static_cast<uint32_t>(byte_off / 8) & 0x7Fu;
    return (x ? LDP_U : (LDP_U & ~0x80000000u)) | (imm7 << 15) |
           (uint32_t(rt2 & 31) << 10) | (uint32_t(rn & 31) << 5) | (rt1 & 31);
}
inline uint32_t blr(uint8_t rn) { return BLR | (uint32_t(rn & 31) << 5); }
inline uint32_t br(uint8_t rn) { return BR | (uint32_t(rn & 31) << 5); }
// ADR Xd, #imm: signed 21-bit BYTE offset from PC (range +-1 MiB).
// Used by inline dense dispatch tables to locate their own code-page literal
// pool without any runtime relocation or absolute address.
inline uint32_t adr(uint8_t rd, int32_t byte_off) {
    const uint32_t u = static_cast<uint32_t>(byte_off) & 0x1FFFFFu;
    return ADR_X | ((u & 3u) << 29) | (((u >> 2) & 0x7FFFFu) << 5) | (rd & 31);
}
inline bool adr_fits(int64_t byte_off) {
    return byte_off >= -(1LL << 20) && byte_off < (1LL << 20);
}
// ADD Xd, Xn, Xm, LSL #shift (shift 0..3 for 64-bit table indexing).
inline uint32_t addshift(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t shift = 3) {
    return ADDREG_X | (uint32_t(rm & 31) << 16) | (uint32_t(shift & 63) << 10) |
           (uint32_t(rn & 31) << 5) | (rd & 31);
}
// cbnz Rt, +words (64-bit when x=true).
inline uint32_t cbnz(uint8_t rt, int32_t words, bool x = true) {
    return (x ? CBNZ_X : CBNZ_W) |
           ((static_cast<uint32_t>(words) & 0x7FFFFu) << 5) | (rt & 31);
}
// cbz Rt, +words — CBNZ with bit24 cleared (0x35->0x34, 0xB5->0xB4).
inline uint32_t cbz(uint8_t rt, int32_t words, bool x = true) {
    return cbnz(rt, words, x) & ~(1u << 24);
}
// cmp Xn, Xm (SUBS XZR, Xn, Xm) — Unicorn-verified.
inline uint32_t cmp_reg(uint8_t rn, uint8_t rm) {
    return CMP_REG | ((uint32_t(rm & 31)) << 16) | ((uint32_t(rn & 31)) << 5) | 31;
}
// cset Wd, cond -> Wd = cond ? 1 : 0. ARM's CSET is CSINC with the INVERTED
// condition (CSINC yields Rn+1 when cond true; with Rn=Rm=ZR that is 1).
// cond codes: 0=EQ 1=NE 2=CS 3=CC 4=MI 5=PL 6=VS 7=VC 8=HI 9=LS 10=GE 11=LT 12=GT 13=LE
inline uint32_t cset(uint8_t wd, uint8_t cond) {
    return CSINC_W | (31u << 16) | ((uint32_t(cond ^ 1) & 15) << 12) |
           (31u << 5) | (wd & 31);
}

// Minimal code buffer: fixed-width words with slot-based PC-relative patching.
struct Code {
    std::vector<uint32_t> w;
    void emit(uint32_t insn) { w.push_back(insn); }
    size_t here() const { return w.size(); }
    // Reserve a branch slot; returns its index for patch_branch().
    size_t branch(uint32_t (*make)(int32_t)) {
        size_t at = w.size();
        emit(make(0));
        return at;
    }
    // words = target_index - slot_index (both are instruction indices).
    void patch_branch(size_t at, size_t target_index, uint32_t base_mask) {
        int64_t words = static_cast<int64_t>(target_index) -
                        static_cast<int64_t>(at);
        uint32_t imm = static_cast<uint32_t>(words);
        if (base_mask == BL_IMM) w[at] = bl_imm(words);
        else if (base_mask == B_IMM) w[at] = b_imm(words);
        else w[at] = B_COND | (w[at] & 15) | ((imm & 0x7FFFFu) << 5);
    }
    void patch_bcond(size_t at, size_t target_index) {
        int64_t words = static_cast<int64_t>(target_index) -
                        static_cast<int64_t>(at);
        w[at] = B_COND | (w[at] & 15) |
                ((static_cast<uint32_t>(words) & 0x7FFFFu) << 5);
    }
    // CBNZ/CBZ carry the register in bits 4..0 (not a condition code), so
    // they must be patched separately from B.cond.
    void patch_cbz(size_t at, size_t target_index) {
        int64_t words = static_cast<int64_t>(target_index) -
                        static_cast<int64_t>(at);
        // Keep opcode bits (31..24) and Rt (4..0); replace imm19 (23..5).
        w[at] = (w[at] & 0xFF00001Fu) |
                ((static_cast<uint32_t>(words) & 0x7FFFFu) << 5);
    }
    // Flatten to little-endian bytes (AAPCS64 little-endian).
    std::vector<uint8_t> bytes() const {
        std::vector<uint8_t> out;
        out.reserve(w.size() * 4);
        for (uint32_t x : w)
            for (int i = 0; i < 4; ++i)
                out.push_back(static_cast<uint8_t>(x >> (8 * i)));
        return out;
    }
};

} // namespace a64
} // namespace jms
