#include "jer/ffi.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

// libffi is included LAST: its MSVC compatibility header defines
// __attribute__(X) away, which must not leak into any STL header.
#include <ffi.h>

namespace jms {
namespace {

std::string lib_suffix() {
#ifdef _WIN32
    return ".dll";
#elif defined(__APPLE__)
    return ".dylib";
#else
    return ".so";
#endif
}
std::string join_path(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    char last = dir.back();
    return (last == '/' || last == '\\') ? dir + name : dir + "/" + name;
}
bool has_separator(const std::string& s) {
    return s.find('/') != std::string::npos || s.find('\\') != std::string::npos;
}
// Only the last path component can carry a library extension: a dot in a
// directory name (e.g. "my.dir/lib/foo") must not be mistaken for one.
bool has_library_extension(const std::string& s) {
    return std::filesystem::path(s).has_extension();
}

ffi_type* scalar_ffi_type(uint8_t t) {
    switch (t) {
        case FFI_VOID: return &ffi_type_void;
        case FFI_I8:   return &ffi_type_sint8;
        case FFI_U8:   return &ffi_type_uint8;
        case FFI_I16:  return &ffi_type_sint16;
        case FFI_U16:  return &ffi_type_uint16;
        case FFI_I32:  return &ffi_type_sint32;
        case FFI_U32:  return &ffi_type_uint32;
        case FFI_I64:  return &ffi_type_sint64;
        case FFI_U64:  return &ffi_type_uint64;
        case FFI_F32:  return &ffi_type_float;
        case FFI_F64:  return &ffi_type_double;
        case FFI_PTR:  return &ffi_type_pointer;
        // 7.3: an ABI handle crosses as a plain integer ID, never an address.
        case FFI_HANDLE: return &ffi_type_uint64;
        default: throw JmsError("no ffi_type for FFI type code " + std::to_string(t));
    }
}

// JMS registers hold int64_t bit patterns. Floats are carried as IEEE-754
// bits, so the interpreter itself stays integer-only.
void encode_scalar(int64_t v, uint8_t type, void* out) {
    uint64_t bits = static_cast<uint64_t>(v);
    switch (type) {
        case FFI_I8:  { int8_t   x = static_cast<int8_t>(bits);   std::memcpy(out, &x, 1); break; }
        case FFI_U8:  { uint8_t  x = static_cast<uint8_t>(bits);  std::memcpy(out, &x, 1); break; }
        case FFI_I16: { int16_t  x = static_cast<int16_t>(bits);  std::memcpy(out, &x, 2); break; }
        case FFI_U16: { uint16_t x = static_cast<uint16_t>(bits); std::memcpy(out, &x, 2); break; }
        case FFI_I32: { int32_t  x = static_cast<int32_t>(static_cast<uint32_t>(bits));
                        std::memcpy(out, &x, 4); break; }
        case FFI_U32: { uint32_t x = static_cast<uint32_t>(bits); std::memcpy(out, &x, 4); break; }
        case FFI_I64:
        case FFI_U64:
        case FFI_HANDLE: { std::memcpy(out, &bits, 8); break; }
        case FFI_F32: { float x; uint32_t b = static_cast<uint32_t>(bits);
                        std::memcpy(&x, &b, 4); std::memcpy(out, &x, 4); break; }
        case FFI_F64: { double x; std::memcpy(&x, &bits, 8); std::memcpy(out, &x, 8); break; }
        case FFI_PTR: { void* p = reinterpret_cast<void*>(static_cast<uintptr_t>(bits));
                        std::memcpy(out, &p, sizeof(p)); break; }
        default: throw JmsError("cannot encode FFI type " + std::to_string(type));
    }
}

int64_t decode_scalar(const void* in, uint8_t type) {
    switch (type) {
        case FFI_I8:   { int8_t x;   std::memcpy(&x, in, 1); return x; }
        case FFI_U8:   { uint8_t x;  std::memcpy(&x, in, 1); return x; }
        case FFI_I16:  { int16_t x;  std::memcpy(&x, in, 2); return x; }
        case FFI_U16:  { uint16_t x; std::memcpy(&x, in, 2); return x; }
        case FFI_I32:  { int32_t x;  std::memcpy(&x, in, 4); return x; }
        case FFI_U32:  { uint32_t x; std::memcpy(&x, in, 4); return x; }
        case FFI_I64:  { int64_t x;  std::memcpy(&x, in, 8); return x; }
        case FFI_U64:
        case FFI_HANDLE: { uint64_t x; std::memcpy(&x, in, 8); return static_cast<int64_t>(x); }
        case FFI_F32:  { float x; std::memcpy(&x, in, 4); uint32_t b = 0;
                         std::memcpy(&b, &x, 4); return static_cast<int64_t>(b); }
        case FFI_F64:  { double x; std::memcpy(&x, in, 8); uint64_t b = 0;
                         std::memcpy(&b, &x, 8); return static_cast<int64_t>(b); }
        case FFI_PTR:  { void* p = nullptr; std::memcpy(&p, in, sizeof(p));
                         return static_cast<int64_t>(reinterpret_cast<intptr_t>(p)); }
        default: throw JmsError("cannot decode FFI type " + std::to_string(type));
    }
}

// ---- Bridge value conversion ------------------------------------------
// "c": native little-endian scalar storage.
// "cpack": packed (align 1) objects whose integer fields are big-endian.
// The kernel never sees either rule; only the bridge does (8.3 / 9.1).
int64_t le_to_jms(const uint8_t* raw, uint32_t width, uint8_t type) {
    if (type == FFI_F32 || type == FFI_F64) {
        uint64_t bits = 0;
        std::memcpy(&bits, raw, width);
        return static_cast<int64_t>(bits);
    }
    uint64_t u = 0;
    std::memcpy(&u, raw, width);
    switch (type) {
        case FFI_I8:  return static_cast<int8_t>(static_cast<uint8_t>(u));
        case FFI_I16: return static_cast<int16_t>(static_cast<uint16_t>(u));
        case FFI_I32: return static_cast<int32_t>(static_cast<uint32_t>(u));
        case FFI_I64: return static_cast<int64_t>(u);
        default:      return static_cast<int64_t>(u);   // unsigned / ptr
    }
}
void le_from_jms(int64_t v, uint8_t* raw, uint32_t width, uint8_t /*type*/) {
    uint64_t u = static_cast<uint64_t>(v);
    std::memcpy(raw, &u, width);
}
int64_t be_to_jms(const uint8_t* raw, uint32_t width, uint8_t type) {
    uint8_t tmp[8] = {};
    for (uint32_t i = 0; i < width; ++i) tmp[i] = raw[width - 1 - i];
    return le_to_jms(tmp, width, type);
}
void be_from_jms(int64_t v, uint8_t* raw, uint32_t width, uint8_t type) {
    uint8_t tmp[8] = {};
    le_from_jms(v, tmp, width, type);
    for (uint32_t i = 0; i < width; ++i) raw[width - 1 - i] = tmp[i];
}
void* native_get_field(void* obj, const FieldInfo* f) {
    return static_cast<uint8_t*>(obj) + f->offset;
}

const BridgeOps kCBridge = {
    "c", native_get_field, le_to_jms, le_from_jms, 0
};
const BridgeOps kPackedBridge = {
    "cpack", native_get_field, be_to_jms, be_from_jms, 0
};

} // namespace

const BridgeOps* find_bridge_ops(const std::string& abi_name) {
    if (abi_name == "c")     return &kCBridge;
    if (abi_name == "cpack") return &kPackedBridge;
    // A C++ ABI reuses the C field/value conventions; only SYMBOL resolution
    // differs, which the cxx slot handles (P8).
    if (abi_name == "cxx")   return &kCBridge;
    return nullptr;                 // 9.2: unknown ABI has no bridge
}

// ---- ABI slots (P8) -------------------------------------------------------
namespace {

// Itanium `_Z<len><name>...` and MSVC `?<name>@@...`: both start with a marker
// no C symbol has, so "is this mangled" needs no demangler library.
bool looks_mangled(const std::string& s) {
    return s.size() > 2 && (s.compare(0, 2, "_Z") == 0 || s[0] == '?');
}

// Lower a mangled name to the C spelling a library would export for it:
//   _Z3fooi          -> foo
//   _ZN3Foo3barEi    -> Foo::bar   (and the caller also tries the last part)
//   ?foo@@YAHH@Z     -> foo
std::string lower_mangled(const std::string& s) {
    std::vector<std::string> parts;
    size_t i = 0;
    if (s.compare(0, 2, "_Z") == 0) i = 2;
    else if (s[0] == '?') { i = 1; }
    else return {};
    // Itanium: a sequence of <len><identifier> pairs.
    while (i < s.size()) {
        if (std::isdigit(static_cast<unsigned char>(s[i]))) {
            size_t len = 0;
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])))
                len = len * 10 + static_cast<size_t>(s[i++] - '0');
            if (len == 0 || i + len > s.size()) break;
            parts.push_back(s.substr(i, len));
            i += len;
            continue;
        }
        if (s.compare(i, 2, "St") == 0) { i += 2; continue; }   // std::
        break;                                                  // parameter codes
    }
    if (s[0] == '?') {                                          // MSVC
        size_t at = s.find("@@", 1);
        if (at != std::string::npos && at > 1) return s.substr(1, at - 1);
        return {};
    }
    if (parts.empty()) return {};
    std::string out;
    for (size_t k = 0; k < parts.size(); ++k) {
        if (k) out += "::";
        out += parts[k];
    }
    return out;
}

bool accepts_any(const std::string&) { return true; }
bool accepts_mangled(const std::string& s) { return looks_mangled(s); }
bool accepts_plain(const std::string& s) { return !looks_mangled(s); }
std::string demangle_mangled(const std::string& s) { return lower_mangled(s); }
std::string demangle_none(const std::string&) { return {}; }

// Priority order: a specialised slot claims its symbols before the generic C
// slot. Adding an ABI means adding a row here -- the kernel never changes.
const AbiSlot kSlots[] = {
    { "cxx",   30, &kCBridge,    accepts_mangled, demangle_mangled },
    { "c",     10, &kCBridge,    accepts_plain,   demangle_none    },
    { "cpack",  5, &kPackedBridge, accepts_any,   demangle_none    },
};

} // namespace

const AbiSlot* resolve_abi_slot(const std::string& abi_name) {
    for (const auto& s : kSlots)
        if (abi_name == s.name) return &s;
    return nullptr;
}

std::vector<std::string> abi_slot_names() {
    std::vector<std::string> v;
    for (const auto& s : kSlots) v.push_back(s.name);   // already priority order
    return v;
}

void* resolve_symbol(void* handle, const std::string& name, std::string* how) {
    if (!handle) return nullptr;
    if (void* p = os_dlsym(handle, name)) {
        if (how) *how = "literal";
        return p;
    }
    // Slot chain: let each slot lower the name and try again. The last
    // component is tried too, because a C wrapper often exports `bar` for
    // `_ZN3Foo3barEi`.
    for (const auto& s : kSlots) {
        if (!s.accepts || !s.accepts(name)) continue;
        if (!s.demangle) continue;
        const std::string lowered = s.demangle(name);
        if (lowered.empty()) continue;
        std::vector<std::string> tries{lowered};
        const size_t sep = lowered.rfind("::");
        if (sep != std::string::npos) tries.push_back(lowered.substr(sep + 2));
        for (const auto& t : tries) {
            if (void* p = os_dlsym(handle, t)) {
                if (how) *how = std::string(s.name) + ":" + t;
                return p;
            }
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Dynamic library layer
// ---------------------------------------------------------------------------
std::string os_exe_dir() {
#ifdef _WIN32
    char buf[MAX_PATH];
    DWORD n = GetModuleFileNameA(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return "";
    return std::filesystem::path(buf).parent_path().string();
#elif defined(__APPLE__)
    // macOS has no /proc/self/exe. _NSGetExecutablePath is the portable
    // Mach-O way; a too-small buffer is retried with the reported size.
    char buf[4096];
    uint32_t n = sizeof(buf);
    if (_NSGetExecutablePath(buf, &n) != 0) {
        if (n == 0 || n > 65536) return "";
        std::vector<char> big(n);
        if (_NSGetExecutablePath(big.data(), &n) != 0) return "";
        return std::filesystem::path(big.data()).parent_path().string();
    }
    return std::filesystem::path(buf).parent_path().string();
#else
    // Linux and other /proc hosts. Some minimal/older containers do not mount
    // /proc at all; fall back to the loader's own path via dladdr, then to the
    // current directory so a co-located ABI library can still be found.
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        return std::filesystem::path(buf).parent_path().string();
    }
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(&os_exe_dir), &info) && info.dli_fname) {
        std::error_code ec;
        auto p = std::filesystem::path(info.dli_fname).parent_path();
        if (!p.empty() && std::filesystem::is_directory(p, ec)) return p.string();
    }
    std::error_code ec;
    auto cwd = std::filesystem::current_path(ec);
    return ec ? std::string() : cwd.string();
#endif
}

void* os_dlopen(const std::string& name, const std::string& exe_dir,
                std::string* attempted) {
    if (name.empty()) return nullptr;
    const bool has_ext = has_library_extension(name);
    std::vector<std::string> candidates;
    if (has_separator(name)) {
        candidates.push_back(name);
        if (!has_ext) candidates.push_back(name + lib_suffix());
    } else {
        if (!has_ext) candidates.push_back(join_path(exe_dir, name + lib_suffix()));
        candidates.push_back(join_path(exe_dir, name));
        if (!has_ext) candidates.push_back(name + lib_suffix());
        candidates.push_back(name);
    }
    if (attempted) {
        for (const auto& c : candidates) {
            if (!attempted->empty()) *attempted += ", ";
            *attempted += c;
        }
    }
    for (const auto& c : candidates) {
#ifdef _WIN32
        HMODULE h = LoadLibraryA(c.c_str());
        if (h) return reinterpret_cast<void*>(h);
#else
        void* h = dlopen(c.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (h) return h;
#endif
    }
    return nullptr;
}

void* os_dlsym(void* handle, const std::string& name) {
#ifdef _WIN32
    HMODULE mod = handle ? reinterpret_cast<HMODULE>(handle) : GetModuleHandleA(nullptr);
    if (!mod) return nullptr;
    return reinterpret_cast<void*>(GetProcAddress(mod, name.c_str()));
#else
    return dlsym(handle ? handle : RTLD_DEFAULT, name.c_str());
#endif
}

void os_dlclose(void* handle) {
    if (!handle) return;
#ifdef _WIN32
    FreeLibrary(reinterpret_cast<HMODULE>(handle));
#else
    dlclose(handle);
#endif
}

// ---------------------------------------------------------------------------
// ABI-neutral kernel (8.3). `call_plan` is an opaque ffi_cif prepared by the
// bridge; the kernel performs no signature inspection whatsoever.
// ---------------------------------------------------------------------------
void JmsKernel::load(const void* obj, uint32_t offset, uint32_t width, void* out) {
    if (!obj || !out || width == 0 || width > sizeof(uint64_t))
        throw JmsError("kernel load: invalid base or width");
    std::memcpy(out, static_cast<const uint8_t*>(obj) + offset, width);
}
void JmsKernel::store(void* obj, uint32_t offset, uint32_t width, const void* in) {
    if (!obj || !in || width == 0 || width > sizeof(uint64_t))
        throw JmsError("kernel store: invalid base or width");
    std::memcpy(static_cast<uint8_t*>(obj) + offset, in, width);
}
void JmsKernel::call(void* call_plan, void* fn, void* ret, void** avalue) {
    if (!call_plan || !fn) throw JmsError("kernel call: missing call plan or function");
    ffi_call(static_cast<ffi_cif*>(call_plan), FFI_FN(fn), ret, avalue);
}

// ---------------------------------------------------------------------------
// Handle table / side table
// ---------------------------------------------------------------------------
uint64_t HandleTable::issue(void* target, uint32_t abi_index) {
    uint64_t id = next_id_++;
    entries_[id] = HandleEntry{ id, target, 1, abi_index };
    return id;
}
void* HandleTable::resolve(uint64_t id) const {
    auto it = entries_.find(id);
    if (it == entries_.end()) throw JmsError("invalid or released FFI handle");
    return it->second.target;
}
bool HandleTable::contains(uint64_t id) const {
    return entries_.find(id) != entries_.end();
}
void HandleTable::retain(uint64_t id) {
    auto it = entries_.find(id);
    if (it == entries_.end()) throw JmsError("retain on invalid FFI handle");
    ++it->second.ref_count;
}
bool HandleTable::release(uint64_t id) {
    auto it = entries_.find(id);
    if (it == entries_.end()) throw JmsError("release on invalid FFI handle");
    if (it->second.ref_count > 0) --it->second.ref_count;
    if (it->second.ref_count == 0) { entries_.erase(it); return true; }
    return false;
}
uint32_t HandleTable::ref_count(uint64_t id) const {
    auto it = entries_.find(id);
    return it == entries_.end() ? 0 : it->second.ref_count;
}
void HandleTable::on_migrate(void* old_addr, void* new_addr) {
    for (auto& kv : entries_)
        if (kv.second.target == old_addr) kv.second.target = new_addr;
}
void HandleTable::erase(uint64_t id) { entries_.erase(id); }

JmsMeta& SideTable::get_for_external(void* addr, uint32_t abi_index, uint64_t handle_id) {
    auto it = entries_.find(addr);
    if (it == entries_.end()) {
        JmsMeta m;
        m.type_id   = 1 + abi_index;
        m.handle_id = handle_id;
        m.abi_index = abi_index;
        it = entries_.emplace(addr, m).first;
    }
    return it->second;
}
JmsMeta* SideTable::find(void* addr) {
    auto it = entries_.find(addr);
    return it == entries_.end() ? nullptr : &it->second;
}
void SideTable::erase(void* addr) { entries_.erase(addr); }

// ---------------------------------------------------------------------------
// FfiRuntime::Impl - all libffi state lives here
// ---------------------------------------------------------------------------
struct FfiRuntime::Impl {
    // Fixed signatures for the bridge's lifetime / error hooks. ffi_prep_cif
    // stores the caller's arg-types POINTER, so the array must outlive the
    // cif: keep it inside the plan instead of using a stack temporary.
    struct HookPlan {
        ffi_cif   cif{};
        ffi_type* args[1]{};
        bool      ready = false;
    };
    struct StructType {
        FfiStructDecl          decl;
        ffi_type               ft{};
        std::vector<ffi_type*> elements;
        explicit StructType(FfiStructDecl d) : decl(std::move(d)) {
            ft.type      = FFI_TYPE_STRUCT;
            ft.size      = 0;              // let ffi_prep_cif compute it
            ft.alignment = 0;
            if (decl.align == 1) {
                // A packed layout cannot be expressed through natural element
                // alignment; describe it as a byte array instead.
                elements.assign(decl.size, &ffi_type_uint8);
            } else {
                // 10.3: honour the DECLARED byte offsets. Insert explicit
                // padding so libffi's computed layout matches the declaration;
                // overlapping fields are a union and collapse to the widest
                // member. Nested structs are expressed as flattened fields
                // with explicit offsets, which is ABI-equivalent.
                struct Slot { uint32_t off, size; ffi_type* type; bool pad; };
                std::vector<Slot> slots;
                std::vector<const FfiStructField*> ordered;
                for (const auto& f : decl.fields) ordered.push_back(&f);
                std::stable_sort(ordered.begin(), ordered.end(),
                                 [](const FfiStructField* a, const FfiStructField* b) {
                                     return a->offset < b->offset;
                                 });
                for (const auto* f : ordered) {
                    const uint32_t cursor = slots.empty()
                        ? 0 : slots.back().off + slots.back().size;
                    if (f->offset > cursor)
                        slots.push_back({cursor, f->offset - cursor,
                                         &ffi_type_uint8, true});
                    const uint32_t sz = ffi_type_size(f->type);
                    Slot* cover = nullptr;
                    for (auto& s : slots)
                        if (!s.pad && s.off <= f->offset &&
                            f->offset < s.off + s.size) { cover = &s; break; }
                    if (cover) {
                        if (sz > cover->size) { cover->type = scalar_ffi_type(f->type);
                                                cover->size = sz; }
                        continue;                 // union: keep the widest
                    }
                    slots.push_back({f->offset, sz, scalar_ffi_type(f->type), false});
                }
                for (const auto& s : slots) {
                    if (s.pad)
                        for (uint32_t i = 0; i < s.size; ++i)
                            elements.push_back(&ffi_type_uint8);
                    else elements.push_back(s.type);
                }
            }
            elements.push_back(nullptr);
            ft.elements = elements.data();
        }
    };
    struct CallInfo {
        std::string           name;
        uint32_t              abi_index = 0;
        FfiSignature          sig;
        void*                 address = nullptr;
        ffi_cif               cif{};
        std::vector<ffi_type*> arg_types;
        ffi_type*             ret_type = nullptr;
    };
    struct StructBox {
        uint32_t             struct_index = 0;
        std::vector<uint8_t> bytes;
    };
    struct ClosureCtx {
        Impl*        owner = nullptr;
        uint32_t     jms_func = 0;
        FfiSignature sig;
        ffi_cif*     cif = nullptr;
    };
    struct Closure {
        ffi_closure*               handle = nullptr;
        void*                      code   = nullptr;
        std::unique_ptr<ClosureCtx> ctx;
    };

    HookPlan                                   error_plan;    // i64 hook(void)
    HookPlan                                   release_plan;  // void hook(void*)
    std::vector<AbiBridge>                     abis;
    std::vector<CallInfo>                      syms;
    std::vector<FieldInfo>                     fields;
    std::vector<std::unique_ptr<StructType>>   structs;
    std::vector<CallInfo>                      callbacks;
    HandleTable                                handles;
    SideTable                                  side;
    std::unordered_map<uint64_t, IntrusivePtr> intrusive;
    std::unordered_map<uint64_t, StructBox>    boxes;
    std::unordered_map<uint64_t, Closure>      closures;
    std::unordered_map<uint32_t, uint64_t>     static_closures;
    std::vector<int32_t>                       callback_targets;
    uint64_t next_box_id = FFI_BOX_BASE;
    uint32_t call_depth  = 0;
    std::string closure_error;
    FfiRuntime::JmsInvoker invoker;

    explicit Impl(const std::vector<AbiDecl>&          abis_in,
                  const std::vector<FfiSymDecl>&       syms_in,
                  const std::vector<FfiFieldDecl>&     fields_in,
                  const std::vector<FfiStructDecl>&    structs_in,
                  const std::vector<FfiCallbackDecl>&  callbacks_in,
                  const std::string&                   exe_dir) {
        std::vector<bool> needed(abis_in.size(), false);
        auto mark = [&](uint32_t i) { if (i < needed.size()) needed[i] = true; };
        for (const auto& s : syms_in)      mark(s.abi_index);
        for (const auto& f : fields_in)    mark(f.abi_index);
        for (const auto& s : structs_in)   mark(s.abi_index);
        for (const auto& c : callbacks_in) mark(c.abi_index);

        for (size_t i = 0; i < abis_in.size(); ++i) {
            const AbiDecl& a = abis_in[i];
            AbiBridge b;
            b.name     = a.abi_name;
            b.lib_name = a.lib_name;
            b.ops      = find_bridge_ops(a.abi_name);
            if (needed[i] && !a.lib_name.empty()) {
                std::string attempted;
                b.handle = os_dlopen(a.lib_name, exe_dir, &attempted);
                if (!b.handle)
                    throw JmsError("cannot open ABI library '" + a.lib_name +
                                   "' for ABI " + a.abi_name +
                                   " (tried: " + attempted + ")");
            }
            // 7.2 lifetime / exception hooks belong to the bridge, not the IR.
            b.retain_fn  = os_dlsym(b.handle, "jms_retain");
            b.release_fn = os_dlsym(b.handle, "jms_release");
            b.error_fn   = os_dlsym(b.handle, "jms_last_error");
            abis.push_back(std::move(b));
        }

        for (const auto& d : structs_in) structs.push_back(std::make_unique<StructType>(d));

        for (const auto& s : syms_in) {
            if (s.abi_index >= abis.size())
                throw JmsError("FFI symbol '" + s.name + "' has an invalid ABI index");
            CallInfo ci;
            ci.name      = s.name;
            ci.abi_index = s.abi_index;
            ci.sig       = parse_ffi_signature(s.signature);
            // Through the ABI slot chain: the literal name first, then each
            // slot's C lowering (a mangled C++ name often has an extern "C"
            // wrapper). An unresolvable symbol reports the slots that were
            // tried, not just "not found".
            std::string how;
            ci.address = resolve_symbol(abis[ci.abi_index].handle, s.name, &how);
            if (!ci.address) {
                std::string slots;
                for (const auto& n : abi_slot_names())
                    slots += (slots.empty() ? "" : ", ") + n;
                throw JmsError("FFI symbol not found: " + s.name + " (ABI " +
                               abis[ci.abi_index].name +
                               "; tried slots: " + slots + ")");
            }
            prepare(ci);
            syms.push_back(std::move(ci));
        }
        for (const auto& c : callbacks_in) {
            if (c.abi_index >= abis.size())
                throw JmsError("FFI callback '" + c.name + "' has an invalid ABI index");
            CallInfo ci;
            ci.name      = c.name;
            ci.abi_index = c.abi_index;
            ci.sig       = parse_ffi_signature(c.signature);
            // 10.3: struct returns are supported via boxed bytes; no
            // rejection here any more.
            for (uint8_t i = 0; i < ci.sig.argc; ++i)
                if (ci.sig.params[i].type == FFI_STRUCT)
                    throw JmsError("callback taking a struct is not supported: " + c.name);
            prepare(ci);
            callbacks.push_back(std::move(ci));
            callback_targets.push_back(c.target_func);
        }
        for (const auto& f : fields_in) {
            if (f.abi_index >= abis.size())
                throw JmsError("FFI field '" + f.name + "' has an invalid ABI index");
            if (f.width == 0 || f.width > sizeof(uint64_t) ||
                ffi_type_size(f.type) != f.width)
                throw JmsError("FFI field '" + f.name + "' has an invalid width");
            fields.push_back({ f.name, f.abi_index, f.offset, f.width, f.type });
        }
    }

    ~Impl() {
        for (auto& kv : closures) ffi_closure_free(kv.second.handle);
        for (auto& b : abis) os_dlclose(b.handle);
    }

    ffi_type* type_of(const FfiTypeRef& r) {
        if (r.type != FFI_STRUCT) return scalar_ffi_type(r.type);
        for (auto& s : structs)
            if (s->decl.name == r.struct_name) return &s->ft;
        throw JmsError("unknown FFI struct type: $" + r.struct_name);
    }

    uint32_t struct_index_of(const std::string& name) const {
        for (uint32_t i = 0; i < structs.size(); ++i)
            if (structs[i]->decl.name == name) return i;
        throw JmsError("unknown FFI struct type: $" + name);
    }

    void prepare(CallInfo& ci) {
        ci.arg_types.clear();
        ci.arg_types.reserve(ci.sig.argc);
        for (uint8_t i = 0; i < ci.sig.argc; ++i)
            ci.arg_types.push_back(type_of(ci.sig.params[i]));
        ci.ret_type = type_of(ci.sig.ret);
        // 10.3: a variadic cif needs the ACTUAL total argument count, so it
        // is prepared per call; here we only validate the fixed part/types.
        if (!ci.sig.variadic &&
            ffi_prep_cif(&ci.cif, FFI_DEFAULT_ABI, ci.sig.argc, ci.ret_type,
                         ci.arg_types.empty() ? nullptr : ci.arg_types.data()) != FFI_OK)
            throw JmsError("libffi rejected the signature of '" + ci.name + "'");
        // A struct declaration is a compile-time claim; libffi computes the
        // real platform layout. Reject any disagreement instead of guessing.
        auto verify = [&](const FfiTypeRef& r) {
            if (r.type != FFI_STRUCT) return;
            uint32_t i = struct_index_of(r.struct_name);
            StructType& st = *structs[i];
            if (st.decl.align != 1 && (st.ft.size != st.decl.size ||
                                       st.ft.alignment != st.decl.align))
                throw JmsError("struct '" + r.struct_name + "' layout disagrees with libffi: "
                               "declared " + std::to_string(st.decl.size) + "/" +
                               std::to_string(st.decl.align) + ", libffi " +
                               std::to_string(st.ft.size) + "/" +
                               std::to_string(st.ft.alignment));
        };
        verify(ci.sig.ret);
        for (uint8_t i = 0; i < ci.sig.argc; ++i) verify(ci.sig.params[i]);
    }

    // Every consumer only reads the bridge; keep it const so field access,
    // queries and lifetime hooks cannot mutate the registry by accident.
    const AbiBridge& abi_at(uint32_t i) const {
        if (i >= abis.size()) throw JmsError("FFI ABI index out of range");
        return abis[i];
    }
    static bool prepare_hook(HookPlan& plan, uint32_t argc, ffi_type* ret,
                             ffi_type** args) {
        if (!plan.ready) {
            if (ffi_prep_cif(&plan.cif, FFI_DEFAULT_ABI, argc, ret, args) != FFI_OK)
                return false;
            plan.ready = true;
        }
        return true;
    }
    const FieldInfo& field_at(uint32_t i) const {
        if (i >= fields.size()) throw JmsError("FFI field index out of range");
        return fields[i];
    }
    StructBox& box_at(uint64_t id) {
        auto it = boxes.find(id);
        if (it == boxes.end()) throw JmsError("invalid or freed FFI struct box");
        return it->second;
    }
    uint64_t create_box(uint32_t struct_index) {
        if (struct_index >= structs.size()) throw JmsError("FFI struct index out of range");
        uint64_t id = next_box_id++;
        StructBox b;
        b.struct_index = struct_index;
        b.bytes.assign(structs[struct_index]->decl.size, 0);
        boxes[id] = std::move(b);
        return id;
    }

    void* resolve_ptr_arg(int64_t v) {
        uint64_t id = static_cast<uint64_t>(v);
        if (handles.contains(id)) return handles.resolve(id);
        auto box = boxes.find(id);
        if (box != boxes.end()) return box->second.bytes.data();
        // A negative bit pattern is never a live handle/box id. Passing it on
        // would hand 0xFFFF... to foreign code as a raw pointer.
        if (v < 0)
            throw JmsError("FFI_CALL got a negative value that is neither "
                           "a handle nor a box: " + std::to_string(v));
        return reinterpret_cast<void*>(static_cast<uintptr_t>(id));
    }

    // 7.2 translate_exception: the ABI-side error reporter is checked after
    // every foreign call and converted into a JMS error before returning.
    void check_foreign_error(uint32_t abi_index) {
        if (!closure_error.empty()) {
            std::string msg = closure_error;
            closure_error.clear();
            throw JmsError("JMS callback failed inside foreign code: " + msg);
        }
        if (abi_index >= abis.size()) return;
        const AbiBridge& b = abis[abi_index];
        if (!b.error_fn) return;
        if (!prepare_hook(error_plan, 0, &ffi_type_sint64, nullptr)) return;
        int64_t code = 0;
        ffi_call(&error_plan.cif, FFI_FN(b.error_fn), &code, nullptr);
        if (code != 0)
            throw JmsError("ABI " + b.name + " reported error " + std::to_string(code));
    }

    void invoke_release(const AbiBridge& b, void* object) {
        if (!b.release_fn) return;
        release_plan.args[0] = &ffi_type_pointer;
        if (!prepare_hook(release_plan, 1, &ffi_type_void, release_plan.args))
            throw JmsError("libffi rejected jms_release(void*)");
        void* vals[1] = { &object };
        ffi_call(&release_plan.cif, FFI_FN(b.release_fn), nullptr, vals);
    }

    static void trampoline(ffi_cif*, void* ret, void** args, void* user) {
        ClosureCtx* ctx = static_cast<ClosureCtx*>(user);
        ctx->owner->run_closure(*ctx, ret, args);
    }

    void run_closure(ClosureCtx& ctx, void* ret, void** args) {
        // Never let a C++ exception cross a libffi assembly trampoline.
        try {
            if (!invoker) throw JmsError("no JMS invoker registered for the reverse bridge");
            int64_t vals[FFI_MAX_ARGS] = {};
            for (uint8_t i = 0; i < ctx.sig.argc; ++i)
                vals[i] = decode_scalar(args[i], ctx.sig.params[i].type);
            int64_t result = invoker(ctx.jms_func, vals, ctx.sig.argc);
            if (ctx.sig.ret.type == FFI_VOID) return;
            if (ctx.sig.ret.type == FFI_STRUCT) {
                // 10.3: a JMS callback returns a struct BOX id; libffi gives
                // us the foreign return buffer, so copy the boxed bytes there.
                auto bit = boxes.find(static_cast<uint64_t>(result));
                if (bit == boxes.end())
                    throw JmsError("JMS callback returned an invalid struct box");
                const uint32_t si = struct_index_of(ctx.sig.ret.struct_name);
                size_t n = bit->second.bytes.size();
                if (structs[si]->ft.size) n = std::min<size_t>(n, structs[si]->ft.size);
                std::memcpy(ret, bit->second.bytes.data(), n);
                return;
            }
            ffi_arg slot = 0;
            encode_scalar(result, ctx.sig.ret.type, &slot);
            *static_cast<ffi_arg*>(ret) = slot;
        } catch (const std::exception& e) {
            closure_error = e.what();
            if (ret && ctx.sig.ret.type != FFI_VOID) {
                ffi_arg slot = 0;
                *static_cast<ffi_arg*>(ret) = slot;
            }
        } catch (...) {
            closure_error = "unknown C++ exception in JMS callback";
        }
    }
};

// ---------------------------------------------------------------------------
// FfiRuntime
// ---------------------------------------------------------------------------
FfiRuntime::FfiRuntime(const std::vector<AbiDecl>&          abis,
                       const std::vector<FfiSymDecl>&       syms,
                       const std::vector<FfiFieldDecl>&     fields,
                       const std::vector<FfiStructDecl>&    structs,
                       const std::vector<FfiCallbackDecl>&  callbacks,
                       const std::string&                   exe_dir)
    : impl_(std::make_unique<Impl>(abis, syms, fields, structs, callbacks, exe_dir)) {}

FfiRuntime::~FfiRuntime() = default;

void FfiRuntime::set_jms_invoker(JmsInvoker fn) { impl_->invoker = std::move(fn); }

HandleTable& FfiRuntime::handles() { return impl_->handles; }
const HandleTable& FfiRuntime::handles() const { return impl_->handles; }

bool FfiRuntime::is_handle(int64_t v) const {
    return v > 0 && impl_->handles.contains(static_cast<uint64_t>(v));
}
size_t FfiRuntime::live_handles()  const { return impl_->handles.live_count(); }
size_t FfiRuntime::side_entries()  const { return impl_->side.size(); }
size_t FfiRuntime::live_boxes()    const { return impl_->boxes.size(); }
size_t FfiRuntime::live_closures() const { return impl_->closures.size(); }

int64_t FfiRuntime::call(uint32_t sym_index, const int64_t* args, uint32_t argc) {
    Impl& im = *impl_;
    if (sym_index >= im.syms.size()) throw JmsError("FFI_CALL symbol index out of range");
    if (im.call_depth > 32) throw JmsError("FFI call recursion limit exceeded");
    ++im.call_depth;
    struct DepthGuard { uint32_t& d; ~DepthGuard() { --d; } } guard{ im.call_depth };

    Impl::CallInfo& s = im.syms[sym_index];
    if (s.sig.variadic ? argc < s.sig.argc : argc != s.sig.argc)
        throw JmsError("FFI_CALL " + s.name + " expects " +
                       std::to_string(static_cast<int>(s.sig.argc)) +
                       (s.sig.variadic ? " or more" : "") +
                       " args, got " + std::to_string(argc));
    const AbiBridge& bridge = im.abi_at(s.abi_index);
    if (!bridge.ops)
        throw JmsError("no bridge registered for ABI: " + bridge.name);

    struct ArgSlot { alignas(16) uint8_t bytes[16]; };
    std::vector<ArgSlot> slots(argc);
    std::vector<void*>   avalue(argc, nullptr);
    // 10.3: arguments beyond the fixed part of a variadic signature carry
    // int64 bit patterns; there is no declared type for those slots.
    const FfiTypeRef variadic_tail{FFI_I64, ""};
    for (uint32_t i = 0; i < argc; ++i) {
        const FfiTypeRef& t = (i < s.sig.argc) ? s.sig.params[i] : variadic_tail;
        if (t.type == FFI_STRUCT) {
            Impl::StructBox& b = im.box_at(static_cast<uint64_t>(args[i]));
            uint32_t want = im.struct_index_of(t.struct_name);
            if (b.struct_index != want)
                throw JmsError("FFI_CALL " + s.name + " argument " + std::to_string(i) +
                               " has the wrong struct type");
            avalue[i] = b.bytes.data();
        } else if (t.type == FFI_PTR) {
            void* p = im.resolve_ptr_arg(args[i]);
            std::memcpy(slots[i].bytes, &p, sizeof(p));
            avalue[i] = slots[i].bytes;
        } else {
            encode_scalar(args[i], t.type, slots[i].bytes);
            avalue[i] = slots[i].bytes;
        }
    }

    // ffi_call writes up to sizeof(ffi_arg) even for narrow return types; a
    // struct return may fill the whole buffer. load_msrt enforces that no
    // declared struct exceeds FFI_MAX_STRUCT_SIZE (jms_core.h).
    alignas(16) uint8_t retbuf[FFI_MAX_STRUCT_SIZE] = {};
    ffi_cif* plan = &s.cif;
    ffi_cif  var_cif{};
    std::vector<ffi_type*> var_args;
    if (s.sig.variadic) {
        var_args.resize(argc);
        for (uint32_t i = 0; i < argc; ++i)
            var_args[i] = i < s.sig.argc ? s.arg_types[i] : &ffi_type_sint64;
        if (argc > FFI_MAX_ARGS ||
            ffi_prep_cif_var(&var_cif, FFI_DEFAULT_ABI, s.sig.argc, argc,
                             s.ret_type, var_args.data()) != FFI_OK)
            throw JmsError("libffi rejected the variadic call to '" + s.name + "'");
        plan = &var_cif;
    }
    JmsKernel::call(plan, s.address,
                    s.sig.ret.type == FFI_VOID ? nullptr : retbuf,
                    avalue.empty() ? nullptr : avalue.data());
    im.check_foreign_error(s.abi_index);

    const FfiTypeRef& r = s.sig.ret;
    if (r.type == FFI_VOID) return 0;
    if (r.type == FFI_STRUCT) {
        uint32_t idx = im.struct_index_of(r.struct_name);
        uint64_t id  = im.create_box(idx);
        Impl::StructBox& b = im.box_at(id);
        std::memcpy(b.bytes.data(), retbuf, b.bytes.size());
        return static_cast<int64_t>(id);
    }
    return decode_scalar(retbuf, r.type);
}

uint64_t FfiRuntime::bind(int64_t member_value, uint32_t field_index) {
    Impl& im = *impl_;
    const FieldInfo& f = im.field_at(field_index);
    void* member = reinterpret_cast<void*>(static_cast<uintptr_t>(member_value));
    if (!member) throw JmsError("PTR_BIND on a null member address");
    const AbiBridge& bridge = im.abi_at(f.abi_index);
    if (!bridge.ops)
        throw JmsError("no bridge registered for ABI: " + bridge.name);

    IntrusivePtr ip{ member, &f };
    void* object = ip.object_address();          // 7.1 compute_object_address
    uint64_t id  = im.handles.issue(object, f.abi_index);
    JmsMeta& meta = im.side.get_for_external(object, f.abi_index, id);
    meta.handle_id = id;
    im.intrusive[id] = ip;
    return id;
}

int64_t FfiRuntime::read_field(uint64_t handle, uint32_t field_index) {
    Impl& im = *impl_;
    const FieldInfo& f = im.field_at(field_index);
    void* object = im.handles.resolve(handle);
    const AbiBridge& b = im.abi_at(f.abi_index);
    if (!b.ops || !b.ops->get_field || !b.ops->to_jms)
        throw JmsError("no bridge registered for ABI: " + b.name);

    // 9.2: the bridge owns physical addressing. The kernel receives ONLY the
    // address returned by the bridge and never sees a field name or offset.
    void* field_addr = b.ops->get_field(object, &f);
    uint8_t raw[8] = {};
    JmsKernel::load(field_addr, 0, f.width, raw);
    if (JmsMeta* meta = im.side.find(object)) ++meta->access_count;
    return b.ops->to_jms(raw, f.width, f.type);   // 7.2 value conversion
}

void FfiRuntime::store_field(uint64_t handle, uint32_t field_index, int64_t value) {
    Impl& im = *impl_;
    const FieldInfo& f = im.field_at(field_index);
    void* object = im.handles.resolve(handle);
    const AbiBridge& b = im.abi_at(f.abi_index);
    if (!b.ops || !b.ops->get_field || !b.ops->from_jms)
        throw JmsError("no bridge registered for ABI: " + b.name);

    void* field_addr = b.ops->get_field(object, &f);
    uint8_t raw[8] = {};
    b.ops->from_jms(value, raw, f.width, f.type);
    JmsKernel::store(field_addr, 0, f.width, raw);
    if (JmsMeta* meta = im.side.find(object)) ++meta->access_count;
}

int64_t FfiRuntime::query(uint64_t handle, int64_t kind) {
    Impl& im = *impl_;
    void* object = im.handles.resolve(handle);
    switch (static_cast<PtrQuery>(kind)) {
        case PTR_Q_OBJECT: return static_cast<int64_t>(reinterpret_cast<intptr_t>(object));
        case PTR_Q_TYPE:   { JmsMeta* m = im.side.find(object); return m ? m->type_id : 0; }
        case PTR_Q_ACCESS: { JmsMeta* m = im.side.find(object); return m ? m->access_count : 0; }
        case PTR_Q_REFS:   return im.handles.ref_count(handle);
        case PTR_Q_BRIDGE: { JmsMeta* m = im.side.find(object);
                             return m ? static_cast<int64_t>(m->abi_index) : -1; }
        default: throw JmsError("unknown PTR_QUERY kind: " + std::to_string(kind));
    }
}

void FfiRuntime::release(uint64_t handle) {
    Impl& im = *impl_;
    void* object = im.handles.resolve(handle);
    JmsMeta* meta = im.side.find(object);
    uint32_t abi_index = meta ? meta->abi_index : 0;
    if (!im.handles.release(handle)) return;
    const AbiBridge& b = im.abi_at(abi_index);
    im.invoke_release(b, object);                 // 10.4 lifetime boundary
    im.side.erase(object);
    im.intrusive.erase(handle);
}

uint64_t FfiRuntime::box(uint32_t struct_index) { return impl_->create_box(struct_index); }

void FfiRuntime::box_set(uint64_t box_id, uint32_t field_index, int64_t value) {
    Impl& im = *impl_;
    Impl::StructBox& b = im.box_at(box_id);
    const FfiStructDecl& d = im.structs[b.struct_index]->decl;
    if (field_index >= d.fields.size())
        throw JmsError("FFI struct field index out of range");
    const FfiStructField& f = d.fields[field_index];
    const AbiBridge& br = im.abi_at(d.abi_index);
    if (!br.ops || !br.ops->from_jms)
        throw JmsError("no bridge registered for ABI: " + br.name);
    uint32_t width = ffi_type_size(f.type);
    uint8_t raw[8] = {};
    br.ops->from_jms(value, raw, width, f.type);
    JmsKernel::store(b.bytes.data() + f.offset, 0, width, raw);
}

int64_t FfiRuntime::box_get(uint64_t box_id, uint32_t field_index) {
    Impl& im = *impl_;
    Impl::StructBox& b = im.box_at(box_id);
    const FfiStructDecl& d = im.structs[b.struct_index]->decl;
    if (field_index >= d.fields.size())
        throw JmsError("FFI struct field index out of range");
    const FfiStructField& f = d.fields[field_index];
    const AbiBridge& br = im.abi_at(d.abi_index);
    if (!br.ops || !br.ops->to_jms)
        throw JmsError("no bridge registered for ABI: " + br.name);
    uint32_t width = ffi_type_size(f.type);
    uint8_t raw[8] = {};
    JmsKernel::load(b.bytes.data() + f.offset, 0, width, raw);
    return br.ops->to_jms(raw, width, f.type);
}

void FfiRuntime::box_free(uint64_t box_id) {
    if (impl_->boxes.erase(box_id) == 0)
        throw JmsError("invalid or freed FFI struct box");
}

// Whitepaper 10.4: reverse thunks whose target function is known at COMPILE
// time are created once, at load time. IR_FFI_CLOSURE only looks them up.
void FfiRuntime::prepare_static_closures() {
    Impl& im = *impl_;
    for (uint32_t i = 0; i < im.callback_targets.size(); ++i) {
        const int32_t target = im.callback_targets[i];
        if (target < 0 || im.static_closures.count(i)) continue;
        im.static_closures[i] = make_closure(i, static_cast<uint32_t>(target));
    }
}
uint64_t FfiRuntime::static_closure(uint32_t callback_index) const {
    auto it = impl_->static_closures.find(callback_index);
    return it == impl_->static_closures.end() ? 0 : it->second;
}
size_t FfiRuntime::static_closure_count() const {
    return impl_->static_closures.size();
}

uint64_t FfiRuntime::make_closure(uint32_t callback_index, uint32_t jms_func) {
    Impl& im = *impl_;
    if (callback_index >= im.callbacks.size())
        throw JmsError("FFI_CLOSURE callback index out of range");
    if (!im.invoker)
        throw JmsError("no JMS invoker registered for the reverse bridge");
    Impl::CallInfo& cb = im.callbacks[callback_index];
    const AbiBridge& b = im.abi_at(cb.abi_index);
    if (!b.ops) throw JmsError("no bridge registered for ABI: " + b.name);

    void* code = nullptr;
    ffi_closure* cl = static_cast<ffi_closure*>(ffi_closure_alloc(sizeof(ffi_closure), &code));
    if (!cl || !code) throw JmsError("libffi closure allocation failed");
    auto ctx = std::make_unique<Impl::ClosureCtx>();
    ctx->owner    = &im;
    ctx->jms_func = jms_func;
    ctx->sig      = cb.sig;
    ctx->cif      = &cb.cif;
    if (ffi_prep_closure_loc(cl, &cb.cif, &Impl::trampoline, ctx.get(), code) != FFI_OK) {
        ffi_closure_free(cl);
        throw JmsError("libffi rejected the closure signature of '" + cb.name + "'");
    }
    Impl::Closure c;
    c.handle = cl;
    c.code   = code;
    c.ctx    = std::move(ctx);
    uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(code));
    im.closures[key] = std::move(c);
    return key;
}

void FfiRuntime::free_closure(uint64_t trampoline) {
    Impl& im = *impl_;
    // A 10.4 load-time static thunk lives as long as the runtime itself.
    for (const auto& kv : im.static_closures)
        if (kv.second == trampoline) return;
    auto it = im.closures.find(trampoline);
    if (it == im.closures.end()) throw JmsError("invalid or freed FFI closure");
    ffi_closure_free(it->second.handle);
    im.closures.erase(it);
}

std::string FfiRuntime::libffi_version() {
    // ffi_get_version() is a MinGW/Windows libffi extension; the system
    // libffi on Linux/macOS does not export it. FFI_VERSION_STRING is the
    // portable macro provided by both.
#ifdef FFI_VERSION_STRING
    return FFI_VERSION_STRING;
#else
    return "unknown";
#endif
}

// Free functions (not static class members): portable across ABIs. Some
// toolchains give member functions a non-trivial FFI_FN conversion.
namespace {
int32_t ffi_selftest_add(int32_t a, int32_t b) { return a + b; }
double  ffi_selftest_mul(double a, double b) { return a * b; }
} // namespace

bool FfiRuntime::libffi_selftest() {
    ffi_cif cif{};
    ffi_type* at[2] = { &ffi_type_sint32, &ffi_type_sint32 };
    if (ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 2, &ffi_type_sint32, at) != FFI_OK) return false;
    int32_t a = 19, b = 23, out = 0;
    void* av[2] = { &a, &b };
    ffi_call(&cif, FFI_FN(ffi_selftest_add), &out, av);
    if (out != 42) return false;

    ffi_cif fcif{};
    ffi_type* ft[2] = { &ffi_type_double, &ffi_type_double };
    if (ffi_prep_cif(&fcif, FFI_DEFAULT_ABI, 2, &ffi_type_double, ft) != FFI_OK) return false;
    double x = 1.5, y = 2.5, fout = 0;
    void* fv[2] = { &x, &y };
    ffi_call(&fcif, FFI_FN(ffi_selftest_mul), &fout, fv);
    return fout == 3.75;
}

} // namespace jms
