#pragma once
// Whitepaper 3.3 / 3.5 / 3.6 / 3.7: the standard JER execution framework.
// Translator performs deterministic instruction selection at LOAD time,
// Executor runs the resulting code from an RW->RX page, UmpCache stores the
// translation result, and ExecutionTrack records which functions still need
// the TRACK_UNRESOLVED template stub.
#include "jer/platform.h"
#include "jer/backend_api.h"

#include <cstddef>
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

// 3.3 inline IR_DISPATCH: runtime-owned POD view of the frozen 4.6 slot page.
// `flat[owner * JMS_DISPATCH_DI_LIMIT + di]` resolves the full ChangeTable
// semantics (writable slot -> extension chain -> default impl, -1 on error)
// and is updated in place by $load/$unload so emitted code sees mutations with
// no invalidation. `code_addrs[impl]` is filled by execute_program with the
// absolute entry address of every function in the linked code page.
constexpr uint32_t JMS_DISPATCH_DI_LIMIT = 256;  // di is a uint8_t IR operand
struct JmsDispatchDesc {
    const int32_t*     flat = nullptr;      // [owner_count * 256]
    uint32_t           owner_count = 0;
    const void* const* code_addrs = nullptr; // [code_count] by function index
    uint32_t           code_count = 0;
};

// 3.5 JmsContext (whitepaper 3.5 / 10.3). Offsets are part of the emitted
// machine-code contract:
//   0 slots | 8 result | 16 error | 20 steps | 24 max_steps | 28 frame_depth
//   32 service_self | 40 service_step | 48 service_dispatch | 56 last_error
struct NativeContext {
    int64_t* slots = nullptr;    // == regs; kept for the service-stub signature
    int64_t  result = 0;
    int32_t  error = 0;          // 0 = ok
    uint32_t steps = 0;
    uint32_t max_steps = 10000000;
    uint32_t frame_depth = 0;    // 3.3 inline CALL: per-frame slot layer index
    void*    service_self = nullptr;
    int32_t  (*service_step)(void*, uint32_t, uint32_t, int64_t*) = nullptr;
    // Returns the impl function index (>= 0), or -1 on error with last_error()
    // describing it. Never throws across the machine-code boundary.
    int32_t  (*service_dispatch)(void*, uint32_t, uint32_t) = nullptr;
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
        // 3.3 inline DISPATCH: non-null enables the direct slot-page lookup;
        // null falls back to the interpreter service_step for IR_DISPATCH.
        JmsDispatchDesc* dispatch = nullptr;
    } load_desc;

    // The register file lives INLINE, after the fields above, so the emitter
    // can address every slot as [r13 + kRegOff + i*8]. That frees r14 (which
    // used to hold a pointer to an external array); r14/r15 are now slots 8/9.
    int64_t  regs[SLOT_COUNT] = {};
    // Second return register for 128-bit `full` returns (pair r0:r1), placed
    // after the frozen header/regs offsets so existing ABI offsets stay intact.
    int64_t  full_ret_lo = 0;
};
using JmsContext = NativeContext;

// Compile-time fingerprint of the machine-code-visible context layout. Emitted
// instructions hardcode these offsets (r13+off on x86-64, x19+off on AArch64),
// so any change to NativeContext or LoadDesc must change this tag and make the
// backend handshake fail rather than silently execute against wrong offsets.
constexpr uint64_t jms_context_layout_tag() {
    using LD = NativeContext::LoadDesc;
    uint64_t h = 14695981039346656037ull;
    h = jms_layout_mix(h, sizeof(NativeContext));
    h = jms_layout_mix(h, offsetof(NativeContext, regs));
    h = jms_layout_mix(h, offsetof(NativeContext, result));
    h = jms_layout_mix(h, offsetof(NativeContext, error));
    h = jms_layout_mix(h, offsetof(NativeContext, steps));
    h = jms_layout_mix(h, offsetof(NativeContext, max_steps));
    h = jms_layout_mix(h, offsetof(NativeContext, frame_depth));
    h = jms_layout_mix(h, offsetof(NativeContext, service_self));
    h = jms_layout_mix(h, offsetof(NativeContext, service_step));
    h = jms_layout_mix(h, offsetof(NativeContext, service_dispatch));
    h = jms_layout_mix(h, offsetof(NativeContext, last_error));
    h = jms_layout_mix(h, offsetof(NativeContext, load_desc));
    h = jms_layout_mix(h, offsetof(LD, blocks_base));
    h = jms_layout_mix(h, offsetof(LD, blocks_size));
    h = jms_layout_mix(h, offsetof(LD, block_stride));
    h = jms_layout_mix(h, offsetof(LD, off_data));
    h = jms_layout_mix(h, offsetof(LD, off_alive));
    h = jms_layout_mix(h, offsetof(LD, off_state));
    h = jms_layout_mix(h, offsetof(LD, off_size));
    h = jms_layout_mix(h, offsetof(LD, enabled));
    h = jms_layout_mix(h, offsetof(LD, dyn_offset));
    h = jms_layout_mix(h, offsetof(LD, frame_limit));
    h = jms_layout_mix(h, offsetof(LD, stack_base));
    h = jms_layout_mix(h, offsetof(LD, dispatch));
    h = jms_layout_mix(h, sizeof(JmsDispatchDesc));
    h = jms_layout_mix(h, offsetof(JmsDispatchDesc, flat));
    h = jms_layout_mix(h, offsetof(JmsDispatchDesc, owner_count));
    h = jms_layout_mix(h, offsetof(JmsDispatchDesc, code_addrs));
    h = jms_layout_mix(h, offsetof(JmsDispatchDesc, code_count));
    h = jms_layout_mix(h, JMS_DISPATCH_DI_LIMIT);
    h = jms_layout_mix(h, MAX_FRAME_DEPTH);
    return h;
}
constexpr uint64_t JMS_CONTEXT_LAYOUT_TAG = jms_context_layout_tag();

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
// 3.3 Translator facade: JER core contains NO ISA emitter. Every
// translation is delegated to the registered C ABI v1 backend plugin whose
// descriptor matches `PlatformDesc::platform_fp`; the plugin owns instruction
// selection, code linking, and W^X execution.
class Translator {
public:
    explicit Translator(const PlatformDesc& p = current_platform()) : p_(p) {}
    // `is_entry` controls the ABI prologue: only the entry function is
    // called from C++ with (JmsContext*, frame_base); inline CALL targets
    // inherit the caller's frame registers and use no ABI prologue.
    std::unique_ptr<NativeFunction> translate(const LoadedMsrt& m,
                                             uint32_t func_index,
                                             bool is_entry = true) const;
    static bool supports_opcode(uint8_t op,
                                const PlatformDesc& p = current_platform());
    static bool needs_service(uint8_t op,
                              const PlatformDesc& p = current_platform());
    static const char* subset_name(const PlatformDesc& p = current_platform());
    // Emitted-byte revision of the active backend plugin (feeds the .ump
    // cache key, so a toolchain upgrade cannot reuse stale machine code).
    static const char* revision(const PlatformDesc& p = current_platform());
    const PlatformDesc& platform() const { return p_; }
private:
    PlatformDesc p_;
};

// 3.5 Executor: allocate RW, copy, switch once to RX (W^X), call, release.
// EntryFn follows the standard signature: (JmsContext*, void* frame_base),
// returning an int status code; the 64-bit result stays in ctx->result.
class Executor {
public:
    static int64_t execute(const NativeFunction& fn, JmsContext* ctx,
                           void* frame_base,
                           const PlatformDesc& p = current_platform());
    // 3.3 inline CALL: the backend plugin links every function into ONE
    // RW->RX code page, patches its ISA-specific call displacements by
    // callee index, and enters at `entry_index`.
    static int64_t execute_program(const std::vector<const NativeFunction*>& funcs,
                                   uint32_t entry_index, JmsContext* ctx,
                                   void* frame_base, uint32_t frame_stride,
                                   const PlatformDesc& p = current_platform());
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
