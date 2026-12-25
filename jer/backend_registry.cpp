#include "jer/backend_registry.h"
#include "jer/native.h"
#include "jer/runtime.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace jms {
namespace {

struct Entry {
    const JmsBackendVTable* vt;
    std::string platform_id;
};

std::vector<Entry>& registry() {
    static std::vector<Entry> r;
    return r;
}

void host_error(void* /*host_ctx*/, const char* message) {
    throw JmsError(message ? message : "backend plugin reported an error");
}

const JmsBackendHost& host_api() {
    static const JmsBackendHost h = {
        JMS_BACKEND_ABI_VERSION, JMS_IR_PROTOCOL_VERSION,
        JMS_IR_LAYOUT_TAG, JMS_IMAGE_LAYOUT_TAG, JMS_CONTEXT_LAYOUT_TAG,
        &host_error, nullptr
    };
    return h;
}

bool vtable_complete(const JmsBackendVTable* vt) {
    return vt && vt->init && vt->info && vt->supports_opcode &&
           vt->needs_service && vt->translate && vt->free_code &&
           vt->execute && vt->execute_program && vt->selftest;
}

// Static-library link anchors: referencing one symbol from each compiled-in
// backend forces the linker to keep its object file (and therefore its static
// registrar) without relying on --whole-archive / /WHOLEARCHIVE.
extern "C" {
#ifdef JMS_HAS_BACKEND_X64
void jms_backend_link_x64();
#endif
#ifdef JMS_HAS_BACKEND_ARM64
void jms_backend_link_arm64();
#endif
#ifdef JMS_HAS_BACKEND_RISCV
void jms_backend_link_riscv();
#endif
}

void force_link_backends() {
    static bool done = false;
    if (done) return;
    done = true;
#ifdef JMS_HAS_BACKEND_X64
    jms_backend_link_x64();
#endif
#ifdef JMS_HAS_BACKEND_ARM64
    jms_backend_link_arm64();
#endif
#ifdef JMS_HAS_BACKEND_RISCV
    jms_backend_link_riscv();
#endif
}

// Optional runtime plugin discovery. An explicit JMS_BACKEND_PLUGIN takes
// priority over statically linked backends and fails loudly if the library is
// missing or refuses the ABI/IR/layout handshake; JMS_BACKEND_DIR is a
// best-effort scan for additional platform plugins.
void try_load_dynamic_plugins() {
    static bool tried = false;
    if (tried) return;
    tried = true;
    if (const char* one = std::getenv("JMS_BACKEND_PLUGIN")) {
        if (*one) {
            const JmsBackendVTable* vt = backend_load(one, true);
            if (!vt)
                throw JmsError("JMS_BACKEND_PLUGIN version handshake refused: " +
                               std::string(one));
            return;
        }
    }
    const char* dir = std::getenv("JMS_BACKEND_DIR");
    if (!dir || !*dir) return;
    const char* names[] = {"jms_backend_x64", "jms_backend_arm64",
                           "jms_backend_riscv"};
    for (const char* n : names) {
        std::string path;
#ifdef _WIN32
        path = std::string(dir) + "\\" + n + ".dll";
#elif defined(__APPLE__)
        path = std::string(dir) + "/lib" + n + ".dylib";
#else
        path = std::string(dir) + "/lib" + n + ".so";
#endif
        try {
            (void)backend_load(path);
        } catch (const JmsError&) {
            // Missing/incompatible plugin: keep scanning the next candidate.
        }
    }
}

} // namespace

void backend_register(const JmsBackendVTable* vt, bool front) {
    if (!vtable_complete(vt))
        throw JmsError("backend ABI v1: incomplete vtable");
    const JmsBackendInfo* info = vt->info();
    if (!info)
        throw JmsError("backend ABI v1: missing descriptor");
    if (info->magic != JMS_BACKEND_ABI_MAGIC)
        throw JmsError("backend ABI v1: bad magic");
    if (info->abi_version != JMS_BACKEND_ABI_VERSION)
        throw JmsError("backend ABI v1: ABI version mismatch (plugin=" +
                       std::to_string(info->abi_version) + ", host=" +
                       std::to_string(JMS_BACKEND_ABI_VERSION) + ")");
    if (info->ir_protocol_version != JMS_IR_PROTOCOL_VERSION)
        throw JmsError("backend ABI v1: IR protocol mismatch (plugin=" +
                       std::to_string(info->ir_protocol_version) + ", host=" +
                       std::to_string(JMS_IR_PROTOCOL_VERSION) + ")");
    if (!vt->init(&host_api()))
        throw JmsError("backend ABI v1: handshake refused by plugin");
    for (const auto& e : registry())
        if (e.vt == vt) return;
    std::string pid;
    for (char c : info->platform_id) {
        if (!c) break;
        pid += c;
    }
    Entry entry{vt, pid};
    if (front) registry().insert(registry().begin(), entry);
    else registry().push_back(entry);
}

const JmsBackendVTable* backend_for_platform(const PlatformDesc& p) {
    force_link_backends();
    try_load_dynamic_plugins();
    for (const auto& e : registry()) {
        const JmsBackendInfo* info = e.vt->info();
        if (std::memcmp(info->platform_fp, p.platform_fp.data(), 16) == 0)
            return e.vt;
    }
    return nullptr;
}

std::vector<const JmsBackendInfo*> registered_backends() {
    force_link_backends();
    try_load_dynamic_plugins();
    std::vector<const JmsBackendInfo*> out;
    for (const auto& e : registry()) out.push_back(e.vt->info());
    return out;
}

const JmsBackendVTable* backend_load(const std::string& path, bool front) {
#ifdef _WIN32
    HMODULE h = LoadLibraryA(path.c_str());
    if (!h) throw JmsError("backend load failed: " + path);
    void* sym = reinterpret_cast<void*>(
        GetProcAddress(h, "jms_backend_entry"));
    auto fn = reinterpret_cast<JmsBackendEntryFn>(sym);
#else
    void* h = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        // dlerror() must be consumed exactly once: the second call returns
        // NULL, and adding NULL to std::string segfaults on glibc/libstdc++.
        const char* derr = dlerror();
        throw JmsError("backend load failed: " + path +
                       (derr ? std::string(": ") + derr : ""));
    }
    auto fn = reinterpret_cast<JmsBackendEntryFn>(
        dlsym(h, "jms_backend_entry"));
#endif
    if (!fn) throw JmsError("backend has no jms_backend_entry: " + path);
    const JmsBackendVTable* vt = fn(JMS_BACKEND_ABI_VERSION,
                                    JMS_IR_PROTOCOL_VERSION);
    if (!vt) return nullptr;   // explicit version refusal, not a load error
    backend_register(vt, front);
    return vt;
}

bool backend_selftest_all() {
    force_link_backends();
    try_load_dynamic_plugins();
    const auto& r = registry();
    if (r.empty()) return false;
    for (const auto& e : r)
        if (!e.vt->selftest()) return false;
    return true;
}

} // namespace jms

extern "C" void jms_backend_register_v1(const jms::JmsBackendVTable* vt) {
    jms::backend_register(vt);
}
