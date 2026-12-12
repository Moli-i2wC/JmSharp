#pragma once
#include "common/jms_core.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace jms {

// ---------------------------------------------------------------------------
// Platform-neutral dynamic library layer (whitepaper 10.2).
// ---------------------------------------------------------------------------
std::string os_exe_dir();
// `attempted` optionally receives the ordered candidate paths, so a load
// failure can report exactly what was tried instead of just the bare name.
void* os_dlopen(const std::string& name, const std::string& exe_dir,
                std::string* attempted = nullptr);
void* os_dlsym(void* handle, const std::string& name);
void  os_dlclose(void* handle);

// ---------------------------------------------------------------------------
// ABI-neutral kernel (whitepaper 8.3 / INV-3).
// It sees only (base, byte offset, width) for memory and an opaque call plan
// for invocation. Field names, layouts, value encodings and calling
// conventions are ALL owned by the bridge, never by the kernel.
// ---------------------------------------------------------------------------
struct JmsKernel {
    static void load(const void* obj, uint32_t offset, uint32_t width, void* out);
    static void store(void* obj, uint32_t offset, uint32_t width, const void* in);
    static void call(void* call_plan, void* fn, void* ret, void** avalue);
};

// ---------------------------------------------------------------------------
// Handle table (7.3) / side table (8.4) / intrusive pointer (7.1).
// ---------------------------------------------------------------------------
constexpr uint64_t FFI_HANDLE_BASE = 0x4000000000000000ull;
constexpr uint64_t FFI_BOX_BASE    = 0x5000000000000000ull;

struct HandleEntry {
    uint64_t id        = 0;
    void*    target    = nullptr;
    uint32_t ref_count = 0;
    uint32_t abi_index = 0;
};

class HandleTable {
public:
    uint64_t issue(void* target, uint32_t abi_index);
    void*    resolve(uint64_t id) const;
    bool     contains(uint64_t id) const;
    void     retain(uint64_t id);
    bool     release(uint64_t id);
    uint32_t ref_count(uint64_t id) const;
    void     on_migrate(void* old_addr, void* new_addr);
    void     erase(uint64_t id);
    size_t   live_count() const { return entries_.size(); }
private:
    std::unordered_map<uint64_t, HandleEntry> entries_;
    uint64_t next_id_ = FFI_HANDLE_BASE;
};

struct JmsMeta {
    uint32_t type_id      = 0;
    uint32_t access_count = 0;
    uint64_t handle_id    = 0;
    uint32_t abi_index    = 0;
};

class SideTable {
public:
    JmsMeta& get_for_external(void* addr, uint32_t abi_index, uint64_t handle_id);
    JmsMeta* find(void* addr);
    void     erase(void* addr);
    size_t   size() const { return entries_.size(); }
private:
    std::unordered_map<void*, JmsMeta> entries_;
};

struct FieldInfo {
    std::string name;
    uint32_t    abi_index = 0;
    uint32_t    offset    = 0;
    uint32_t    width     = 0;
    uint8_t     type      = FFI_I64;
};

struct IntrusivePtr {
    void*           member = nullptr;
    const FieldInfo* field = nullptr;
    void* object_address() const {
        return static_cast<uint8_t*>(member) - field->offset;
    }
};

// ---------------------------------------------------------------------------
// Bridge registry (whitepaper 7.2 / 8.2 / 9.1 / 9.2).
// A bridge owns: physical field addressing, value conversion, the libffi ABI
// selector, lifetime hooks and exception translation. An ABI with no
// registered bridge is rejected on every access (9.2 bridge mandatory).
// ---------------------------------------------------------------------------
struct BridgeOps {
    std::string name;
    void*   (*get_field)(void* obj, const FieldInfo* f) = nullptr;
    int64_t (*to_jms)(const uint8_t* raw, uint32_t width, uint8_t type) = nullptr;
    void    (*from_jms)(int64_t v, uint8_t* raw, uint32_t width, uint8_t type) = nullptr;
    uint32_t abi_tag = 0;              // 0 => FFI_DEFAULT_ABI
};

const BridgeOps* find_bridge_ops(const std::string& abi_name);

// ---------------------------------------------------------------------------
// ABI SLOTS (docs/FIXPLAN.md P8): the plugin layer's insert points.
// The kernel never names a concrete ABI; it asks the slot table. Slots are
// tried in DESCENDING priority, so a specialised ABI (C++ mangling) can claim
// a symbol before the generic C slot sees it.
// ---------------------------------------------------------------------------
struct AbiSlot {
    const char*       name;      // "cxx" / "c" / "cpack"
    int               priority;  // higher = tried first
    const BridgeOps*  ops;       // nullptr = pure symbol adapter
    // Can this slot claim this SYMBOL NAME? (mangled C++ name, plain C name…)
    bool (*accepts)(const std::string& symbol);
    // Lower the symbol to a C-ABI spelling for dlsym; "" = cannot lower.
    std::string (*demangle)(const std::string& symbol);
};

// Slot for a declared ABI name ("c" / "cpack" / "cxx"); nullptr if unknown.
const AbiSlot* resolve_abi_slot(const std::string& abi_name);
// Registered slot names, priority order (for diagnostics).
std::vector<std::string> abi_slot_names();
// Symbol lookup through the slot chain: the literal name first, then each
// slot's C lowering. `how` receives "literal" or "<slot>:<lowered>".
void* resolve_symbol(void* handle, const std::string& name, std::string* how);

struct AbiBridge {
    std::string      name;
    std::string      lib_name;
    void*            handle = nullptr;
    const BridgeOps* ops   = nullptr;  // nullptr => no bridge registered
    void*            retain_fn  = nullptr;
    void*            release_fn = nullptr;
    void*            error_fn   = nullptr;
};

// ---------------------------------------------------------------------------
// Facade used by the interpreter. All libffi objects (ffi_cif, ffi_type,
// ffi_closure) live inside Impl; nothing here exposes a libffi type.
// ---------------------------------------------------------------------------
class FfiRuntime {
public:
    using JmsInvoker = std::function<int64_t(uint32_t func_index,
                                             const int64_t* args, uint32_t argc)>;

    FfiRuntime(const std::vector<AbiDecl>&          abis,
               const std::vector<FfiSymDecl>&       syms,
               const std::vector<FfiFieldDecl>&     fields,
               const std::vector<FfiStructDecl>&    structs,
               const std::vector<FfiCallbackDecl>&  callbacks,
               const std::string&                   exe_dir);
    ~FfiRuntime();

    FfiRuntime(const FfiRuntime&) = delete;
    FfiRuntime& operator=(const FfiRuntime&) = delete;

    void set_jms_invoker(JmsInvoker fn);

    // Forward bridge: JMS -> foreign C.
    int64_t  call(uint32_t sym_index, const int64_t* args, uint32_t argc);
    uint64_t bind(int64_t member_value, uint32_t field_index);
    int64_t  read_field(uint64_t handle, uint32_t field_index);
    void     store_field(uint64_t handle, uint32_t field_index, int64_t value);
    int64_t  query(uint64_t handle, int64_t kind);
    void     release(uint64_t handle);

    // By-value struct boxes.
    uint64_t box(uint32_t struct_index);
    void     box_set(uint64_t box_id, uint32_t field_index, int64_t value);
    int64_t  box_get(uint64_t box_id, uint32_t field_index);
    void     box_free(uint64_t box_id);

    // Reverse bridge: foreign C -> JMS via libffi closures.
    // 10.4: a callback declaration carrying a target function is turned into
    // a STATIC thunk once, at load time; IR_FFI_CLOSURE then only queries it.
    void     prepare_static_closures();
    uint64_t static_closure(uint32_t callback_index) const;
    size_t   static_closure_count() const;
    uint64_t make_closure(uint32_t callback_index, uint32_t jms_func);
    void     free_closure(uint64_t trampoline);

    HandleTable&       handles();
    const HandleTable& handles() const;
    bool     is_handle(int64_t v) const;
    size_t   live_handles() const;
    size_t   side_entries() const;
    size_t   live_boxes() const;
    size_t   live_closures() const;

    static std::string libffi_version();
    static bool        libffi_selftest();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace jms
