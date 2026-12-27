#pragma once
// JMS minimal architecture - shared core definitions.
// Binary layout follows "JMS Technical Whitepaper v1.1" section 2.1 / Appendix B.
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <array>
#include <string>
#include <vector>
#include <utility>
#include <stdexcept>

namespace jms {

// ---------------------------------------------------------------------------
// File format constants
// ---------------------------------------------------------------------------
constexpr uint32_t MSRT_VERSION       = 6;   // 6: export directory + data section; MDLL magic
// Frozen IR / image protocol shared by the compiler (jdk), the JER core, and
// every JER backend plugin. A compiler may only emit an image whose version
// matches this constant, and a backend plugin refuses any image whose
// JMS_IR_PROTOCOL_VERSION differs. Versioned independently of the backend
// ABI (jer/backend_api.h): IR changes bump this, emitter changes bump the
// backend's translator revision.
constexpr uint32_t JMS_IR_PROTOCOL_VERSION = MSRT_VERSION;
constexpr uint32_t MSRT_HEADER_SIZE  = 40;
constexpr uint32_t FLAG_PLATFORM_FP  = 0x1;  // optional 16B platform fingerprint
constexpr uint32_t FLAG_DEBUG        = 0x2;  // optional debug symbols
constexpr uint32_t FLAG_CHANGE_TABLE = 0x4;  // implementation extension, see README
constexpr uint32_t FLAG_FFI_TABLE      = 0x8;   // FFI sym/field decls, appended after ChangeDeclTable
constexpr uint32_t FLAG_STRUCT_TABLE   = 0x10;  // by-value struct layouts, appended after FfiDeclTable
constexpr uint32_t FLAG_CALLBACK_TABLE = 0x20;  // reverse-bridge callback signatures
constexpr uint32_t FLAG_HOOK_TABLE     = 0x40;  // @edit/@add pre-start patches
constexpr uint32_t FLAG_SIG_TABLE      = 0x80;  // signatures + export flags + holes
constexpr uint32_t FLAG_MODULE_TABLE   = 0x100; // mdll module descriptor (v5)
constexpr uint32_t FLAG_IMPORT_TABLE   = 0x200; // unresolved symbols (v5)
constexpr uint32_t FLAG_EXPORT_TABLE   = 0x400; // explicit export directory (v6)
constexpr uint32_t FLAG_DATA_SECTION   = 0x800; // read-only data bytes (v6)
constexpr uint32_t FLAG_CHANGE_SETS    = 0x1000; // $load/$unload slot writes
constexpr uint32_t FLAG_RUNTIME_SLOTS  = 0x2000; // writable dispatch slots
constexpr uint32_t FLAG_META_INIT      = 0x4000; // load-time label hook call
constexpr uint32_t FLAG_FEATURE_TABLE  = 0x8000; // features the image REQUIRES
constexpr uint32_t FLAG_CLASS_LAYOUT   = 0x10000; // 4-byte class layout fingerprint
// 0x20000: an ORIGIN table. Every instruction may name the package entry it
// came from (`$Core::mpit::alloc`, `hello::main`), so a runtime fault reports
// "IR + package name" instead of a bare offset into the image.
constexpr uint32_t FLAG_ORIGIN_TABLE   = 0x20000;
constexpr uint32_t FLAG_ENV_UTF8       = 0x40000; // entry requires UTF-8 runtime support
constexpr uint8_t  HASH_FIELD_OFFSET = 0x20;
constexpr uint8_t  HASH_FIELD_SIZE   = 0x08;

// ---------------------------------------------------------------------------
// Feature gates
// ---------------------------------------------------------------------------
// Every advanced subsystem can be switched off at build time:
//
//   jms build a.jms a.msrt --no-gc --no-try        (compiler side)
//   g++ -DJMS_NO_GC ... jer/runtime.cpp            (runtime side)
//
// The compiler rejects any use of a disabled feature, and the image records
// only the features it actually NEEDS — so a minimal runtime can refuse an
// image honestly instead of failing at the first missing opcode.
enum FeatureBits : uint32_t {
    FEAT_GC  = 1u << 0,     // $Core::GC cold demotion
    FEAT_TRY = 1u << 1,     // try / catch / again / break
    FEAT_CIT = 1u << 2,     // `type` descriptors + `new t(...)`
    FEAT_GEN = 1u << 3,     // @templete + monomorphisation
    FEAT_FS  = 1u << 4,     // $Core::FS file layer
    FEAT_FFI = 1u << 5,     // #extern / FFI bridge
    FEAT_ALL = 0x3Fu,
};

struct FeatureName { uint32_t bit; const char* name; const char* what; };
inline constexpr FeatureName kFeatureTable[] = {
    {FEAT_GC,  "gc",  "$Core::GC (cold demotion to flash)"},
    {FEAT_TRY, "try", "try / catch / again / break"},
    {FEAT_CIT, "cit", "type descriptors and new t(...)"},
    {FEAT_GEN, "gen", "@templete and monomorphisation"},
    {FEAT_FS,  "fs",  "$Core::FS file layer"},
    {FEAT_FFI, "ffi", "#extern / FFI bridge"},
};

inline const char* feature_name(uint32_t bit) {
    for (const auto& f : kFeatureTable)
        if (f.bit == bit) return f.name;
    return "?";
}
inline uint32_t feature_bit(const std::string& name) {
    for (const auto& f : kFeatureTable)
        if (name == f.name) return f.bit;
    return 0;
}
// "gc,try" — stable order, so images and diagnostics are comparable.
inline std::string feature_list(uint32_t mask) {
    std::string out;
    for (const auto& f : kFeatureTable) {
        if (!(mask & f.bit)) continue;
        if (!out.empty()) out += ',';
        out += f.name;
    }
    return out;
}
// What THIS runtime was built with. A subsystem compiled out is a feature the
// host simply does not have; the loader rejects images that require it.
inline constexpr uint32_t host_features() {
    uint32_t m = 0;
#ifndef JMS_NO_GC
    m |= FEAT_GC;
#endif
#ifndef JMS_NO_TRY
    m |= FEAT_TRY;
#endif
#ifndef JMS_NO_CIT
    m |= FEAT_CIT;
#endif
#ifndef JMS_NO_GEN
    m |= FEAT_GEN;
#endif
#ifndef JMS_NO_FS
    m |= FEAT_FS;
#endif
#ifndef JMS_NO_FFI
    m |= FEAT_FFI;
#endif
    return m;
}

// The loader rejects larger struct declarations and FfiRuntime::call uses a
// fixed return buffer of exactly this size. Both sites must stay in sync.
constexpr uint32_t FFI_MAX_STRUCT_SIZE = 256;

// ---------------------------------------------------------------------------
// IR opcode set (whitepaper v1.1 section 2.2)
// ---------------------------------------------------------------------------
enum IROpcode : uint8_t {
    IR_MOV_IMM   = 0x00, IR_MOV_IMM64 = 0x01, IR_MOV_REG = 0x02,
    IR_LOAD      = 0x03, IR_STORE = 0x04, IR_SPILL = 0x05, IR_RELOAD = 0x06,
    // Stack-array lowering (v2 "super-binding"): a local valt whose entire
    // lifetime is proven in-frame at compile time is bound to a contiguous
    // RAM area addressed by a compile-time displacement. These reach the data
    // in ONE indexed load (base register + byte offset) instead of the
    // handle->Block->data chain. src1 = array index id, src2 = byte offset reg
    // (imm<0) or imm = static byte offset, dst = value (LOAD) / value (STORE).
    IR_STACK_LOAD = 0xB7, IR_STACK_STORE = 0xB8,
    // Branchless dense dispatch: when every arm of a switch adds a constant
    // to the SAME accumulator, fold the whole chain into `dst += table[src1]`.
    // src1 = index slot, imm = byte offset of an int64 table in the data
    // section (count, then count int64 deltas). One indexed load, no branch.
    IR_TABLE_ADD = 0xBA,
    // Function-level metadata emitted as the first instruction of a function
    // that uses stack arrays; imm = total bytes of stack area this function
    // needs. Both engines treat it as a no-op; the runtime scans it to size
    // the shared stack area before translation.
    IR_STACK_AREA = 0xB9,

    IR_ADD = 0x10, IR_SUB = 0x11, IR_MUL = 0x12,
    IR_DIV = 0x13, IR_MOD = 0x14, IR_NEG = 0x15,

    IR_AND = 0x20, IR_OR = 0x21, IR_XOR = 0x22,
    IR_NOT = 0x23, IR_SHL = 0x24, IR_SHR = 0x25,

    IR_CMP = 0x30, IR_TEST = 0x31,

    IR_JUMP         = 0x40, IR_BRANCH_TRUE = 0x41, IR_BRANCH_FALSE = 0x42,
    // flags=1 on IR_CALL/IR_CALL_INDIRECT/IR_DISPATCH: caller expects a 128-bit
    // `full` pair in (dst, dst+1); flags=1 on IR_RET: src1=hi, src2=lo.
    IR_CALL         = 0x43, IR_DISPATCH    = 0x44,
    IR_CALL_INDIRECT = 0x47,        // src1: pool handle holding a function index
    IR_GC           = 0x48,         // src1: handle (or 0), imm: sub-op
    IR_TRY_BEGIN    = 0x49,         // imm: catch label, src1: code slot
    IR_TRY_END      = 0x4A,         // normal exit of the try body
    IR_RAISE        = 0x4B,         // imm: error code, unwinds to a handler
    IR_AGAIN        = 0x4C,         // roll back allocations, rerun the try body
    IR_TRY_EXIT     = 0x4D,         // leave the catch block (== `break`)
    IR_FS           = 0x4E,         // $Core::FS: imm = sub-op, operands are str handles
    IR_RET          = 0x45, IR_RET_VOID    = 0x46,

    // TABLE_JUMP: a dense integer dispatch. src1 holds the index value
    // (already biased by the lowest case label), imm is an offset into the
    // read-only data section. The table there is:
    //     u32 count | u32 default_target | u32 target[count]
    // where every target is an IR index. This is what turns an 8-way
    // if/else-if chain (8 x ICMP + 8 x JCC) into one bounds check and one
    // indirect jump -- the codegen pass decides when the chain is dense enough.
    IR_TABLE_JUMP         = 0x53,
    IR_SHORT_CIRCUIT_TRUE  = 0x50,
    IR_SHORT_CIRCUIT_FALSE = 0x51,
    IR_SHORT_CIRCUIT_VAR   = 0x52,

    IR_POOL_ALLOC = 0x60, IR_POOL_FREE = 0x61, IR_POOL_EVAL = 0x62,

    IR_LOGIC_PUSH = 0x70, IR_LOGIC_POP = 0x71,
    IR_LOGIC_AND  = 0x72, IR_LOGIC_OR  = 0x73, IR_LOGIC_NOT = 0x74,
    IR_LOGIC_SCOPE_PUSH = 0x75, IR_LOGIC_SCOPE_POP = 0x76,

    // ---- C FFI / intrusive pointer (whitepaper v1.1 chapters 7-10) ----
    // FFI_CALL: args are read from r0..r(argc-1); imm = symbol index.
    // PTR_*: JMS side holds a handle id, never a long-lived raw address.
    IR_FFI_CALL    = 0x80,
    IR_PTR_BIND    = 0x81,
    IR_PTR_FIELD   = 0x82,
    IR_PTR_STORE   = 0x83,
    IR_PTR_QUERY   = 0x84,
    IR_PTR_RELEASE = 0x85,

    // ---- libffi-driven bridge extensions (v2 image, appended opcodes) ----
    // FFI_CLOSURE: dst = trampoline address, src1 = JMS function index,
    //              imm = callback signature index.
    // FFI_BOX*: a by-value struct is represented on the JMS side by a box id;
    //           the bridge resolves it to a real ffi_type buffer at the boundary.
    IR_FFI_CLOSURE  = 0x86,
    IR_FFI_CB_FREE  = 0x87,
    IR_FFI_BOX      = 0x88,
    IR_FFI_BOX_SET  = 0x89,
    IR_FFI_BOX_GET  = 0x8A,
    IR_FFI_BOX_FREE = 0x8B,

    // ---- native floating point + 128-bit fixed point (appended, stable) ----
    // FADD/FSUB/FMUL/FDIV: IEEE-754 doubles held as bit patterns in int64
    // registers, dst = op(src1, src2). No new register file is introduced.
    IR_FADD = 0x8C, IR_FSUB = 0x8D, IR_FMUL = 0x8E, IR_FDIV = 0x8F,
    // FULL_*: Q64.64 fixed point occupying a register PAIR. dst = integer
    // part, dst+1 = fractional part (unsigned, unit 2^-64). src1/src2 name
    // the first register of each operand pair.
    IR_FULL_ADD    = 0x90, IR_FULL_SUB = 0x91,
    IR_FULL_MUL    = 0x92, IR_FULL_DIV = 0x93,
    IR_FULL_CMP    = 0x94,          // dst = -1/0/1 comparing two full pairs
    IR_FULL_FROM_F64 = 0x95,        // dst,dst+1 = convert(src1 bits)
    IR_FULL_TO_F64   = 0x96,        // dst = convert(src1,src1+1) -> f64 bits
    IR_FCMP          = 0x97,        // dst = bool compare of f64 src1/src2;
                                    // flags: 0== 1!= 2< 3<= 4> 5>=
    // String interpolation support. STR_FMT appends the decimal text of a
    // scalar into a pool-backed byte block: dst=handle, src1=value, imm=offset
    // (or -1 to append at the block's current length tracked in flags).
    IR_STR_FMT       = 0x98,
    IR_STR_APPEND    = 0x99,        // concatenate src1/src2 handles -> dst

    // ---- single precision (binary32) + negation (appended, stable) ----
    // Same register discipline as the f64 opcodes: the IEEE-754 bit pattern
    // lives in the low 32 bits of an int64 slot and is zero-extended, which is
    // exactly what the FFI bridge expects for FFI_F32.
    IR_F32_ADD = 0x9A, IR_F32_SUB = 0x9B,
    IR_F32_MUL = 0x9C, IR_F32_DIV = 0x9D,
    IR_F32_CMP = 0x9E,              // dst = bool compare; flags 0..5 as FCMP
    IR_F32_FROM_F64 = 0x9F,         // dst = (float)src1, binary32 bits
    IR_F32_TO_F64   = 0xA0,         // dst = (double)src1, binary64 bits
    IR_FNEG         = 0xA1,         // flags: 0 = f64, 1 = f32 (sign-bit flip)
    IR_FULL_NEG     = 0xA2,         // dst,dst+1 = -(src1,src1+1)

    // ---- explicit numeric conversions (appended, stable) ----
    // The language has no cast syntax, so these back the to_int / to_f64 /
    // to_f32 / to_full builtins. int <-> float stays explicit on purpose.
    IR_I2F64    = 0xA3,             // dst = (double)src1 (exact to 2^53)
    IR_F64_TO_I = 0xA4,             // dst = (int64)src1, truncate toward zero
    IR_I2FULL   = 0xA5,             // dst,dst+1 = Q64.64(src1), fraction 0

    IR_FULL_TO_I = 0xA6,            // dst = trunc(src1,src1+1) toward zero

    // Integer relation producing a BOOL directly (flags 0..5 as FCMP). The
    // front end used to derive booleans from IR_CMP (three-way) with a second
    // CMP plus AND/XOR -- four IR instructions and two service calls per `if`.
    IR_ICMP = 0xA7,                 // dst = (src1 REL src2); flags select REL

    // Write src1 to stdout. flags bits 0..2 select the value kind (int, bool,
    // f32, f64, full, string); bit 3 appends a newline. Output is an effect,
    // so this is a service instruction on every backend.
    IR_PRINT = 0xA9,

    // dst = number of bytes in the NUL-terminated string at src1.
    IR_STRLEN = 0xAA,

    // dst = sign of the byte-wise comparison of two strings (-1 / 0 / +1),
    // same ordering as memcmp over the NUL-terminated bytes.
    // dst = a fresh pool block copied from the read-only data section at
    // src1 (length imm, NUL included). String literals live in DATA, not in
    // instruction immediate fields.
    // `$load` / `$unload`: imm indexes `Program.change_sets`. Dispatching
    // itself reuses IR_DISPATCH, which already reads the writable slot.
    IR_CHANGE_SET = 0xB2,

    // dst = element count of a pool block (bytes / 8). `len` is the *string*
    // length (scan for NUL); `alen` is the array length. They differ because an
    // int array has no terminator, and that is what makes iteration possible
    // over a block whose length is only known at run time.
    IR_ALEN = 0xB3,

    // ---- reclamation and error introspection (appended, stable) ----
    // FREE: `free(h)` releases a pool block. Memory v2 always said reclamation
    // is the caller's job, but the language had no way to do it.
    IR_FREE = 0xB4,                 // src1 = handle; no result
    // ERR_KIND: `err_kind(e)` -> the kind of the error behind `e`.
    // dst = ErrKind; 0 when `e` is a user code (positive).
    IR_ERR_KIND = 0xB5,
    // LOAD_BYTE: `str s[i]` reads ONE byte (0..255) at offset i. The 8-byte
    // window of IR_LOAD would read past the NUL-padded end and trip the bounds
    // check, so byte access gets its own instruction. src1 = handle, imm or
    // src2 = byte offset; flags = expected HandleType (0 = legacy).
    IR_LOAD_BYTE = 0xB6,
    // Pointer / typed-address operations (C-style &x / *p). Pointers are
    // encoded int64 pseudo-addresses so the handle sandbox stays intact:
    //   0x1000_0000_0000_0000 | (stack_id << 32) | byte_disp   (stack slot)
    //   0x2000_0000_0000_0000 | (pool_index << 16) | slot_idx  (pool slot)
    // `tab_valt*` holds a pool handle directly; '*' reads slot 0 of it.
    IR_ADDR_OF    = 0xC0,       // dst = address of stack slot: src1=stack_id, imm=disp
    IR_POOL_ADDR  = 0xC1,       // dst = address of pool slot: src1=handle, imm>=0 or src2 (imm=-1)
    IR_ADDR_LOAD  = 0xC2,       // dst = 64-bit value at address src1; flags=expected HandleType
    IR_ADDR_STORE = 0xC3,       // dst = value, src1 = address; flags=expected HandleType
    IR_STORE_BYTE = 0xC4,       // dst = byte value, src1 = str handle, imm>=0 or src2 (imm=-1)
    // IR_ENV: startup environment object and `$Core::env::*` builtins.
    // imm selects the operation:
    //   0 INIT      flags = allow_io | (utf8 << 1); allocate default env block
    //   1 ALLOW_IO  dst = 0/1
    //   2 ENCODING  dst = str handle ("UTF-8")
    //   3 GET       src1 = str key, dst = int64 value (0 when absent)
    //   4 SET       src1 = str key, src2 = int64 value
    //   5 HAS       src1 = str key, dst = 0/1
    //   6 ADOPT     src1 = valt handle returned by converter; becomes env_handle_
    IR_ENV        = 0xC5,

    IR_STR_LIT = 0xB0,

    IR_STR_CMP = 0xAB,

    // dst = one value read from stdin. flags: 0 int, 1 bool, 2 f32, 3 f64,
    // 4 string (a fresh pool block). `cin >> x` and `int x << cin` both land
    // here; input is a service instruction on every backend.
    IR_READ = 0xAC,

    // dst = a fresh pool block holding src1 followed by src2 (string concat).
    IR_STR_CONCAT = 0xAD,

    // dst = argc, or dst = argv[src1] as a fresh string block. Arguments come
    // from the runner (`jms run <img> -- a b`), never from the image.
    IR_ARGC = 0xAE,
    IR_ARGV = 0xAF,

    IR_NOP = 0xFF,
};

// ---------------------------------------------------------------------------
// FFI value types and pointer query kinds (whitepaper 10.3 / 7.3 / 8.4)
// ---------------------------------------------------------------------------
// Type codes are stable: 0..4 keep their v1 meaning so older .msrt images
// remain decodable. Everything from 5 up is a libffi-driven extension.
enum FfiType : uint8_t {
    FFI_VOID   = 0,
    FFI_I32    = 1, FFI_I64  = 2, FFI_PTR = 3, FFI_F64 = 4,
    FFI_I8     = 5, FFI_U8   = 6,
    FFI_I16    = 7, FFI_U16  = 8,
    FFI_U32    = 9, FFI_U64  = 10,
    FFI_F32    = 11,
    FFI_STRUCT = 12,
    // 7.3: an opaque handle ID. The bridge passes the INTEGER ID across the
    // ABI instead of resolving it to an address, so a foreign function can
    // retain it indefinitely and pool migration only updates the handle table.
    FFI_HANDLE = 13,
};
constexpr uint8_t FFI_TYPE_MAX  = FFI_HANDLE;
constexpr uint8_t FFI_MAX_ARGS  = 16;   // libffi handles arbitrary arity; 16 = register file
enum PtrQuery : uint8_t {
    PTR_Q_OBJECT = 0,   // object base address recovered from a member address
    PTR_Q_TYPE   = 1,   // side-table type id
    PTR_Q_ACCESS = 2,   // side-table access count
    PTR_Q_REFS   = 3,   // handle-table reference count
    PTR_Q_BRIDGE = 4,   // bridge id that owns this external object
};

// ---------------------------------------------------------------------------
// Virtual register encoding: high nibble = class (hint only), low nibble = slot.
// Whitepaper v1.1 section 3.4: the slot is platform independent; a native
// translator would map it through PlatformDesc::phys_of_slot. The interpreter
// uses the slot directly as an index into the register file.
// ---------------------------------------------------------------------------
enum RegClass : uint8_t {
    // Only two classes exist. The old REG_GPU / REG_CALLBACK values were never
    // emitted and never consulted -- `reg_index` masks the class away, and
    // `map_register` cares about REG_LOGIC alone -- so they are gone rather
    // than sitting in the enum as decoration.
    REG_LOGIC = 0, REG_ARITH = 2,
    REG_BRANCH = 4, REG_MEMORY = 5, REG_NETWORK = 6,
};
inline constexpr uint8_t reg_code(uint8_t cls, uint8_t idx) {
    return static_cast<uint8_t>((cls << 4) | (idx & 0x0F));
}
inline constexpr uint8_t reg_class(uint8_t r) { return static_cast<uint8_t>(r >> 4); }
inline constexpr uint8_t reg_index(uint8_t r) { return static_cast<uint8_t>(r & 0x0F); }
constexpr uint8_t SLOT_COUNT = 16;

// ---------------------------------------------------------------------------
// Handle encoding (2026-12-12): a 64-bit handle is
//
//     [ type_slot : 8 ][ class_slot : 8 ][ index : 48 ]
//
// The low 48 bits are the 1-based pool block index (0 = null). The two tag
// bytes say WHAT the block is, so the runtime can reject a mistyped handle at
// the point of use instead of reading it as bytes. `type_slot` is one of
// HandleType; `class_slot` is the class id from the bundle (0 for builtins).
// ---------------------------------------------------------------------------
enum HandleType : uint8_t {
    HT_NONE   = 0,
    HT_INT    = 1,     // int64 slot array (mpit)
    HT_STR    = 2,     // NUL-terminated bytes
    HT_OBJ    = 3,     // class instance; class_slot names the class
    HT_BOX    = 4,     // 16-byte `full` box
    HT_ENV    = 5,     // closure environment block
    HT_DATA   = 6,     // string literal copied from the data section
    HT_RAW    = 255,   // untagged legacy handle (image v6 and older)
};

constexpr uint64_t HANDLE_INDEX_MASK = 0x0000FFFFFFFFFFFFull;
constexpr int      HANDLE_TYPE_SHIFT = 48;
constexpr int      HANDLE_CLASS_SHIFT = 56;

inline constexpr uint64_t handle_index(uint64_t h) { return h & HANDLE_INDEX_MASK; }
inline constexpr uint8_t  handle_type(uint64_t h)  {
    return static_cast<uint8_t>((h >> HANDLE_TYPE_SHIFT) & 0xFF);
}
inline constexpr uint8_t  handle_class(uint64_t h) {
    return static_cast<uint8_t>((h >> HANDLE_CLASS_SHIFT) & 0xFF);
}
inline constexpr uint64_t make_handle(uint8_t type, uint8_t cls, uint64_t index) {
    return (static_cast<uint64_t>(cls) << HANDLE_CLASS_SHIFT) |
           (static_cast<uint64_t>(type) << HANDLE_TYPE_SHIFT) | index;
}
inline const char* handle_type_name(uint8_t t) {
    switch (t) {
        case HT_INT:  return "int-array";
        case HT_STR:  return "string";
        case HT_OBJ:  return "object";
        case HT_BOX:  return "full-box";
        case HT_ENV:  return "closure-env";
        case HT_DATA: return "string-literal";
        case HT_RAW:  return "raw";
        default:      return "?";
    }
}

// Whitepaper 2.7: the public register budget C is the lower bound of usable
// GPRs across all supported backends. The compiler allocates at most C
// simultaneously live values and emits explicit SPILL/RELOAD for the rest;
// the loader only maps slots <= C through PlatformDesc::phys_of_slot.
constexpr uint8_t PUBLIC_REG_BUDGET = 8;

// ---------------------------------------------------------------------------
// Placeholders
// ---------------------------------------------------------------------------
enum PlaceholderKind : uint8_t {
    PH_OFFSET = 0, PH_FUNC = 1, PH_IMM = 2, PH_TYPE = 3,
    PH_TAG = 4, PH_ABI = 5, PH_POOL_API = 6, PH_SLOT = 7,
};
enum ResolveStage : uint8_t {
    RS_LOAD = 0, RS_FIRST_CALL = 1, RS_RUNTIME = 2,
};

// ---------------------------------------------------------------------------
// On-disk POD structures (little endian, no padding)
// ---------------------------------------------------------------------------
#pragma pack(push, 1)
struct MsrtHeader {
    char     magic[4];          // "MSRT"
    uint32_t version;           // 2
    uint32_t header_size;       // 40
    uint32_t entry_index;
    uint32_t func_count;
    uint32_t abi_count;
    uint32_t placeholder_count;
    uint32_t flags;
    uint64_t content_hash;      // FNV-1a over the whole file except this field
};
struct MsrtFunctionRecord {     // fixed part; followed by name + IRInst[] + Scope[]
    uint32_t name_len;
    uint32_t inst_count;
    uint32_t reg_count;
    uint32_t scope_count;
    uint32_t spill_count;
};
struct Scope {
    uint32_t start_inst;
    uint32_t end_inst;
};
struct IRInst {
    uint8_t  opcode;
    uint8_t  dst;
    uint8_t  src1;
    uint8_t  src2;
    uint8_t  flags;
    uint8_t  reserved[3];
    int64_t  imm;
};
struct MsrtPlaceholderRecord {  // fixed part; followed by data[data_size]
    uint32_t offset;            // absolute byte offset into the file
    uint8_t  kind;
    uint8_t  data_size;
    uint8_t  resolve_stage;
    uint8_t  reserved;
};
struct ChangeDecl {             // implementation extension (FLAG_CHANGE_TABLE)
    uint32_t owner_func;
    uint32_t dispatch_index;
    uint32_t impl_func;
};

// FfiDeclTable (FLAG_FFI_TABLE): both records are followed by variable-length
// name bytes; the symbol record also carries its signature text.
struct MsrtFfiSymRecord {
    uint32_t abi_index;
    uint32_t name_len;
    uint32_t sig_len;
};
struct MsrtFfiFieldRecord {
    uint32_t abi_index;
    uint32_t name_len;
    uint32_t offset;
    uint32_t width;
    uint8_t  type;
    uint8_t  reserved[3];
};

// Compile-time layout fingerprint of the frozen IR/image protocol. The JER core
// and every backend plugin compile this from the same header, and
// JmsBackendHost::ir_layout_tag carries it across the C ABI handshake. Any
// silent layout drift (IRInst fields/size, header size, on-disk record sizes,
// slot budget) changes this value and makes backend_init() refuse the plugin
// even if the manual version constants were not bumped.
constexpr uint64_t jms_layout_mix(uint64_t h, uint64_t v) {
    return (h ^ v) * 1099511628211ull;
}
constexpr uint64_t jms_ir_layout_tag() {
    uint64_t h = 14695981039346656037ull;
    h = jms_layout_mix(h, JMS_IR_PROTOCOL_VERSION);
    h = jms_layout_mix(h, MSRT_HEADER_SIZE);
    h = jms_layout_mix(h, sizeof(MsrtHeader));
    h = jms_layout_mix(h, sizeof(MsrtFunctionRecord));
    h = jms_layout_mix(h, sizeof(MsrtPlaceholderRecord));
    h = jms_layout_mix(h, sizeof(ChangeDecl));
    h = jms_layout_mix(h, sizeof(IRInst));
    h = jms_layout_mix(h, offsetof(IRInst, imm));
    h = jms_layout_mix(h, sizeof(MsrtFfiSymRecord));
    h = jms_layout_mix(h, sizeof(MsrtFfiFieldRecord));
    h = jms_layout_mix(h, SLOT_COUNT);
    return h;
}
constexpr uint64_t JMS_IR_LAYOUT_TAG = jms_ir_layout_tag();
// FLAG_STRUCT_TABLE: one record per by-value struct, followed by name bytes
// and then field_count field records (each followed by its own name bytes).
struct MsrtFfiStructRecord {
    uint32_t abi_index;
    uint32_t name_len;
    uint32_t field_count;
    uint32_t size;
    uint32_t align;
};
struct MsrtFfiStructFieldRecord {
    uint32_t name_len;
    uint32_t offset;
    uint8_t  type;
    uint8_t  reserved[3];
};
// FLAG_CALLBACK_TABLE: reverse-bridge signatures (no symbol address to resolve).
struct MsrtFfiCallbackRecord {
    uint32_t abi_index;
    uint32_t name_len;
    uint32_t sig_len;
    int32_t  target_func;   // 10.4 load-time thunk binding, -1 = runtime
};
#pragma pack(pop)

static_assert(sizeof(MsrtHeader) == 40, "MsrtHeader must be 40 bytes");
static_assert(sizeof(MsrtFunctionRecord) == 20, "MsrtFunctionRecord must be 20 bytes");
static_assert(sizeof(Scope) == 8, "Scope must be 8 bytes");
static_assert(sizeof(IRInst) == 16, "IRInst must be 16 bytes");
static_assert(sizeof(MsrtPlaceholderRecord) == 8, "Placeholder record must be 8 bytes");
static_assert(sizeof(ChangeDecl) == 12, "ChangeDecl must be 12 bytes");
static_assert(sizeof(MsrtFfiSymRecord) == 12, "FfiSymRecord must be 12 bytes");
static_assert(sizeof(MsrtFfiFieldRecord) == 20, "FfiFieldRecord must be 20 bytes");
static_assert(sizeof(MsrtFfiStructRecord) == 20, "FfiStructRecord must be 20 bytes");
static_assert(sizeof(MsrtFfiStructFieldRecord) == 12, "FfiStructFieldRecord must be 12 bytes");
static_assert(sizeof(MsrtFfiCallbackRecord) == 16, "FfiCallbackRecord must be 16 bytes");

// ---------------------------------------------------------------------------
// In-memory program model, shared by the assembler (JDK) and loader (JER)
// ---------------------------------------------------------------------------
struct Placeholder {
    uint32_t func_index;   // owning function (needed to compute the file offset)
    uint32_t inst_index;   // which instruction's imm field is patched
    uint8_t  kind;
    uint8_t  stage;
    int64_t  value;        // resolved value supplied at load time
};
struct AbiDecl {
    std::string abi_name;
    std::string lib_name;
};
struct Function {
    std::string       name;
    std::vector<IRInst> insts;
    std::vector<Scope>  scopes;
    uint32_t reg_count   = PUBLIC_REG_BUDGET;   // 2.7: C resident slots
    uint32_t spill_count = 0;
};
// A writable dispatch slot and its default implementation. `$load` rewrites
// the slot; without one, `run_change()` must still find a valid target.
struct RuntimeSlotSpec {
    uint32_t owner_func = 0;
    uint32_t dispatch_index = 0;
    uint32_t default_impl = 0;
};

// One `$load(Root, "tag")` / `$unload`: sets a writable change slot.
struct ChangeSetSpec {
    uint32_t owner = 0;      // function index of the root's dispatcher
    uint32_t di    = 0;      // slot index
    uint32_t impl  = 0;      // implementation to install
    // The "no implementation" fallback is installed at load time; `$load` is a
    // statement and applies when execution reaches it.
    bool     at_load = false;
    // 0 = write the slot ($load), 1 = clear it ($unload), 2 = register on the
    // extension chain (@Lchange). The chain is what dynamic libraries use: it
    // never touches the frozen main table and can be dropped per library.
    uint8_t  kind = 0;
};

struct ChangeSpec {
    uint32_t owner_func;
    uint32_t dispatch_index;
    uint32_t impl_func;
};
// FFI declarations are compile-time facts and travel inside the read-only image.
// Symbol *addresses* are platform facts and are resolved at load time, never
// written into the IR (INV-2).
struct FfiSymDecl {
    uint32_t    abi_index = 0;
    std::string name;
    std::string signature;      // e.g. "i64(ptr,i32)"
};
struct FfiFieldDecl {
    uint32_t    abi_index = 0;
    std::string name;
    uint32_t    offset = 0;
    uint32_t    width  = 0;
    uint8_t     type   = FFI_I64;
};
struct FfiStructField {
    std::string name;
    uint32_t    offset = 0;
    uint8_t     type  = FFI_I64;
};
struct FfiStructDecl {
    uint32_t    abi_index = 0;
    std::string name;
    uint32_t    size  = 0;
    uint32_t    align = 1;
    std::vector<FfiStructField> fields;
};
struct FfiCallbackDecl {
    uint32_t    abi_index = 0;
    std::string name;
    std::string signature;
    // 10.4: >= 0 means the reverse thunk is prepared ONCE at load time and
    // bound to this JMS function; -1 keeps the legacy runtime-created form.
    int32_t     target_func = -1;
};
// mdll module descriptor: what this library is and what it needs. Empty
// `platform` means portable, which is the whole point of shipping IR.
struct ModuleDecl {
    std::string name;
    uint32_t    version_major = 0;
    uint32_t    version_minor = 1;
    uint32_t    requires_jms = MSRT_VERSION;
    std::string platform;              // "" = any host
    std::vector<std::string> deps;     // other modules this one needs
    // Feature bits this image actually USES (FLAG_FEATURE_TABLE). The loader
    // refuses an image whose required features the host was built without.
    uint32_t    features = 0;
};

// Where an instruction came from: the qualified name the programmer wrote
// (a `$Core::*` entry or a user function) plus its source line. The compiler
// emits "IR + package name"; the JER attaches this to a runtime fault.
struct Origin {
    std::string name;
    uint32_t    line = 0;
};

// One field of a described class. `offset` is where it starts, `size` is how
// many bytes it occupies, and `pad_before` is the filler inserted between the
// previous field and this one -- the layout is fields PLUS the holes.
struct ClassFieldDesc {
    std::string name;
    uint8_t     type = 1;          // ClassTypeCode (common/classfile.h)
    std::string type_name;         // the class, when type == CT_OBJ
    uint32_t    offset = 0;
    uint32_t    size = 8;
    uint32_t    pad_before = 0;
};

// A complete type description. This is what a `.cls` file holds and what the
// runtime may load; the IR image keeps its own static offsets for speed.
struct ClassDesc {
    std::string name;
    uint32_t    id = 0;            // stable index inside a bundle
    uint32_t    size = 0;          // total bytes, INCLUDING tail padding
    uint32_t    align = 8;
    uint16_t    flags = 0;         // ClassFlags
    std::vector<ClassFieldDesc> fields;
    uint32_t    tail_pad = 0;
    // JCLS v2 extension: sp_logic attributes carried by this class so a
    // library's consumer can compile against them. Empty => written as v1,
    // which older loaders read unchanged.
    std::vector<std::pair<std::string, std::string>> sp_logics;
    // JCLS v3: method signatures (name -> "ret(param,...)") for external tools.
    std::vector<std::pair<std::string, std::string>> methods;
};

// A symbol this module calls but does not define. `virtual_index` is the
// placeholder written into IR_CALL; a linker rewrites it to the real index.
struct ImportDecl {
    std::string          name;
    std::string          sig;          // canonical "ret(int,str)" text
    uint8_t              ret = 0;
    std::vector<uint8_t> params;
    uint32_t             virtual_index = 0;
};

// Per-function signature. A module is linkable only if every callable symbol
// carries one, so an export table is just the subset with `kExported`.
// `kHoles` marks a template body: its parameter types are symbolic (`Param`),
// and the body's IR is NOT in this image -- a linker must instantiate it.
// Type codes in the image are the JType ordinal (see jdk/jms_lang.h). The
// runtime must not include the compiler's AST header, so the names live here.
inline const char* type_code_name(uint8_t code) {
    switch (code) {
        case 0:  return "int";
        case 1:  return "bool";
        case 2:  return "void";
        case 3:  return "error";
        case 4:  return "f64";
        case 5:  return "f32";
        case 6:  return "full";
        case 7:  return "mpit";
        case 8:  return "str";
        case 9:  return "T";
        case 10: return "object";
        default: return "?";
    }
}

struct SigDecl {
    enum : uint8_t { kExported = 0x1, kEntry = 0x2, kHoles = 0x4 };
    std::string         name;
    uint32_t            index = 0xFFFFFFFFu;  // function index; holes have none
    uint8_t             ret = 0;          // JType code
    std::vector<uint8_t> params;          // type codes; Param(10) = hole
    std::vector<std::string> param_names; // only meaningful when kHoles
    uint8_t             flags = 0;
};

// Signature-only read of an image: what `$import` needs from a module without
// pulling the whole loader (and its JER runtime) into the compiler.
std::vector<SigDecl> read_image_signatures(const std::string& path);

// `@logic` binding: operator + type -> implementing function.
struct LogicDecl {
    std::string    op;        // "+", ">", "==" ...
    uint8_t        type = 0;  // JType code the binding is for
    std::string    func;      // function that implements it
    std::string    owner;     // owning module/template, empty for a plain lib
};

// A pre-start patch (`@edit` shadows, `@add` attaches). Conditions are stored
// as "ifdef:sym" / "if:sym>=7" joined by ",", evaluated by JER at startup.
struct HookDecl {
    uint8_t     is_edit = 1;
    std::string object;      // $Core::SystemMainWindow
    std::string member;      // init_program (may be empty for @add)
    std::string cond;        // empty = unconditional
};

// One monomorphised template method. Recorded so a module (mdll) can hand its
// already-instantiated bodies to a later link step and only instantiate the NEW
// bindings -- the compiler does part of the work, the link the rest.
struct TemplateInstance {
    std::string name;      // mangled function, e.g. "twice$int"
    std::string tmpl;      // owning @templete class
    std::string method;    // original method name
    std::string binding;   // "T=int" (comma separated when there are several)
};

struct Program {
    uint32_t entry_index = 0;
    std::vector<Function>         functions;
    std::vector<Placeholder>      placeholders;
    std::vector<AbiDecl>          abis;
    std::vector<ChangeSpec>       changes;
    std::vector<ChangeSetSpec>    change_sets;   // $load / $unload
    std::vector<RuntimeSlotSpec>  runtime_slots; // writable dispatch slots
    // A library-declared label hands each marked class to a handler. The
    // compiler folds that into one image function and the loader calls it once.
    uint32_t                      meta_init = 0xFFFFFFFF;
    std::vector<FfiSymDecl>       ffi_syms;
    std::vector<FfiFieldDecl>     ffi_fields;
    std::vector<FfiStructDecl>    ffi_structs;
    std::vector<FfiCallbackDecl>  ffi_callbacks;
    // Not serialised: this is the link-time resume point (see mdll below).
    std::vector<TemplateInstance> template_instances;
    std::vector<HookDecl>         hooks;      // serialised into the image
    std::vector<SigDecl>          sigs;       // v4
    std::vector<LogicDecl>        logic;      // v4
    ModuleDecl                    module;     // v5
    // Instruction origins (see Origin / FLAG_ORIGIN_TABLE). Index 0 is
    // reserved for "no origin", so an instruction's u16 id is 0 when unknown.
    std::vector<Origin>            origins;
    // Complete type descriptions, one per emitted class. Not part of the IR
    // image: they are written as `.cls` files next to it (docs/BUNDLE.md).
    std::vector<ClassDesc>        classes;
    // A .mdll is a library (no runnable entry, must export something); a .msrt
    // is a program. Same container, different magic and contract.
    bool                          is_library = false;
    // Read-only data section: string literal bytes, constant pools. Referenced
    // by offset, never by absolute address, so the image stays relocatable.
    std::vector<uint8_t>          data;
    std::vector<ImportDecl>       imports;    // v5
    // Entry declared UTF-8 runtime support (~> [..., "UTF-8", ...]);
    // written as FLAG_ENV_UTF8 in the image header, never as a new table.
    bool                          env_utf8 = false;
    // Build-time platform binding (E6): 16-byte PlatformDesc fingerprint.
    std::array<uint8_t, 16>       platform_fp{};
    bool                          has_platform_fp = false;
};

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
// What kind of failure this is. `catch (e)` only sees the CODE (a single
// negative number for every system fault, per the 2026-12-12 decision), so the
// KIND is the part that carries the detail; `err_kind(e)` reads it back.
enum ErrKind : int64_t {
    EK_NONE = 0,
    EK_RANGE,      // index / offset outside the object
    EK_HANDLE,     // invalid, freed, or mistyped pool handle
    EK_ARITH,      // division by zero, integer overflow
    EK_POOL,       // allocation failed (block store exhausted)
    EK_STEP,       // instruction budget exhausted
    EK_TYPE,       // runtime type mismatch (wrong handle kind)
    EK_STRING,     // string layer: bad literal, bad byte range
    EK_FFI,        // foreign call / bridge failure
    EK_CHANGE,     // dispatch slot / change table
    EK_IO,         // file layer
    EK_INTERNAL,   // an invariant the engine itself relies on
};
inline const char* err_kind_name(int64_t k) {
    switch (k) {
        case EK_RANGE:    return "range";
        case EK_HANDLE:   return "handle";
        case EK_ARITH:    return "arith";
        case EK_POOL:     return "pool";
        case EK_STEP:     return "step";
        case EK_TYPE:     return "type";
        case EK_STRING:   return "string";
        case EK_FFI:      return "ffi";
        case EK_CHANGE:   return "change";
        case EK_IO:       return "io";
        case EK_INTERNAL: return "internal";
        default:          return "none";
    }
}

// The system-wide error code. Every system fault reports -1; user `fail(code)`
// keeps the positive range for itself, so a catch block can tell "my own
// failure" from "the engine's" and then ask err_kind(e) for the detail.
constexpr int64_t ERR_SYSTEM = -1;
constexpr int64_t ERR_USER_MIN = 1;
constexpr int64_t ERR_USER_MAX = 0x0FFF;

struct JmsError : std::runtime_error {
    // `code` is what a `catch (e)` block sees. `fatal` means the language
    // cannot recover: the handler loop is bypassed and JER terminates.
    int64_t code = ERR_SYSTEM;
    int64_t kind = EK_INTERNAL;
    bool    fatal = false;
    explicit JmsError(const std::string& m, int64_t c = ERR_SYSTEM,
                      bool f = false, int64_t k = EK_INTERNAL)
        : std::runtime_error(m), code(c), kind(k), fatal(f) {}
};

// ---------------------------------------------------------------------------
// FFI signature: "ret(p0,p1,...)" shared by the assembler (validation) and the
// loader (marshalling). Scalars map 1:1 to libffi ffi_type globals; `$Name`
// refers to a .struct declaration and is resolved to an ffi_type at load time.
// All JMS values are int64_t bit patterns (floats carry IEEE-754 bits).
// ---------------------------------------------------------------------------
struct FfiTypeRef {
    uint8_t     type = FFI_VOID;
    std::string struct_name;      // meaningful when type == FFI_STRUCT
};
struct FfiSignature {
    FfiTypeRef ret;
    FfiTypeRef params[FFI_MAX_ARGS];
    uint8_t    argc = 0;
    bool       variadic = false;   // trailing `...`; fixed part is params[0..argc)
};

inline const char* ffi_type_name(uint8_t t) {
    switch (t) {
        case FFI_VOID:   return "void";
        case FFI_I32:    return "i32";
        case FFI_I64:    return "i64";
        case FFI_PTR:    return "ptr";
        case FFI_F64:    return "f64";
        case FFI_I8:     return "i8";
        case FFI_U8:     return "u8";
        case FFI_I16:    return "i16";
        case FFI_U16:    return "u16";
        case FFI_U32:    return "u32";
        case FFI_U64:    return "u64";
        case FFI_F32:    return "f32";
        case FFI_STRUCT: return "struct";
        case FFI_HANDLE: return "handle";
        default:         return "?";
    }
}

inline uint32_t ffi_type_size(uint8_t t) {
    switch (t) {
        case FFI_I8: case FFI_U8:   return 1;
        case FFI_I16: case FFI_U16: return 2;
        case FFI_I32: case FFI_U32: case FFI_F32: return 4;
        case FFI_I64: case FFI_U64: case FFI_F64: case FFI_PTR:
        case FFI_HANDLE: return 8;
        default: return 0;
    }
}
inline uint32_t ffi_type_align(uint8_t t) { return ffi_type_size(t); }

inline FfiTypeRef parse_ffi_typeref(const std::string& raw, const std::string& ctx) {
    size_t a = 0, b = raw.size();
    while (a < b && (raw[a] == ' ' || raw[a] == '\t')) ++a;
    while (b > a && (raw[b - 1] == ' ' || raw[b - 1] == '\t')) --b;
    std::string v = raw.substr(a, b - a);
    if (!v.empty() && v[0] == '$') {
        if (v.size() < 2) throw JmsError("empty struct name in " + ctx);
        return FfiTypeRef{ FFI_STRUCT, v.substr(1) };
    }
    for (uint8_t t = FFI_VOID; t <= FFI_TYPE_MAX; ++t) {
        if (t == FFI_STRUCT) continue;   // a struct must be written as $Name
        if (v == ffi_type_name(t)) return FfiTypeRef{ t, "" };
    }
    if (v == ffi_type_name(FFI_STRUCT))
        throw JmsError("bare 'struct' in " + ctx + "; use $Name for a struct type");
    throw JmsError("unknown FFI type '" + v + "' in " + ctx);
}

inline FfiSignature parse_ffi_signature(const std::string& text) {
    auto trim = [](std::string v) {
        size_t a = 0, b = v.size();
        while (a < b && (v[a] == ' ' || v[a] == '\t')) ++a;
        while (b > a && (v[b - 1] == ' ' || v[b - 1] == '\t')) --b;
        return v.substr(a, b - a);
    };
    size_t lp = text.find('('), rp = text.rfind(')');
    if (lp == std::string::npos || rp != text.size() - 1 || rp < lp)
        throw JmsError("malformed FFI signature: " + text);
    FfiSignature sig;
    sig.ret = parse_ffi_typeref(text.substr(0, lp), "signature: " + text);

    std::string inner = text.substr(lp + 1, rp - lp - 1);
    if (!trim(inner).empty()) {
        size_t start = 0;
        for (;;) {
            size_t comma = inner.find(',', start);
            std::string tok = inner.substr(start, comma == std::string::npos
                                           ? std::string::npos : comma - start);
            if (sig.argc >= FFI_MAX_ARGS)
                throw JmsError("FFI signature has more than " +
                               std::to_string(static_cast<int>(FFI_MAX_ARGS)) +
                               " parameters: " + text);
            if (trim(tok) == "...") {
                // 10.3: variadic tail. Only legal as the last parameter.
                if (comma != std::string::npos)
                    throw JmsError("'...' must be the last FFI parameter: " + text);
                sig.variadic = true;
                break;
            }
            if (sig.variadic)
                throw JmsError("FFI parameter after '...': " + text);
            FfiTypeRef r = parse_ffi_typeref(tok, "signature: " + text);
            if (r.type == FFI_VOID) throw JmsError("void cannot be a parameter: " + text);
            sig.params[sig.argc++] = std::move(r);
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
    }
    return sig;
}

inline std::string ffi_typeref_str(const FfiTypeRef& r) {
    return r.type == FFI_STRUCT ? "$" + r.struct_name : ffi_type_name(r.type);
}
inline std::string ffi_signature_str(const FfiSignature& s) {
    std::string out = ffi_typeref_str(s.ret) + "(";
    for (uint8_t i = 0; i < s.argc; ++i) {
        if (i) out += ",";
        out += ffi_typeref_str(s.params[i]);
    }
    if (s.variadic) out += s.argc ? ",..." : "...";
    return out + ")";
}

inline bool is_little_endian() {
    const uint16_t x = 1;
    return *reinterpret_cast<const uint8_t*>(&x) == 1;
}

inline uint64_t hash_msrt(const uint8_t* p, size_t n) {
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < n; ++i) {
        if (i >= HASH_FIELD_OFFSET && i < HASH_FIELD_OFFSET + HASH_FIELD_SIZE) continue;
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

inline const char* opcode_name(uint8_t op) {
    switch (op) {
        case IR_MOV_IMM: return "MOV_IMM";
        case IR_MOV_IMM64: return "MOV_IMM64";
        case IR_MOV_REG: return "MOV_REG";
        case IR_LOAD: return "LOAD";
        case IR_STACK_LOAD: return "STACK_LOAD";
        case IR_STACK_STORE: return "STACK_STORE";
        case IR_STACK_AREA: return "STACK_AREA";
        case IR_LOAD_BYTE: return "LOAD_BYTE";
        case IR_ADDR_OF: return "ADDR_OF";
        case IR_POOL_ADDR: return "POOL_ADDR";
        case IR_ADDR_LOAD: return "ADDR_LOAD";
        case IR_ADDR_STORE: return "ADDR_STORE";
        case IR_STORE_BYTE: return "STORE_BYTE";
        case IR_ENV: return "ENV";
        case IR_FREE: return "FREE";
        case IR_TABLE_JUMP: return "TABLE_JUMP";
        case IR_TABLE_ADD: return "TABLE_ADD";
        case IR_ERR_KIND: return "ERR_KIND";
        case IR_STORE: return "STORE";
        case IR_SPILL: return "SPILL";
        case IR_RELOAD: return "RELOAD";
        case IR_ADD: return "ADD";
        case IR_SUB: return "SUB";
        case IR_MUL: return "MUL";
        case IR_DIV: return "DIV";
        case IR_MOD: return "MOD";
        case IR_NEG: return "NEG";
        case IR_AND: return "AND";
        case IR_OR: return "OR";
        case IR_XOR: return "XOR";
        case IR_NOT: return "NOT";
        case IR_SHL: return "SHL";
        case IR_SHR: return "SHR";
        case IR_CMP: return "CMP";
        case IR_TEST: return "TEST";
        case IR_JUMP: return "JUMP";
        case IR_BRANCH_TRUE: return "BRANCH_TRUE";
        case IR_BRANCH_FALSE: return "BRANCH_FALSE";
        case IR_CALL: return "CALL";
        case IR_CALL_INDIRECT: return "CALL_INDIRECT";
        case IR_GC: return "GC";
        case IR_TRY_BEGIN: return "TRY_BEGIN";
        case IR_TRY_END: return "TRY_END";
        case IR_RAISE: return "RAISE";
        case IR_AGAIN: return "AGAIN";
        case IR_TRY_EXIT: return "TRY_EXIT";
        case IR_FS: return "FS";
        case IR_DISPATCH: return "DISPATCH";
        case IR_RET: return "RET";
        case IR_RET_VOID: return "RET_VOID";
        case IR_SHORT_CIRCUIT_TRUE: return "SC_TRUE";
        case IR_SHORT_CIRCUIT_FALSE: return "SC_FALSE";
        case IR_SHORT_CIRCUIT_VAR: return "SC_VAR";
        case IR_POOL_ALLOC: return "POOL_ALLOC";
        case IR_POOL_FREE: return "POOL_FREE";
        case IR_POOL_EVAL: return "POOL_EVAL";
        case IR_LOGIC_PUSH: return "LOGIC_PUSH";
        case IR_LOGIC_POP: return "LOGIC_POP";
        case IR_LOGIC_AND: return "LOGIC_AND";
        case IR_LOGIC_OR: return "LOGIC_OR";
        case IR_LOGIC_NOT: return "LOGIC_NOT";
        case IR_LOGIC_SCOPE_PUSH: return "LOGIC_SCOPE_PUSH";
        case IR_LOGIC_SCOPE_POP: return "LOGIC_SCOPE_POP";
        case IR_FFI_CALL: return "FFI_CALL";
        case IR_PTR_BIND: return "PTR_BIND";
        case IR_PTR_FIELD: return "PTR_FIELD";
        case IR_PTR_STORE: return "PTR_STORE";
        case IR_PTR_QUERY: return "PTR_QUERY";
        case IR_PTR_RELEASE: return "PTR_RELEASE";
        case IR_FFI_CLOSURE: return "FFI_CLOSURE";
        case IR_FFI_CB_FREE: return "FFI_CB_FREE";
        case IR_FFI_BOX: return "FFI_BOX";
        case IR_FFI_BOX_SET: return "FFI_BOX_SET";
        case IR_FFI_BOX_GET: return "FFI_BOX_GET";
        case IR_FFI_BOX_FREE: return "FFI_BOX_FREE";
        case IR_FADD: return "FADD";
        case IR_FSUB: return "FSUB";
        case IR_FMUL: return "FMUL";
        case IR_FDIV: return "FDIV";
        case IR_FULL_ADD: return "FULL_ADD";
        case IR_FULL_SUB: return "FULL_SUB";
        case IR_FULL_MUL: return "FULL_MUL";
        case IR_FULL_DIV: return "FULL_DIV";
        case IR_FULL_CMP: return "FULL_CMP";
        case IR_FULL_FROM_F64: return "FULL_FROM_F64";
        case IR_FULL_TO_F64: return "FULL_TO_F64";
        case IR_FCMP: return "FCMP";
        case IR_STR_FMT: return "STR_FMT";
        case IR_STR_APPEND: return "STR_APPEND";
        case IR_F32_ADD: return "F32_ADD";
        case IR_F32_SUB: return "F32_SUB";
        case IR_F32_MUL: return "F32_MUL";
        case IR_F32_DIV: return "F32_DIV";
        case IR_F32_CMP: return "F32_CMP";
        case IR_F32_FROM_F64: return "F32_FROM_F64";
        case IR_F32_TO_F64: return "F32_TO_F64";
        case IR_FNEG: return "FNEG";
        case IR_FULL_NEG: return "FULL_NEG";
        case IR_I2F64: return "I2F64";
        case IR_F64_TO_I: return "F64_TO_I";
        case IR_I2FULL: return "I2FULL";
        case IR_FULL_TO_I: return "FULL_TO_I";
        case IR_ICMP: return "ICMP";
        case IR_PRINT: return "PRINT";
        case IR_STRLEN: return "STRLEN";
        case IR_STR_CMP: return "STR_CMP";
        case IR_STR_LIT: return "STR_LIT";
        case IR_CHANGE_SET:  return "CHANGE_SET";
        case IR_READ: return "READ";
        case IR_STR_CONCAT: return "STR_CONCAT";
        case IR_ARGC: return "ARGC";
        case IR_ARGV: return "ARGV";
        case IR_ALEN: return "ALEN";
        case IR_NOP: return "NOP";
        default: return "UNKNOWN";
    }
}

inline const char* placeholder_name(uint8_t k) {
    switch (k) {
        case PH_OFFSET: return "PH_OFFSET";
        case PH_FUNC: return "PH_FUNC";
        case PH_IMM: return "PH_IMM";
        case PH_TYPE: return "PH_TYPE";
        case PH_TAG: return "PH_TAG";
        case PH_ABI: return "PH_ABI";
        case PH_POOL_API: return "PH_POOL_API";
        case PH_SLOT: return "PH_SLOT";
        default: return "PH_UNKNOWN";
    }
}

inline IRInst make_inst(uint8_t op, uint8_t dst = 0, uint8_t s1 = 0,
                        uint8_t s2 = 0, int64_t imm = 0) {
    IRInst i{};
    i.opcode = op; i.dst = dst; i.src1 = s1; i.src2 = s2; i.imm = imm;
    return i;
}

} // namespace jms
