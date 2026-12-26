#pragma once
// RV64I/M deterministic instruction encoder for the JMS RISC-V backend.
// All helpers return one 32-bit little-endian instruction word; the emitter
// owns byte ordering and PC-relative fixups. Encodings are verified against
// capstone in tests/bench/riscv64_emu_check.py.
#include <cstdint>
#include <vector>

namespace jms {
namespace rv64 {

constexpr uint32_t OP_IMM   = 0x13u;
constexpr uint32_t OP_IMM32 = 0x1Bu;
constexpr uint32_t OP       = 0x33u;
constexpr uint32_t OP_LOAD  = 0x03u;
constexpr uint32_t OP_STORE = 0x23u;
constexpr uint32_t OP_BRANCH= 0x63u;
constexpr uint32_t OP_JAL   = 0x6Fu;
constexpr uint32_t OP_JALR  = 0x67u;
constexpr uint32_t OP_LUI   = 0x37u;
constexpr uint32_t OP_AUIPC = 0x17u;

inline uint32_t r(uint8_t funct7, uint8_t rs2, uint8_t rs1,
                  uint8_t funct3, uint8_t rd, uint32_t opcode) {
    return (uint32_t(funct7 & 0x7F) << 25) |
           (uint32_t(rs2 & 31) << 20) | (uint32_t(rs1 & 31) << 15) |
           (uint32_t(funct3 & 7) << 12) | (uint32_t(rd & 31) << 7) | opcode;
}
inline uint32_t i(int32_t imm, uint8_t rs1, uint8_t funct3,
                  uint8_t rd, uint32_t opcode) {
    return (uint32_t(imm & 0xFFF) << 20) | (uint32_t(rs1 & 31) << 15) |
           (uint32_t(funct3 & 7) << 12) | (uint32_t(rd & 31) << 7) | opcode;
}
inline uint32_t s(int32_t imm, uint8_t rs2, uint8_t rs1,
                  uint8_t funct3, uint32_t opcode) {
    uint32_t u = uint32_t(imm);
    return ((u >> 5) & 0x7Fu) << 25 | (uint32_t(rs2 & 31) << 20) |
           (uint32_t(rs1 & 31) << 15) | (uint32_t(funct3 & 7) << 12) |
           ((u & 0x1Fu) << 7) | opcode;
}
inline uint32_t b(int32_t imm, uint8_t rs2, uint8_t rs1,
                  uint8_t funct3) {
    uint32_t u = uint32_t(imm);
    return ((u >> 12) & 1u) << 31 | ((u >> 5) & 0x3Fu) << 25 |
           (uint32_t(rs2 & 31) << 20) | (uint32_t(rs1 & 31) << 15) |
           (uint32_t(funct3 & 7) << 12) | ((u >> 1) & 0xFu) << 8 |
           ((u >> 11) & 1u) << 7 | OP_BRANCH;
}
inline uint32_t u(uint32_t imm20, uint8_t rd, uint32_t opcode) {
    return (imm20 & 0xFFFFFu) << 12 | (uint32_t(rd & 31) << 7) | opcode;
}
inline uint32_t j(int32_t imm, uint8_t rd) {
    uint32_t w = uint32_t(imm);
    return ((w >> 20) & 1u) << 31 | ((w >> 1) & 0x3FFu) << 21 |
           ((w >> 11) & 1u) << 20 | ((w >> 12) & 0xFFu) << 12 |
           (uint32_t(rd & 31) << 7) | OP_JAL;
}

inline uint32_t addi(uint8_t rd, uint8_t rs1, int32_t imm) {
    return i(imm, rs1, 0, rd, OP_IMM);
}
inline uint32_t addiw(uint8_t rd, uint8_t rs1, int32_t imm) {
    return i(imm, rs1, 0, rd, OP_IMM32);
}
inline uint32_t andi(uint8_t rd, uint8_t rs1, int32_t imm) {
    return i(imm, rs1, 7, rd, OP_IMM);
}
inline uint32_t ori(uint8_t rd, uint8_t rs1, int32_t imm) {
    return i(imm, rs1, 6, rd, OP_IMM);
}
inline uint32_t xori(uint8_t rd, uint8_t rs1, int32_t imm) {
    return i(imm, rs1, 4, rd, OP_IMM);
}
inline uint32_t slti(uint8_t rd, uint8_t rs1, int32_t imm) {
    return i(imm, rs1, 2, rd, OP_IMM);
}
inline uint32_t sltiu(uint8_t rd, uint8_t rs1, int32_t imm) {
    return i(imm, rs1, 3, rd, OP_IMM);
}
inline uint32_t slli(uint8_t rd, uint8_t rs1, uint8_t sh) {
    return i(sh & 63, rs1, 1, rd, OP_IMM);
}
inline uint32_t srli(uint8_t rd, uint8_t rs1, uint8_t sh) {
    return i(sh & 63, rs1, 5, rd, OP_IMM);
}
inline uint32_t srai(uint8_t rd, uint8_t rs1, uint8_t sh) {
    return i(0x400u | (sh & 63), rs1, 5, rd, OP_IMM);
}
inline uint32_t sllv(uint8_t rd, uint8_t rs1, uint8_t rs2) {
    return r(0x00, rs2, rs1, 1, rd, OP);
}
inline uint32_t srlv(uint8_t rd, uint8_t rs1, uint8_t rs2) {
    return r(0x00, rs2, rs1, 5, rd, OP);
}
inline uint32_t srav(uint8_t rd, uint8_t rs1, uint8_t rs2) {
    return r(0x20, rs2, rs1, 5, rd, OP);
}
inline uint32_t lui(uint8_t rd, uint32_t imm20) {
    return u(imm20, rd, OP_LUI);
}
inline uint32_t auipc(uint8_t rd, uint32_t imm20) {
    return u(imm20, rd, OP_AUIPC);
}
inline uint32_t add(uint8_t rd, uint8_t rs1, uint8_t rs2) {
    return r(0x00, rs2, rs1, 0, rd, OP);
}
inline uint32_t sub(uint8_t rd, uint8_t rs1, uint8_t rs2) {
    return r(0x20, rs2, rs1, 0, rd, OP);
}
inline uint32_t mul(uint8_t rd, uint8_t rs1, uint8_t rs2) {
    return r(0x01, rs2, rs1, 0, rd, OP);
}
inline uint32_t div(uint8_t rd, uint8_t rs1, uint8_t rs2) {
    return r(0x01, rs2, rs1, 4, rd, OP);
}
inline uint32_t rem(uint8_t rd, uint8_t rs1, uint8_t rs2) {
    return r(0x01, rs2, rs1, 6, rd, OP);
}
inline uint32_t and_(uint8_t rd, uint8_t rs1, uint8_t rs2) {
    return r(0x00, rs2, rs1, 7, rd, OP);
}
inline uint32_t or_(uint8_t rd, uint8_t rs1, uint8_t rs2) {
    return r(0x00, rs2, rs1, 6, rd, OP);
}
inline uint32_t xor_(uint8_t rd, uint8_t rs1, uint8_t rs2) {
    return r(0x00, rs2, rs1, 4, rd, OP);
}
inline uint32_t slt(uint8_t rd, uint8_t rs1, uint8_t rs2) {
    return r(0x00, rs2, rs1, 2, rd, OP);
}
inline uint32_t sltu(uint8_t rd, uint8_t rs1, uint8_t rs2) {
    return r(0x00, rs2, rs1, 3, rd, OP);
}
inline uint32_t ld(uint8_t rd, uint8_t rs1, int32_t off) {
    return i(off, rs1, 3, rd, OP_LOAD);
}
inline uint32_t lw(uint8_t rd, uint8_t rs1, int32_t off) {
    return i(off, rs1, 2, rd, OP_LOAD);
}
inline uint32_t lbu(uint8_t rd, uint8_t rs1, int32_t off) {
    return i(off, rs1, 4, rd, OP_LOAD);
}
inline uint32_t sw(uint8_t rs2, uint8_t rs1, int32_t off) {
    return s(off, rs2, rs1, 2, OP_STORE);
}
inline uint32_t sd(uint8_t rs2, uint8_t rs1, int32_t off) {
    return s(off, rs2, rs1, 3, OP_STORE);
}
inline uint32_t beq(uint8_t rs1, uint8_t rs2, int32_t off) {
    return b(off, rs2, rs1, 0);
}
inline uint32_t bne(uint8_t rs1, uint8_t rs2, int32_t off) {
    return b(off, rs2, rs1, 1);
}
inline uint32_t blt(uint8_t rs1, uint8_t rs2, int32_t off) {
    return b(off, rs2, rs1, 4);
}
inline uint32_t bge(uint8_t rs1, uint8_t rs2, int32_t off) {
    return b(off, rs2, rs1, 5);
}
inline uint32_t bltu(uint8_t rs1, uint8_t rs2, int32_t off) {
    return b(off, rs2, rs1, 6);
}
inline uint32_t bgeu(uint8_t rs1, uint8_t rs2, int32_t off) {
    return b(off, rs2, rs1, 7);
}
inline uint32_t bgt(uint8_t rs1, uint8_t rs2, int32_t off) {
    return b(off, rs1, rs2, 4);   // rs1 > rs2 (signed)
}
inline uint32_t bgtu(uint8_t rs1, uint8_t rs2, int32_t off) {
    return b(off, rs1, rs2, 6);   // rs1 > rs2 (unsigned)
}
inline uint32_t jal(uint8_t rd, int32_t off) {
    return j(off, rd);
}
inline bool jal_fits(int64_t off) {
    return (off & 1) == 0 && off >= -1048576 && off <= 1048575;
}
inline uint32_t jalr(uint8_t rd, uint8_t rs1, int32_t off) {
    return i(off, rs1, 0, rd, OP_JALR);
}
inline uint32_t ret() { return jalr(0, 1, 0); }

// Materialise an arbitrary 64-bit constant into rd (clobbers tmp when the
// high 32 bits are needed). Uses at most 6 instructions, capstone-verified.
// NOTE: addiw sign-extends its 32-bit result, so the low half must be built
// with 64-bit addi when bit 31 is set and the upper half is non-zero.
inline void li64(std::vector<uint32_t>& w, uint8_t rd, uint8_t tmp, int64_t v) {
    const uint64_t bits = uint64_t(v);
    const uint32_t lo_u = uint32_t(bits);
    const uint32_t hi_u = uint32_t(bits >> 32);
    if (hi_u == 0 && lo_u < 0x800u) {
        w.push_back(addi(rd, 0, int32_t(lo_u)));
        return;
    }
    // Sign-extended 32-bit constants need only MOVZ/MOVK-style pair.
    if (hi_u == (lo_u >> 31 ? 0xFFFFFFFFu : 0u)) {
        const uint32_t lo_hi = uint32_t((uint64_t(lo_u) + 0x800u) >> 12);
        w.push_back(lui(rd, lo_hi & 0xFFFFFu));
        w.push_back(addiw(rd, rd, int32_t(lo_u - (lo_hi << 12))));
        return;
    }
    if (hi_u == 0 && lo_u <= 0x7FFFFFFFu) {
        const uint32_t hi = (lo_u + 0x800u) >> 12;
        w.push_back(lui(rd, hi & 0xFFFFFu));
        w.push_back(addi(rd, rd, int32_t(lo_u - (hi << 12))));
        return;
    }
    // Low 32 bits must be zero-extended in rd: `lui` sign-extends bit 31 into
    // the upper 32 bits, so clear them with slli/srli 32 after building the
    // low half (0x800..0xFFF needs a +0x1000 fix-up for addi's signed imm).
    w.push_back(lui(rd, lo_u >> 12));
    const int32_t lo12 = int32_t(lo_u & 0xFFFu);
    if (lo12 < 0x800) {
        if (lo12) w.push_back(addi(rd, rd, lo12));
    } else {
        w.push_back(addi(rd, rd, lo12 - 0x1000));
        w.push_back(lui(tmp, 1));
        w.push_back(add(rd, rd, tmp));
    }
    w.push_back(slli(rd, rd, 32));
    w.push_back(srli(rd, rd, 32));
    // High 32 bits only need their low 32 bits in tmp before slli 32.
    const uint32_t hi_hi = uint32_t((uint64_t(hi_u) + 0x800u) >> 12);
    const int32_t hi_lo = int32_t(hi_u - (hi_hi << 12));
    w.push_back(lui(tmp, hi_hi & 0xFFFFFu));
    if (hi_lo) w.push_back(addi(tmp, tmp, hi_lo));
    w.push_back(slli(tmp, tmp, 32));
    w.push_back(or_(rd, rd, tmp));
}

struct Code {
    std::vector<uint32_t> w;
    void emit(uint32_t insn) { w.push_back(insn); }
    size_t here() const { return w.size(); }
    void patch_b(size_t at, size_t target) {
        const int32_t off = int32_t(int64_t(target) - int64_t(at)) * 4;
        const uint8_t rs1 = (w[at] >> 15) & 31;
        const uint8_t rs2 = (w[at] >> 20) & 31;
        const uint8_t f3 = (w[at] >> 12) & 7;
        w[at] = b(off, rs2, rs1, f3);
    }
    void patch_j(size_t at, size_t target) {
        const int32_t off = int32_t(int64_t(target) - int64_t(at)) * 4;
        const uint8_t rd = (w[at] >> 7) & 31;
        w[at] = j(off, rd);
    }
    std::vector<uint8_t> bytes() const {
        std::vector<uint8_t> out;
        out.reserve(w.size() * 4);
        for (uint32_t x : w)
            for (int i = 0; i < 4; ++i)
                out.push_back(uint8_t(x >> (8 * i)));
        return out;
    }
};

} // namespace rv64
} // namespace jms
