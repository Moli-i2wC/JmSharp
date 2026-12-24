#pragma once
// Whitepaper 3.3 / 3.5 / 3.6 / 3.7: the standard JER execution framework.
// Translator performs deterministic instruction selection at LOAD time,
// Executor runs the resulting code from an RW->RX page, UmpCache stores the
// translation result, and ExecutionTrack records which functions still need
// the TRACK_UNRESOLVED template stub.
#include "jer/platform.h"

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace jms {

// Forward declaration avoids a cycle: runtime.h owns the JER facade and
// includes this header; native.cpp includes runtime.h for the IR model.
struct LoadedMsrt;

// 3.7: TRACK_UNRESOLVED is a template stub for functions whose IR contains
// operations the deterministic translator does not emit yet; it is NOT a
// profiling/JIT slow path. TRACK_TRANSLATED code is never rewritten.
enum class ExecutionTrack : uint8_t {
    TRACK_UNRESOLVED = 0,
    TRACK_TRANSLATED = 1,
};

// 3.3 runtime service stub contract. A translated function emits a fixed
// call site for every opcode whose side effect lives outside the register
// file (pool, logic stack, FFI, calls). The service layer reports failures by
// error code and NEVER lets a C++ exception cross the machine-code boundary.
struct NativeServices {
    void*       self = nullptr;
    int32_t   (*step)(void* self, uint32_t func_index, uint32_t pc,
                      int64_t* slots) = nullptr;
    const char* (*last_error)(void* self) = nullptr;
};

// 3.3 inline CALL: maximum recursion depth (one frame layer per CALL).
constexpr uint32_t MAX_FRAME_DEPTH = 64;

// 3.5 JmsContext (whitepaper 3.5 / 10.3). Offsets are part of the emitted
// machine-code contract:
//   0 slots | 8 result | 16 error | 20 steps | 24 max_steps | 28 frame_depth
//   32 service_self | 40 service_step | 48 last_error
struct NativeContext {
    int64_t* slots = nullptr;    // == regs; kept for the service-stub signature
    int64_t  result = 0;
    int32_t  error = 0;          // 0 = ok
    uint32_t steps = 0;
    uint32_t max_steps = 10000000;
    uint32_t frame_depth = 0;    // 3.3 inline CALL: per-frame slot layer index
    void*    service_self = nullptr;
    int32_t  (*service_step)(void*, uint32_t, uint32_t, int64_t*) = nullptr;
    const char* (*last_error)(void*) = nullptr;

    // ---- Inline memory access descriptor (NEW) ---------------------------
    // Filled by the runtime at setup from the REAL MemoryPool object using
    // offsetof/sizeof, so the emitter needs no hardcoded C++ layout. Native
    // LOAD does: idx=handle&MASK; block=&blocks_[idx-1]; data=*(block+offData);
    // any failed check jumps to the service slow path which reports the exact
    // error. `blocks_` is a RESERVED vector (65536) whose data() never moves.
    struct LoadDesc {
        const uint8_t* blocks_base = nullptr;  // &blocks_[0] (Block array)
        uint64_t       blocks_size = 0;        // blocks_.size() (bounds)
        uint32_t       block_stride = 0;       // sizeof(Block)
        uint16_t       off_data = 0;           // offsetof(Block, data)
        uint16_t       off_alive = 0;          // offsetof(Block, alive)
        uint16_t       off_state = 0;          // offsetof(Block, state)
        uint16_t       off_size = 0;           // offsetof(Block, size)
        uint8_t        enabled = 0;            // 1 = inline LOAD active
        uint64_t       dyn_offset = 0;         // scratch for dynamic-offset LOAD
        // 3.3 inline CALL: highest legal r12 value (frame_base + 63*stride).
        // The emitter compares r12 against this instead of keeping a depth
        // counter in memory: one read per CALL, no RMW chain.
        const uint8_t* frame_limit = nullptr;
        // Stack-array area (v2 super-binding): one contiguous RAM block holding
        // all compile-time-proven local valt arrays. Native STACK_LOAD/STORE
        // read this base once and index by the byte offset. Set up by the
        // runtime before execute; nullptr disables the fast path.
        int64_t* stack_base = nullptr;
    } load_desc;

    // The register file lives INLINE, after the fields above, so the emitter
    // can address every slot as [r13 + kRegOff + i*8]. That frees r14 (which
    // used to hold a pointer to an external array); r14/r15 are now slots 8/9.
    int64_t  regs[SLOT_COUNT] = {};
};
using JmsContext = NativeContext;

struct NativeFunction {
    uint32_t             func_index = 0;
    std::vector<uint8_t> code;
    uint32_t             frame_size = 0;    // spill_count * 8 (3.5)
    uint32_t             frame_slots = 0;   // spill_count
    uint64_t             hash = 0;          // deterministic code hash
    // 3.3 inline CALL: (offset of rel32 displacement, callee function index).
    std::vector<std::pair<size_t, uint32_t>> call_patches;
};

struct FunctionState {
    ExecutionTrack track = ExecutionTrack::TRACK_UNRESOLVED;
    uint32_t       pending_count = 0;      // unresolvable IR ops, not a hotness counter
    std::unique_ptr<NativeFunction> translated_code;
};

// 3.3 Translator: fixed, one-to-one / one-to-many instruction selection.
// Every opcode has a deterministic emission rule; opcodes with out-of-register
// effects emit a fixed call into NativeServices (the 3.3 service stub).
class Translator {
public:
    explicit Translator(const PlatformDesc& p = current_platform()) : p_(p) {}
    // `is_entry` controls the ABI prologue: only the entry function is
    // called from C++ with (JmsContext*, frame_base); inline CALL targets
    // keep r13/r12/r14/r15 from the caller and use no ABI prologue.
    std::unique_ptr<NativeFunction> translate(const LoadedMsrt& m,
                                             uint32_t func_index,
                                             bool is_entry = true) const;
    static bool supports_opcode(uint8_t op);
    static bool needs_service(uint8_t op);
    static const char* subset_name() { return "x86-64 full deterministic subset"; }
    // Bump this whenever the emitter can produce different machine code for
    // the same IR. The cache path embeds it, so a stale `.ump` from an older
    // emitter can never be served to a newer one.
    // r14: division by 2^k is four ALU instructions (GCC sequence) instead of
    // IDIV; IR_TABLE_JUMP already lowers to an indirect jump.
    // old:
    // (table entries are base-relative offsets, so no runtime address needed).
    // r26: TABLE_ADD skips index clamp when AST proves the key is `% N`;
    // non-negative MOD dividends use the unsigned Mersenne/pow2 paths.
    // r28: div32 magic uses a proven-non-negative dividend fast path (6 vs 11
    // instructions: no sign handling / int32 sign-extension churn).
    // Bump whenever emitted bytes change: the UMP cache key includes this
    // revision, so a toolchain upgrade cannot reuse stale machine code.
    // r29: inline LOAD/STORE guard against demoted (FLASH, data==nullptr) blocks.
    // r30: div32 quotient lands inline (one fewer branch in the hot loop).
    // r31: AArch64 minimal backend (separate fingerprint 'A64_', does not
    //      affect x86-64 emitted bytes but shares the revision namespace).
    // r32: div32 emits NO unreachable IDIV/service cold blocks (break past
    //      them); arith hot loop drops from 3 to 2 branches, 648 -> 438 bytes.
    // r33: ARM64 phase 4 — inline ICMP (CMP+CSET) and local control flow
    //      (CBZ/CBNZ + B with PC-relative patch). x86 bytes unchanged.
    // r34: ARM64 phase 5 — inline BL CALL (frame-layer switch + depth guard)
    //      and frame SPILL/RELOAD. x86 bytes unchanged.
    // r35: ARM64 phase 6 — inline constant DIV/MOD (SDIV/MSUB), AND/OR/XOR/
    //      NEG/NOT, and imm12-safe ADD/SUB/ICMP. x86 bytes unchanged.
    static const char* revision() { return "r35"; }
    const PlatformDesc& platform() const { return p_; }
private:
    // 3.4: two static emission strategies chosen only by PlatformDesc, never
    // by a runtime counter. gpr_resident keeps the C public slots in physical
    // GPRs (phys_of_slot); the conservative strategy lowers every slot to the
    // frame-slot layout (2.7 rule 4).
    std::unique_ptr<NativeFunction> translate_gpr(const LoadedMsrt& m,
                                                  uint32_t func_index,
                                                  bool is_entry) const;
    std::unique_ptr<NativeFunction> translate_frame(const LoadedMsrt& m,
                                                    uint32_t func_index,
                                                    bool is_entry) const;
    // P2 phase 2: AArch64 fixed-width backend, frame-resident slots, minimal
    // deterministic subset. Returns nullptr for anything it cannot emit so
    // the caller keeps the explicit TRACK_UNRESOLVED contract.
    std::unique_ptr<NativeFunction> translate_arm64(const LoadedMsrt& m,
                                                    uint32_t func_index,
                                                    bool is_entry) const;
    PlatformDesc p_;
};

// 3.5 Executor: allocate RW, copy, switch once to RX (W^X), call, release.
// EntryFn follows the standard signature: (JmsContext*, void* frame_base),
// returning an int status code; the 64-bit result stays in ctx->result.
class Executor {
public:
    static int64_t execute(const NativeFunction& fn, JmsContext* ctx,
                           void* frame_base);
    // 3.3 inline CALL: translate every function into ONE RW->RX code page,
    // patch call displacements by callee index, and enter at `entry`.
    // On AArch64 the patch is a word-relative BL instead of x86 rel32.
    static int64_t execute_program(const std::vector<const NativeFunction*>& funcs,
                                   uint32_t entry_index, JmsContext* ctx,
                                   void* frame_base, uint32_t frame_stride,
                                   bool aarch64 = false);
};

// 3.6 / appendix B.2: 40-byte header, all five conditions must match.
#pragma pack(push, 1)
struct UmpHeader {
    char     magic[4];        // "UMP\0"
    uint32_t version;         // 2
    uint8_t  platform[16];
    uint64_t msrt_hash;
    uint32_t code_size;
    uint32_t checksum;
};
#pragma pack(pop)
static_assert(sizeof(UmpHeader) == 40, "UmpHeader must be 40 bytes");

class UmpCache {
public:
    explicit UmpCache(std::string runtime_dir,
                      const PlatformDesc& p = current_platform());
    std::string path_for(uint64_t msrt_hash, uint32_t func_index) const;
    bool save(const std::string& path, const NativeFunction& fn,
              uint64_t msrt_hash) const;
    // Returns nullptr on any mismatch (magic/version/fp/hash/checksum).
    std::unique_ptr<NativeFunction> load(const std::string& path,
                                        uint64_t msrt_hash) const;
    static uint32_t checksum(const std::vector<uint8_t>& code);
private:
    std::string   dir_;
    PlatformDesc  p_;
};

uint64_t native_code_hash(const std::vector<uint8_t>& code);

} // namespace jms
