#pragma once
// ===========================================================================
// JER backend plugin ABI v1 -- FROZEN CONTRACT
// ===========================================================================
// The compiler (jdk) and the JER runtime are separate programs connected only
// by the frozen IR/image protocol in common/jms_core.h
// (JMS_IR_PROTOCOL_VERSION). Inside JER, the core and each platform backend
// are connected ONLY by this C ABI:
//
//   * both sides are compiled against the SAME JMS_BACKEND_ABI_VERSION and
//     JMS_IR_PROTOCOL_VERSION, negotiated at registration/load time (hard
//     refusal on any mismatch, never silent fallback);
//   * no STL object, allocator state, exception, or C++ vtable crosses the
//     boundary -- JmsNativeCode is a POD owned and freed by the plugin;
//   * the vtable is called ONCE per translation / program link, never per
//     emitted instruction: generated code calls the fixed service site
//     directly, so plugin dispatch adds ZERO runtime overhead.
//
// A backend may be linked statically into a single-platform JER (one plugin
// registered) or loaded dynamically from a .so/.dll exporting
// `jms_backend_entry(abi_version, ir_protocol_version)`.
// ===========================================================================
#include "common/jms_core.h"

#include <cstdint>

namespace jms {

constexpr uint32_t JMS_BACKEND_ABI_VERSION = 1;
constexpr uint32_t JMS_BACKEND_ABI_MAGIC   = 0x3142444Au; // "JBD1"

enum JmsBackendFlags : uint32_t {
    JBF_HAS_EMITTER    = 1u << 0,  // backend emits native code
    JBF_GPR_RESIDENT   = 1u << 1,  // x86-64 physical-GPR slot strategy
    JBF_FRAME_RESIDENT = 1u << 2,  // frame-slot strategy
    JBF_AARCH64        = 1u << 3,  // AArch64 / AAPCS64
};

// 4-byte link patch inside JmsNativeCode::code. x86-64 interprets it as a
// rel32 displacement; AArch64 interprets it as a word-relative BL imm26.
struct JmsCallPatch {
    uint32_t at;      // byte offset of the 4-byte patch slot
    uint32_t callee;  // function index in the program
};

// Machine code buffer owned by the backend plugin. `translate` fills it;
// `free_code` releases `code` and `patches`. No STL types cross the ABI.
struct JmsNativeCode {
    uint8_t*      code = nullptr;
    uint32_t      code_size = 0;
    uint32_t      frame_size = 0;
    uint32_t      frame_slots = 0;
    uint64_t      hash = 0;
    JmsCallPatch* patches = nullptr;
    uint32_t      patch_count = 0;
    void*         private_handle = nullptr;  // opaque, backend-owned
};

// Fixed descriptor; part of the version handshake.
struct JmsBackendInfo {
    uint32_t magic = JMS_BACKEND_ABI_MAGIC;
    uint32_t abi_version = JMS_BACKEND_ABI_VERSION;
    uint32_t ir_protocol_version = JMS_IR_PROTOCOL_VERSION;
    uint32_t flags = 0;
    char     platform_id[8] = {};      // "X86_", "A64_", "RV64"
    uint8_t  platform_fp[16] = {};     // appendix B.3 fingerprint
    uint32_t translator_rev = 0;       // emitted-byte revision (e.g. 35)
    const char* name = nullptr;
    const char* subset_name = nullptr;
    const char* revision = nullptr;    // e.g. "r35"
};

// Host services handed to the plugin at init time. The plugin must NEVER let
// a C++ exception cross `execute` / `execute_program`; it reports failures
// through `error(host_ctx, message)` and returns 0.
typedef void (*JmsBackendErrorFn)(void* host_ctx, const char* message);
// The three layout tags are compile-time fingerprints of the C++ structures
// behind the opaque `msrt` and `ctx` pointers: the on-disk IR PODs, the in-memory
// image view (including STL container sizes), and the machine-code-visible
// context. The plugin MUST refuse init() if any differs from its own compiled-in
// tag: that catches silent struct/STL-layout drift even when the manual version
// constants were not bumped.
struct JmsBackendHost {
    uint32_t abi_version = JMS_BACKEND_ABI_VERSION;
    uint32_t ir_protocol_version = JMS_IR_PROTOCOL_VERSION;
    uint64_t ir_layout_tag = JMS_IR_LAYOUT_TAG;
    uint64_t image_layout_tag = 0;    // filled by JER core from JMS_IMAGE_LAYOUT_TAG
    uint64_t context_layout_tag = 0;  // filled by JER core from JMS_CONTEXT_LAYOUT_TAG
    JmsBackendErrorFn error = nullptr;
    void* host_ctx = nullptr;
};

// `msrt` is an opaque const pointer to the JER core's loaded image
// (LoadedMsrt). The plugin interprets it using the frozen IR protocol
// (common/jms_core.h + jer/runtime.h LoadedFunction/LoadedMsrt layout).
// `ctx` is JmsContext* (NativeContext, jer/native.h); its field offsets are
// part of the emitted-machine-code contract.
struct JmsBackendVTable {
    // Version handshake. Returns 1 when both versions match, 0 otherwise.
    int (*init)(const JmsBackendHost* host);
    const JmsBackendInfo* (*info)(void);
    int (*supports_opcode)(uint8_t op);
    int (*needs_service)(uint8_t op);
    // Returns 0 = ok, 1 = opcode/subset unsupported (TRACK_UNRESOLVED),
    // 2 = hard error (reported via host->error).
    int (*translate)(const void* msrt, uint32_t func_index, int is_entry,
                     JmsNativeCode* out);
    void (*free_code)(JmsNativeCode* code);
    // Executes one function / one linked program. Returns ctx->result on
    // success, 0 on failure with host->error already called.
    int64_t (*execute)(const JmsNativeCode* fn, void* ctx, void* frame_base);
    int64_t (*execute_program)(const JmsNativeCode* const* funcs, uint32_t count,
                               uint32_t entry_index, void* ctx,
                               void* frame_base, uint32_t frame_stride);
    // Byte-level encoder conformance check (backend-local, no host machine).
    int (*selftest)(void);
};

#ifdef JMS_BACKEND_DSO
#  ifdef _WIN32
#    define JMS_BACKEND_EXPORT __declspec(dllexport)
#  else
#    define JMS_BACKEND_EXPORT __attribute__((visibility("default")))
#  endif
#else
#  define JMS_BACKEND_EXPORT
#endif

// Dynamic plugin entry point, exported `extern "C"` from every backend DSO.
// Returns nullptr if (abi_version, ir_protocol_version) does not match the
// plugin's compiled-in versions.
typedef const JmsBackendVTable* (*JmsBackendEntryFn)(uint32_t abi_version,
                                                     uint32_t ir_protocol_version);

} // namespace jms

// Registration entry point used by static backend libraries and by the
// dynamic loader after `jms_backend_entry` succeeds. C linkage by design.
extern "C" void jms_backend_register_v1(const jms::JmsBackendVTable* vt);
