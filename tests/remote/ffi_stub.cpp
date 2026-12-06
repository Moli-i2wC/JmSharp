// Remote-only FFI stub. Wandbox's Linux image has no libffi development
// package, so this file replaces jer/ffi.cpp when uploading the CORE runtime
// (front end + loader + deterministic translator + executor) to a remote
// compiler. It is NEVER part of the local build and never replaces the real
// bridge in the repository build. Only non-FFI examples are exercised there.
#include "jer/ffi.h"

#include <cstring>

namespace jms {

std::string os_exe_dir() { return "."; }
void* os_dlopen(const std::string&, const std::string&, std::string*) { return nullptr; }
void* os_dlsym(void*, const std::string&) { return nullptr; }
void  os_dlclose(void*) {}

void JmsKernel::load(const void* obj, uint32_t offset, uint32_t width, void* out) {
    std::memcpy(out, static_cast<const uint8_t*>(obj) + offset, width);
}
void JmsKernel::store(void* obj, uint32_t offset, uint32_t width, const void* in) {
    std::memcpy(static_cast<uint8_t*>(obj) + offset, in, width);
}
void JmsKernel::call(void*, void*, void*, void**) {}

uint64_t HandleTable::issue(void* target, uint32_t abi_index) {
    const uint64_t id = next_id_++;
    entries_[id] = HandleEntry{ id, target, 1, abi_index };
    return id;
}
void* HandleTable::resolve(uint64_t id) const {
    auto it = entries_.find(id);
    return it == entries_.end() ? nullptr : it->second.target;
}
bool HandleTable::contains(uint64_t id) const { return entries_.count(id) != 0; }
void HandleTable::retain(uint64_t id) { if (entries_.count(id)) ++entries_[id].ref_count; }
bool HandleTable::release(uint64_t id) {
    auto it = entries_.find(id);
    if (it == entries_.end()) return false;
    if (it->second.ref_count) --it->second.ref_count;
    if (!it->second.ref_count) { entries_.erase(it); return true; }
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
    JmsMeta& m = entries_[addr];
    if (!m.handle_id) { m.handle_id = handle_id; m.abi_index = abi_index; }
    return m;
}
JmsMeta* SideTable::find(void* addr) {
    auto it = entries_.find(addr);
    return it == entries_.end() ? nullptr : &it->second;
}
void SideTable::erase(void* addr) { entries_.erase(addr); }

struct FfiRuntime::Impl {
    HandleTable handles;
};
FfiRuntime::FfiRuntime(const std::vector<AbiDecl>&, const std::vector<FfiSymDecl>&,
                       const std::vector<FfiFieldDecl>&, const std::vector<FfiStructDecl>&,
                       const std::vector<FfiCallbackDecl>&, const std::string&)
    : impl_(std::make_unique<Impl>()) {}
FfiRuntime::~FfiRuntime() = default;
void FfiRuntime::set_jms_invoker(JmsInvoker) {}
int64_t FfiRuntime::call(uint32_t, const int64_t*, uint32_t) { throw JmsError("no FFI bridge in remote core check"); }
uint64_t FfiRuntime::bind(int64_t, uint32_t) { throw JmsError("no FFI bridge in remote core check"); }
int64_t FfiRuntime::read_field(uint64_t, uint32_t) { throw JmsError("no FFI bridge in remote core check"); }
void FfiRuntime::store_field(uint64_t, uint32_t, int64_t) { throw JmsError("no FFI bridge in remote core check"); }
int64_t FfiRuntime::query(uint64_t, int64_t) { throw JmsError("no FFI bridge in remote core check"); }
void FfiRuntime::release(uint64_t) {}
uint64_t FfiRuntime::box(uint32_t) { throw JmsError("no FFI bridge in remote core check"); }
void FfiRuntime::box_set(uint64_t, uint32_t, int64_t) {}
int64_t FfiRuntime::box_get(uint64_t, uint32_t) { return 0; }
void FfiRuntime::box_free(uint64_t) {}
void FfiRuntime::prepare_static_closures() {}
uint64_t FfiRuntime::static_closure(uint32_t) const { return 0; }
size_t FfiRuntime::static_closure_count() const { return 0; }
uint64_t FfiRuntime::make_closure(uint32_t, uint32_t) { throw JmsError("no FFI bridge in remote core check"); }
void FfiRuntime::free_closure(uint64_t) {}
HandleTable& FfiRuntime::handles() { return impl_->handles; }
const HandleTable& FfiRuntime::handles() const { return impl_->handles; }
bool FfiRuntime::is_handle(int64_t v) const { return v > 0 && impl_->handles.contains(static_cast<uint64_t>(v)); }
size_t FfiRuntime::live_handles() const { return impl_->handles.live_count(); }
size_t FfiRuntime::side_entries() const { return 0; }
size_t FfiRuntime::live_boxes() const { return 0; }
size_t FfiRuntime::live_closures() const { return 0; }
std::string FfiRuntime::libffi_version() { return "remote-stub"; }
bool FfiRuntime::libffi_selftest() { return true; }

} // namespace jms
