#pragma once
// Whitepaper 3.4: platform descriptor and the two-level
// "platform-independent slot -> ISA register" mapping. Compiled into JER, so
// the IR itself never contains an ISA register number (INV-1 / 2.7).
#include "common/jms_core.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace jms {

constexpr uint8_t REG_SPILL = 0xFE;   // slot unavailable on this backend
constexpr uint8_t MAP_LOGIC_STACK = 0xFF;  // logic-stack class, never a GPR

enum class MapKind : uint8_t { GPR, FRAME_SLOT, LOGIC_STACK };
struct MapResult {
    MapKind  kind = MapKind::FRAME_SLOT;
    uint8_t  phys = 0;
    uint16_t slot = 0;
};

enum CallingConvention : uint8_t { CC_SYSV = 0, CC_WIN64 = 1 };

// Appendix B.3: the translator revision is part of the platform fingerprint.
// A new instruction-selection revision invalidates every .ump cache entry,
// so an upgrade is never misreported as an INV-1 non-determinism failure.
// Bump on ANY change to the emitted instruction stream. It is part of the
// platform fingerprint, which keys the 3.6 .ump cache: without a bump a stale
// cache entry is compared against the new deterministic translation and trips
// the INV-1 check (that is the check doing its job, not a false positive).
constexpr uint8_t TRANSLATOR_REV = 26;

struct PlatformDesc {
    uint8_t slot_budget = 8;                 // C, whitepaper 2.7
    std::array<uint8_t, SLOT_COUNT> phys_of_slot{};
    uint8_t calling_convention = CC_WIN64;
    bool    can_promote_slot = false;
    bool    gpr_resident = false;            // 3.4 static rule: keep C slots in GPRs
    bool    aarch64 = false;                 // AArch64 fixed-width backend (vs x86-64)
    bool    has_emitter = false;             // backend has an instruction selector
    std::array<uint8_t, 16> platform_fp{};   // appendix B.3
    const char* name = "x86-64";
};

// x86-64: slots 0..7 -> rax,rcx,rdx,rbx,rsi,rdi,r8,r9 (avoid rsp/rbp).
// The numbers are ENCODINGS (0=rax, 1=rcx, 2=rdx, 3=rbx), so slot 2 is RDX --
// which matters to any emitter that must avoid the IDIV/CQO pair.
// Slots >= C are frame slots. The ISA / calling convention / fingerprint
// differ per descriptor; the slot budget is always the public C = 8 (2.7).
inline const PlatformDesc& x64_desc() {
    static const PlatformDesc d = [] {
        PlatformDesc p;
        p.slot_budget = 8;
        // Slots 0..7: the C = 8 public window (args + temporaries).
        // Slots 8..9: the variable holder. r14/r15 are free because the
        // register file now lives inline in NativeContext, addressed off r13;
        // that is what makes ten GPR-resident slots possible.
        p.phys_of_slot = { 0, 1, 2, 3, 6, 7, 8, 9, 14, 15,
                           REG_SPILL, REG_SPILL, REG_SPILL, REG_SPILL,
                           REG_SPILL, REG_SPILL };
        p.calling_convention = CC_WIN64;
        p.can_promote_slot = true;
        p.gpr_resident = true;
        p.has_emitter = true;
        // ISA(4) | features(4) | cc(2) | endian/width(2) | reserved(4)
        const uint8_t fp[16] = { 'X','8','6','_', 0,0,0,TRANSLATOR_REV,
                                 0,1, 1,8, 0,0,0,0 };
        for (size_t i = 0; i < 16; ++i) p.platform_fp[i] = fp[i];
        p.name = "x86-64/win64";
        return p;
    }();
    return d;
}

// 3.4: the other descriptors required by the specification. They declare the
// same public budget and the two-level mapping, but have no instruction
// selector yet; Translator refuses them explicitly instead of silently
// emitting x86-64 code under a different fingerprint.
inline const PlatformDesc& x64_sysv_desc() {
    static const PlatformDesc d = [] {
        PlatformDesc p = x64_desc();
        p.calling_convention = CC_SYSV;
        p.platform_fp[8] = 0; p.platform_fp[9] = 0;
        p.platform_fp[7] = TRANSLATOR_REV;
        p.name = "x86-64/sysv";
        p.has_emitter = true;
        p.gpr_resident = true;
        return p;
    }();
    return d;
}
inline const PlatformDesc& arm64_desc() {
    static const PlatformDesc d = [] {
        PlatformDesc p;
        p.slot_budget = 8;
        p.phys_of_slot = { 0,1,2,3,4,5,6,7,
                           REG_SPILL, REG_SPILL, REG_SPILL, REG_SPILL,
                           REG_SPILL, REG_SPILL, REG_SPILL, REG_SPILL };
        p.calling_convention = CC_SYSV;
        p.can_promote_slot = false;
        p.gpr_resident = false;
        p.aarch64 = true;
        // P2 phase 2: the ARM64 backend starts as an explicit refusal (INV-1
        // contract). JMS_ARM64_EMITTER=1 opts into the minimal deterministic
        // subset so native==template can be A/B-tested on real ARM64 runners
        // without changing the default refusal behaviour.
        p.has_emitter = std::getenv("JMS_ARM64_EMITTER") != nullptr;
        const uint8_t fp[16] = { 'A','6','4','_', 0,0,0,TRANSLATOR_REV,
                                 0,0, 1,8, 0,0,0,0 };
        for (size_t i = 0; i < 16; ++i) p.platform_fp[i] = fp[i];
        p.name = p.has_emitter ? "arm64 (minimal emitter)" : "arm64 (no emitter yet)";
        return p;
    }();
    return d;
}
inline const PlatformDesc& riscv_desc() {
    static const PlatformDesc d = [] {
        PlatformDesc p;
        p.slot_budget = 8;
        p.phys_of_slot = { 0,1,2,3,4,5,6,7,
                           REG_SPILL, REG_SPILL, REG_SPILL, REG_SPILL,
                           REG_SPILL, REG_SPILL, REG_SPILL, REG_SPILL };
        p.calling_convention = CC_SYSV;
        p.can_promote_slot = false;
        p.gpr_resident = false;
        // P2 phase 11: opt-in minimal deterministic RV64 emitter. Keeping the
        // default refusal preserves the INV-1 contract on hosts without an
        // emitter while allowing Unicorn/CI verification of the byte stream.
        p.has_emitter = std::getenv("JMS_RISCV_EMITTER") != nullptr;
        const uint8_t fp[16] = { 'R','V','6','4', 0,0,0,TRANSLATOR_REV,
                                 0,0, 1,8, 0,0,0,0 };
        for (size_t i = 0; i < 16; ++i) p.platform_fp[i] = fp[i];
        p.name = p.has_emitter ? "riscv64 (minimal emitter)" :
                                 "riscv64 (no emitter yet)";
        return p;
    }();
    return d;
}

// 3.4: the host default follows the actual OS calling convention. On Linux
// the emitted prologue MUST use rdi/rsi (SysV), not Win64's rcx/rdx.
inline const PlatformDesc& current_platform() {
#ifdef _WIN32
    // Windows on ARM64 is deliberately NOT mapped to arm64_desc: its ABI
    // differs from AAPCS64 in the details that matter here. Say so instead of
    // emitting a prologue that only looks right.
    return x64_desc();
#elif defined(__aarch64__) || defined(_M_ARM64)
    return arm64_desc();          // macOS / Linux on ARM64
#else
    return x64_sysv_desc();
#endif
}
// Unknown names must not fall back silently: a typo in --platform= would
// otherwise run the wrong backend and look like a codegen bug.
inline bool platform_name_known(const std::string& name) {
    return name.empty() || name == "win64" || name == "sysv" ||
           name == "arm64" || name == "riscv";
}
inline const PlatformDesc& platform_by_name(const std::string& name) {
    if (name == "sysv")  return x64_sysv_desc();
    if (name == "arm64") return arm64_desc();
    if (name == "riscv") return riscv_desc();
    return x64_desc();
}

inline MapResult map_register(uint8_t jms_reg, const PlatformDesc& p) {
    uint8_t cls = reg_class(jms_reg);
    uint8_t idx = reg_index(jms_reg);
    if (cls == REG_LOGIC) return { MapKind::LOGIC_STACK, 0, idx };
    if (idx >= SLOT_COUNT) return { MapKind::FRAME_SLOT, 0, idx };
    // Residency is decided by the descriptor's map, not by the C = 8 public
    // budget: slots 8/9 are resident too (see phys_of_slot).
    uint8_t phys = p.phys_of_slot[idx];
    if (phys == REG_SPILL || phys == MAP_LOGIC_STACK)
        return { MapKind::FRAME_SLOT, 0, idx };
    return { MapKind::GPR, phys, 0 };
}

inline std::string fingerprint_hex(const PlatformDesc& p) {
    std::string out;
    char buf[3];
    for (uint8_t b : p.platform_fp) {
        std::snprintf(buf, sizeof(buf), "%02X", b);
        out += buf;
    }
    return out;
}

inline std::string hex64(uint64_t v) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llX",
                  static_cast<unsigned long long>(v));
    return std::string(buf);
}

} // namespace jms
