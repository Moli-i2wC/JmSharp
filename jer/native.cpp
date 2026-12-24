#include "jer/native.h"
#include "jer/runtime.h"
#include "jer/backend_registry.h"

#include <cstring>
#include <filesystem>
#include <fstream>

namespace jms {
namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// JER core facade: protocol + cache only. All instruction selection, code
// linking, W^X execution, and encoder self-tests live in the registered C ABI
// v1 backend plugins (jer/backends/*). Zero per-instruction dispatch overhead:
// the vtable is consulted once per translation and once per program launch.
// ---------------------------------------------------------------------------
namespace {

const JmsBackendVTable* active_backend(const PlatformDesc& p) {
    const JmsBackendVTable* vt = backend_for_platform(p);
    if (!vt)
        throw JmsError("no JER backend plugin registered for platform " +
                       std::string(p.name));
    return vt;
}

JmsNativeCode view_of(const NativeFunction& nf, std::vector<JmsCallPatch>& patches) {
    JmsNativeCode c{};
    c.code = const_cast<uint8_t*>(nf.code.data());
    c.code_size = static_cast<uint32_t>(nf.code.size());
    c.frame_size = nf.frame_size;
    c.frame_slots = nf.frame_slots;
    c.hash = nf.hash;
    patches.reserve(nf.call_patches.size());
    for (const auto& cp : nf.call_patches)
        patches.push_back({static_cast<uint32_t>(cp.first), cp.second});
    c.patches = patches.data();
    c.patch_count = static_cast<uint32_t>(patches.size());
    return c;
}

} // namespace

bool Translator::supports_opcode(uint8_t op, const PlatformDesc& p) {
    const JmsBackendVTable* vt = backend_for_platform(p);
    return vt ? vt->supports_opcode(op) != 0 : false;
}
bool Translator::needs_service(uint8_t op, const PlatformDesc& p) {
    const JmsBackendVTable* vt = backend_for_platform(p);
    return vt ? vt->needs_service(op) != 0 : false;
}
const char* Translator::subset_name(const PlatformDesc& p) {
    const JmsBackendVTable* vt = backend_for_platform(p);
    return vt ? vt->info()->subset_name : "no backend plugin";
}
const char* Translator::revision(const PlatformDesc& p) {
    const JmsBackendVTable* vt = backend_for_platform(p);
    return vt ? vt->info()->revision : "r0";
}

std::unique_ptr<NativeFunction> Translator::translate(const LoadedMsrt& m,
                                                      uint32_t func_index,
                                                      bool is_entry) const {
    // Platform descriptors declare whether their emitter is enabled at all
    // (e.g. arm64 opt-in via JMS_ARM64_EMITTER, riscv has no emitter).
    if (!p_.has_emitter) return nullptr;
    const JmsBackendVTable* vt = active_backend(p_);
    JmsNativeCode out{};
    int rc;
    try {
        rc = vt->translate(&m, func_index, is_entry ? 1 : 0, &out);
    } catch (...) {
        vt->free_code(&out);
        throw;
    }
    if (rc != 0) {
        vt->free_code(&out);
        return nullptr;   // 1 = unsupported subset, 2 = reported plugin error
    }
    std::unique_ptr<NativeFunction> nf;
    try {
        nf = std::make_unique<NativeFunction>();
        nf->func_index = func_index;
        if (out.code && out.code_size)
            nf->code.assign(out.code, out.code + out.code_size);
        nf->frame_size = out.frame_size;
        nf->frame_slots = out.frame_slots;
        nf->hash = out.hash;
        nf->call_patches.reserve(out.patch_count);
        for (uint32_t i = 0; i < out.patch_count; ++i)
            nf->call_patches.emplace_back(out.patches[i].at,
                                          out.patches[i].callee);
    } catch (...) {
        vt->free_code(&out);
        throw;
    }
    vt->free_code(&out);
    return nf;
}

int64_t Executor::execute(const NativeFunction& fn, JmsContext* ctx,
                          void* frame_base, const PlatformDesc& p) {
    const JmsBackendVTable* vt = active_backend(p);
    std::vector<JmsCallPatch> patches;
    const JmsNativeCode view = view_of(fn, patches);
    return vt->execute(&view, ctx, frame_base);
}

int64_t Executor::execute_program(const std::vector<const NativeFunction*>& funcs,
                                  uint32_t entry_index, JmsContext* ctx,
                                  void* frame_base, uint32_t frame_stride,
                                  const PlatformDesc& p) {
    const JmsBackendVTable* vt = active_backend(p);
    std::vector<JmsNativeCode> views(funcs.size());
    std::vector<std::vector<JmsCallPatch>> patch_lists(funcs.size());
    std::vector<const JmsNativeCode*> ptrs(funcs.size(), nullptr);
    for (size_t i = 0; i < funcs.size(); ++i) {
        if (!funcs[i]) continue;
        views[i] = view_of(*funcs[i], patch_lists[i]);
        ptrs[i] = &views[i];
    }
    return vt->execute_program(ptrs.data(), static_cast<uint32_t>(ptrs.size()),
                               entry_index, ctx, frame_base, frame_stride);
}

// native_code_hash lives in backend_support (jer/backends/rwx.cpp) so backend
// plugins can link without pulling in the JER core facade.

// ---------------------------------------------------------------------------
// 3.6 / appendix B.2 .ump cache (IR-protocol level, backend-neutral)
// ---------------------------------------------------------------------------
uint32_t UmpCache::checksum(const std::vector<uint8_t>& code) {
    uint32_t h = 2166136261u;
    for (uint8_t b : code) { h ^= b; h *= 16777619u; }
    return h;
}
UmpCache::UmpCache(std::string runtime_dir, const PlatformDesc& p)
    : dir_(std::move(runtime_dir)), p_(p) {}
std::string UmpCache::path_for(uint64_t msrt_hash, uint32_t func_index) const {
    return (fs::path(dir_) / "ump" /
            (fingerprint_hex(p_) + "-" + std::string(Translator::revision(p_)) +
             "-" + hex64(msrt_hash) + "-" + std::to_string(func_index) +
             ".ump")).string();
}
bool UmpCache::save(const std::string& path, const NativeFunction& fn,
                    uint64_t msrt_hash) const {
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    std::ofstream out(path, std::ios::binary);
    if (!out) return false;
    UmpHeader h{};
    std::memcpy(h.magic, "UMP\0", 4);
    h.version = 2;
    std::memcpy(h.platform, p_.platform_fp.data(), 16);
    h.msrt_hash = msrt_hash;
    h.code_size = static_cast<uint32_t>(fn.code.size());
    h.checksum = checksum(fn.code);
    out.write(reinterpret_cast<const char*>(&h), sizeof(h));
    out.write(reinterpret_cast<const char*>(fn.code.data()),
              static_cast<std::streamsize>(fn.code.size()));
    return static_cast<bool>(out);
}
std::unique_ptr<NativeFunction> UmpCache::load(const std::string& path,
                                               uint64_t msrt_hash) const {
    std::ifstream in(path, std::ios::binary);
    if (!in) return nullptr;
    UmpHeader h{};
    in.read(reinterpret_cast<char*>(&h), sizeof(h));
    if (!in || std::memcmp(h.magic, "UMP\0", 4) != 0 || h.version != 2 ||
        std::memcmp(h.platform, p_.platform_fp.data(), 16) != 0 ||
        h.msrt_hash != msrt_hash || h.code_size > (1u << 24)) return nullptr;
    std::vector<uint8_t> code(h.code_size);
    if (h.code_size) in.read(reinterpret_cast<char*>(code.data()), h.code_size);
    if (!in || checksum(code) != h.checksum) return nullptr;
    auto nf = std::make_unique<NativeFunction>();
    nf->code = std::move(code);
    nf->frame_size = 0;      // recomputed by the caller
    nf->hash = native_code_hash(nf->code);
    // Inline CALL needs rel32 patch data that the 2.0 cache header does not
    // carry; functions with CALL are simply retranslated (cheap and exact).
    return nf;
}

} // namespace jms
