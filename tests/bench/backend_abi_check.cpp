// Frozen-ABI negotiation test for JER backend plugins.
// Builds WITHOUT any backend plugin linked: registry.cpp's link anchors are
// compiled out, so this exercises pure version handshake and strict refusal.
#include "jer/backend_registry.h"
#include "jer/native.h"
#include "jer/runtime.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

using namespace jms;

static int g_init_calls = 0;
static JmsBackendInfo g_info{};

static int init_ok(const JmsBackendHost* h) {
    ++g_init_calls;
    return (h && h->abi_version == JMS_BACKEND_ABI_VERSION &&
            h->ir_protocol_version == JMS_IR_PROTOCOL_VERSION &&
            h->ir_layout_tag == JMS_IR_LAYOUT_TAG &&
            h->image_layout_tag == JMS_IMAGE_LAYOUT_TAG &&
            h->context_layout_tag == JMS_CONTEXT_LAYOUT_TAG) ? 1 : 0;
}
static const JmsBackendInfo* info() { return &g_info; }
static int yes(uint8_t) { return 1; }
static int no(uint8_t) { return 0; }
static int translate(const void*, uint32_t, int, JmsNativeCode*) { return 1; }
static void free_code(JmsNativeCode*) {}
static int64_t execute(const JmsNativeCode*, void*, void*) { return 0; }
static int64_t execute_program(const JmsNativeCode* const*, uint32_t, uint32_t,
                               void*, void*, uint32_t) { return 0; }
static int selftest() { return 1; }

static JmsBackendVTable make_vtable() {
    JmsBackendVTable vt{};
    vt.init = &init_ok;
    vt.info = &info;
    vt.supports_opcode = &yes;
    vt.needs_service = &no;
    vt.translate = &translate;
    vt.free_code = &free_code;
    vt.execute = &execute;
    vt.execute_program = &execute_program;
    vt.selftest = &selftest;
    return vt;
}

static bool expect_refusal(const JmsBackendVTable& vt, const char* needle) {
    try {
        jms_backend_register_v1(&vt);
    } catch (const JmsError& e) {
        return std::string(e.what()).find(needle) != std::string::npos;
    }
    return false;
}

// Dynamic-plugin path: the DSO exports jms_backend_entry(abi, ir). The entry
// must refuse any version mismatch (nullptr) and accept the pinned pair.
static int check_dynamic_plugin(const char* path) {
#ifdef _WIN32
    HMODULE h = LoadLibraryA(path);
    if (!h) { std::cerr << "cannot load plugin: " << path << "\n"; return 20; }
    void* sym = reinterpret_cast<void*>(GetProcAddress(h, "jms_backend_entry"));
#else
    void* h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) { std::cerr << "cannot load plugin: " << path << "\n"; return 20; }
    void* sym = dlsym(h, "jms_backend_entry");
#endif
    if (!sym) { std::cerr << "plugin missing jms_backend_entry\n"; return 21; }
    auto entry = reinterpret_cast<JmsBackendEntryFn>(sym);
    if (entry(JMS_BACKEND_ABI_VERSION + 1, JMS_IR_PROTOCOL_VERSION) != nullptr)
        return 22;
    if (entry(JMS_BACKEND_ABI_VERSION, JMS_IR_PROTOCOL_VERSION + 1) != nullptr)
        return 23;
    const JmsBackendVTable* vt = backend_load(path);
    if (!vt) return 24;
    const JmsBackendInfo* in = vt->info();
    if (in->abi_version != JMS_BACKEND_ABI_VERSION ||
        in->ir_protocol_version != JMS_IR_PROTOCOL_VERSION) return 25;
    PlatformDesc p = current_platform();
    std::memcpy(p.platform_fp.data(), in->platform_fp, 16);
    if (backend_for_platform(p) != vt) return 26;
    if (!backend_selftest_all()) return 27;
    std::cout << "dynamic plugin " << in->platform_id << " loaded: "
              << in->name << " (rev " << in->revision << ")\n";
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1) return check_dynamic_plugin(argv[1]);
    g_info = JmsBackendInfo{};
    g_info.magic = JMS_BACKEND_ABI_MAGIC;
    g_info.abi_version = JMS_BACKEND_ABI_VERSION;
    g_info.ir_protocol_version = JMS_IR_PROTOCOL_VERSION;
    std::memcpy(g_info.platform_id, "TST_", 4);
    g_info.name = "contract-test";
    g_info.revision = "r0";
    g_info.translator_rev = 0;

    JmsBackendVTable vt = make_vtable();

    if (JMS_IR_PROTOCOL_VERSION != 6 || JMS_BACKEND_ABI_VERSION != 1) {
        std::cerr << "backend ABI/protocol constants drifted\n";
        return 1;
    }
    // Version/magic mismatches must be refused BEFORE init() is called.
    const int before = g_init_calls;
    JmsBackendInfo saved = g_info;
    g_info.abi_version = JMS_BACKEND_ABI_VERSION + 1;
    if (!expect_refusal(vt, "ABI version mismatch")) return 2;
    g_info = saved; g_info.ir_protocol_version = JMS_IR_PROTOCOL_VERSION + 1;
    if (!expect_refusal(vt, "IR protocol mismatch")) return 3;
    g_info = saved; g_info.magic = 0;
    if (!expect_refusal(vt, "bad magic")) return 4;
    g_info = saved;
    if (g_init_calls != before) { std::cerr << "init called on bad plugin\n"; return 5; }

    JmsBackendVTable incomplete = vt;
    incomplete.selftest = nullptr;
    if (!expect_refusal(incomplete, "incomplete vtable")) return 6;

    // Valid vtable registers and is discoverable by its platform fingerprint.
    jms_backend_register_v1(&vt);
    if (g_init_calls != before + 1) return 7;
    if (registered_backends().size() != 1) return 8;
    PlatformDesc p = current_platform();
    std::memcpy(p.platform_fp.data(), g_info.platform_fp, 16);
    if (backend_for_platform(p) != &vt) return 9;
    if (!backend_selftest_all()) return 10;

    // Layout-fingerprint refusal: silent struct drift must break the handshake
    // even when the manual version constants still match.
    JmsBackendHost probe{};
    probe.abi_version = JMS_BACKEND_ABI_VERSION;
    probe.ir_protocol_version = JMS_IR_PROTOCOL_VERSION;
    probe.ir_layout_tag = JMS_IR_LAYOUT_TAG;
    probe.image_layout_tag = JMS_IMAGE_LAYOUT_TAG;
    probe.context_layout_tag = JMS_CONTEXT_LAYOUT_TAG;
    if (!vt.init(&probe)) return 11;
    probe.ir_layout_tag ^= 1;
    if (vt.init(&probe)) return 12;
    probe.ir_layout_tag = JMS_IR_LAYOUT_TAG;
    probe.image_layout_tag ^= 1;
    if (vt.init(&probe)) return 13;
    probe.image_layout_tag = JMS_IMAGE_LAYOUT_TAG;
    probe.context_layout_tag ^= 1;
    if (vt.init(&probe)) return 14;

    std::cout << "backend ABI v1 / IR protocol v" << JMS_IR_PROTOCOL_VERSION
              << " / layout tags " << std::hex << JMS_IR_LAYOUT_TAG << ":"
              << JMS_IMAGE_LAYOUT_TAG << ":" << JMS_CONTEXT_LAYOUT_TAG
              << std::dec << " handshake OK\n";
    return 0;
}
