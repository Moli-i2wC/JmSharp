#include "jer/disasm.h"

#include <cstdio>
#include <cstring>

namespace jms {
namespace {

const char* kReg64[16] = {
    "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
    "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"
};

std::string reg(int r) { return kReg64[r & 15]; }

struct Dec {
    const uint8_t* p;
    size_t         n;
    size_t         i = 0;
    bool           rex_w = false;
    int            rex_r = 0, rex_x = 0, rex_b = 0;
    bool           bad = false;

    uint8_t u8() {
        if (i >= n) { bad = true; return 0; }
        return p[i++];
    }
    int32_t i32() {
        if (i + 4 > n) { bad = true; return 0; }
        int32_t v = static_cast<int32_t>(
            static_cast<uint32_t>(p[i]) | (static_cast<uint32_t>(p[i + 1]) << 8) |
            (static_cast<uint32_t>(p[i + 2]) << 16) |
            (static_cast<uint32_t>(p[i + 3]) << 24));
        i += 4;
        return v;
    }
    int64_t i64() {
        if (i + 8 > n) { bad = true; return 0; }
        uint64_t v = 0;
        for (int k = 0; k < 8; ++k) v |= static_cast<uint64_t>(p[i + k]) << (8 * k);
        i += 8;
        return static_cast<int64_t>(v);
    }
};

std::string hex(uint64_t v, int width = 0) {
    char buf[32];
    if (width == 2)      std::snprintf(buf, sizeof buf, "0x%02llx", (unsigned long long)v);
    else if (width == 8) std::snprintf(buf, sizeof buf, "0x%08llx", (unsigned long long)v);
    else                 std::snprintf(buf, sizeof buf, "0x%llx", (unsigned long long)v);
    return buf;
}

// [base + index*scale + disp] with Intel spelling.
std::string mem_operand(Dec& d, int mod, int rm, bool rip_relative) {
    std::string s;
    int  scale = 1;
    int  index = -1;
    int  base  = -1;
    if (rm == 4) {                       // SIB follows
        // NOTE: the SIB byte must stay in `sib` -- an earlier version wrote
        // `sib = true` (as a "has SIB" flag) which overwrote the byte with 1
        // and made EVERY SIB operand print as [r9+rax].
        const uint8_t sib = d.u8();
        scale = 1 << (sib >> 6);
        index = ((sib >> 3) & 7) + (d.rex_x ? 8 : 0);
        base  = (sib & 7) + (d.rex_b ? 8 : 0);
        if (((sib >> 3) & 7) == 4 && !d.rex_x) index = -1;   // no index
        if ((sib & 7) == 5 && mod == 0) { base = -1; }        // disp32 only
    } else if (mod == 0 && rm == 5) {
        rip_relative = true;
    } else {
        base = rm + (d.rex_b ? 8 : 0);
    }
    int64_t disp = 0;
    if (mod == 1)      disp = static_cast<int8_t>(d.u8());
    else if (mod == 2) disp = d.i32();
    else if (mod == 0 && rip_relative) disp = d.i32();

    s = "[";
    bool first = true;
    if (rip_relative) {
        s += "rip";
        first = false;
    }
    if (base >= 0) {
        s += reg(base);
        first = false;
    }
    if (index >= 0) {
        if (!first) s += "+";
        s += reg(index);
        if (scale > 1) s += "*" + std::to_string(scale);
        first = false;
    }
    if (disp != 0 || first) {
        if (disp < 0) { s += "-"; s += hex(static_cast<uint64_t>(-disp)); }
        else          { if (!first) s += "+"; s += hex(static_cast<uint64_t>(disp)); }
    }
    s += "]";
    return s;
}

const char* cc_name(int cc) {
    static const char* n[16] = { "o", "no", "b", "ae", "e", "ne", "be", "a",
                                 "s", "ns", "p", "np", "l", "ge", "le", "g" };
    return n[cc & 15];
}

} // namespace

std::string disasm_x64(const std::vector<uint8_t>& code, size_t base) {
    std::string out;
    Dec d;
    d.p = code.data();
    d.n = code.size();
    char line[256];
    while (d.i < d.n) {
        const size_t start = d.i;
        d.rex_w = false; d.rex_r = d.rex_x = d.rex_b = 0;
        // REX prefix (0x40..0x4F)
        if (code[d.i] >= 0x40 && code[d.i] <= 0x4F) {
            const uint8_t rex = d.u8();
            d.rex_w = (rex & 8) != 0;
            d.rex_r = (rex & 4) ? 1 : 0;
            d.rex_x = (rex & 2) ? 1 : 0;
            d.rex_b = (rex & 1) ? 1 : 0;
        }
        std::string text;
        if (d.i >= d.n) break;
        const uint8_t op = d.u8();
        switch (op) {
            case 0x90: text = "nop"; break;
            case 0xC3: text = "ret"; break;
            case 0x99: text = d.rex_w ? "cqo" : "cdq"; break;
            case 0x50: case 0x51: case 0x52: case 0x53:
            case 0x54: case 0x55: case 0x56: case 0x57:
                text = "push " + reg(op - 0x50);
                break;
            case 0x58: case 0x59: case 0x5A: case 0x5B:
            case 0x5C: case 0x5D: case 0x5E: case 0x5F:
                text = "pop " + reg(op - 0x58);
                break;
            case 0xE8: { int32_t r = d.i32(); text = "call " + hex(base + d.i + r); break; }
            case 0xE9: { int32_t r = d.i32(); text = "jmp " + hex(base + d.i + r); break; }
            case 0xEB: { int8_t  r = static_cast<int8_t>(d.u8());
                         text = "jmp " + hex(base + d.i + static_cast<size_t>(r)); break; }
            case 0x69: case 0x6B: {
                uint8_t m = d.u8();
                int mod = m >> 6, r = ((m >> 3) & 7) + (d.rex_r ? 8 : 0), rm = m & 7;
                std::string rm_s = (mod == 3) ? reg(rm + (d.rex_b ? 8 : 0))
                                              : mem_operand(d, mod, rm, false);
                int32_t imm = (op == 0x6B) ? static_cast<int8_t>(d.u8()) : d.i32();
                text = "imul " + reg(r) + ", " + rm_s + ", " + hex((uint64_t)(int64_t)imm);
                break;
            }
            case 0xF7: {
                uint8_t m = d.u8();
                int mod = m >> 6, sub = (m >> 3) & 7, rm = m & 7;
                std::string rm_s = (mod == 3) ? reg(rm + (d.rex_b ? 8 : 0))
                                              : mem_operand(d, mod, rm, false);
                static const char* kSub[8] = {"test","test","not","neg","mul","imul","div","idiv"};
                text = std::string(kSub[sub]) + " " + rm_s;
                break;
            }
            case 0xFF: {
                uint8_t m = d.u8();
                int mod = m >> 6, sub = (m >> 3) & 7, rm = m & 7;
                int mreg = rm + (d.rex_b ? 8 : 0);
                std::string rm_s = (mod == 3) ? reg(mreg) : mem_operand(d, mod, rm, false);
                static const char* kSub[8] = {"inc","dec","call","call","jmp","jmp","push","?"};
                text = std::string(kSub[sub]) + " " + rm_s;
                break;
            }
            case 0xC7: {
                uint8_t m = d.u8();
                int mod = m >> 6, rm = m & 7;
                std::string rm_s = (mod == 3) ? reg(rm + (d.rex_b ? 8 : 0))
                                              : mem_operand(d, mod, rm, false);
                uint64_t imm = static_cast<uint64_t>(d.i32());
                text = "mov " + rm_s + ", " + hex(imm);
                break;
            }
            case 0x05: text = "add rax, " + hex((uint64_t)(int64_t)d.i32()); break;
            case 0x2D: text = "sub rax, " + hex((uint64_t)(int64_t)d.i32()); break;
            case 0x25: text = "and rax, " + hex((uint64_t)(uint32_t)d.i32()); break;
            case 0x35: text = "xor rax, " + hex((uint64_t)(uint32_t)d.i32()); break;
            case 0x09: text = "or  rax, " + hex((uint64_t)(uint32_t)d.i32()); break;
            case 0xB8: case 0xB9: case 0xBA: case 0xBB:
            case 0xBC: case 0xBD: case 0xBE: case 0xBF: {
                int r = (op - 0xB8) + (d.rex_b ? 8 : 0);
                uint64_t imm = d.rex_w ? static_cast<uint64_t>(d.i64())
                                       : static_cast<uint64_t>(d.i32());
                text = "mov " + reg(r) + ", " + hex(imm);
                break;
            }
            case 0x83: case 0x81: {
                uint8_t m = d.u8();
                int mod = m >> 6, sub = (m >> 3) & 7, rm = m & 7;
                std::string rm_s = (mod == 3) ? reg(rm + (d.rex_b ? 8 : 0))
                                              : mem_operand(d, mod, rm, false);
                static const char* kSub[8] = {"add","or","adc","sbb","and","sub","xor","cmp"};
                int64_t imm = (op == 0x83) ? static_cast<int8_t>(d.u8()) : d.i32();
                text = std::string(kSub[sub]) + " " + rm_s + ", " + hex((uint64_t)imm);
                break;
            }
            case 0x01: case 0x29: case 0x31: case 0x39: {
                uint8_t m = d.u8();
                int mod = m >> 6, r = ((m >> 3) & 7) + (d.rex_r ? 8 : 0), rm = m & 7;
                std::string rm_s = (mod == 3) ? reg(rm + (d.rex_b ? 8 : 0))
                                              : mem_operand(d, mod, rm, false);
                const char* mn = op == 0x01 ? "add" : op == 0x29 ? "sub"
                               : op == 0x31 ? "xor" : "cmp";
                text = std::string(mn) + " " + rm_s + ", " + reg(r);
                break;
            }
            case 0x89: case 0x8B: case 0x8D: {
                uint8_t m = d.u8();
                int mod = m >> 6, r = ((m >> 3) & 7) + (d.rex_r ? 8 : 0), rm = m & 7;
                std::string rm_s = (mod == 3) ? reg(rm + (d.rex_b ? 8 : 0))
                                              : mem_operand(d, mod, rm, false);
                const char* mn = op == 0x89 ? "mov" : op == 0x8B ? "mov" : "lea";
                // 0x89 is store direction: mov r/m, r. 0x8B/0x8D: mov/lea r, r/m.
                text = op == 0x89 ? (std::string(mn) + " " + rm_s + ", " + reg(r))
                                  : (std::string(mn) + " " + reg(r) + ", " + rm_s);
                break;
            }
            case 0x85: {
                uint8_t m = d.u8();
                int mod = m >> 6, r = ((m >> 3) & 7) + (d.rex_r ? 8 : 0), rm = m & 7;
                std::string rm_s = (mod == 3) ? reg(rm + (d.rex_b ? 8 : 0))
                                              : mem_operand(d, mod, rm, false);
                text = "test " + rm_s + ", " + reg(r);
                break;
            }
            case 0xD1: case 0xD3: case 0xC1: {
                uint8_t m = d.u8();
                int mod = m >> 6, sub = (m >> 3) & 7, rm = m & 7;
                std::string rm_s = (mod == 3) ? reg(rm + (d.rex_b ? 8 : 0))
                                              : mem_operand(d, mod, rm, false);
                static const char* kSub[8] = {"rol","ror","rcl","rcr","shl","shr","?","sar"};
                std::string cnt = op == 0xD1 ? "1" : op == 0xD3 ? "cl"
                                                               : hex(d.u8());
                text = std::string(kSub[sub]) + " " + rm_s + ", " + cnt;
                break;
            }
            case 0x0F: {
                const uint8_t op2 = d.u8();
                if (op2 >= 0x80 && op2 <= 0x8F) {
                    int32_t r = d.i32();
                    text = std::string("j") + cc_name(op2 & 15) + " " + hex(base + d.i + r);
                } else if (op2 >= 0x90 && op2 <= 0x9F) {
                    uint8_t m = d.u8();
                    int rm = m & 7;
                    text = std::string("set") + cc_name(op2 & 15) + " " + reg(rm + (d.rex_b ? 8 : 0));
                } else if (op2 == 0xAF) {
                    uint8_t m = d.u8();
                    int mod = m >> 6, r = ((m >> 3) & 7) + (d.rex_r ? 8 : 0), rm = m & 7;
                    std::string rm_s = (mod == 3) ? reg(rm + (d.rex_b ? 8 : 0))
                                                  : mem_operand(d, mod, rm, false);
                    text = "imul " + reg(r) + ", " + rm_s;
                } else if (op2 == 0xB6 || op2 == 0xB7) {
                    uint8_t m = d.u8();
                    int mod = m >> 6, r = ((m >> 3) & 7) + (d.rex_r ? 8 : 0), rm = m & 7;
                    std::string rm_s = (mod == 3) ? reg(rm + (d.rex_b ? 8 : 0))
                                                  : mem_operand(d, mod, rm, false);
                    text = std::string(op2 == 0xB6 ? "movzx " : "movzx ") + reg(r) +
                           ", " + rm_s;
                } else {
                    text = "db 0x0f, " + hex(op2, 2);
                }
                break;
            }
            default:
                text = "db " + hex(op, 2);
                break;
        }
        // byte column
        std::string bytes;
        for (size_t k = start; k < d.i && k < start + 15; ++k) {
            char b[8];
            std::snprintf(b, sizeof b, "%02x ", code[k]);
            bytes += b;
        }
        std::snprintf(line, sizeof line, "%06zx  %-45s %s\n",
                      start + base, bytes.c_str(), text.c_str());
        out += line;
    }
    return out;
}

} // namespace jms
