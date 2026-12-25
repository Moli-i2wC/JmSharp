#include "jer/backend_registry.h"
#include "jer/native.h"
#include "jer/runtime.h"
#include "jer/backends/rwx.h"

#include <cstring>

namespace jms {
namespace {

const JmsBackendHost* g_host = nullptr;

JmsBackendInfo make_info() {
    JmsBackendInfo info{};
    info.magic = JMS_BACKEND_ABI_MAGIC;
    info.abi_version = JMS_BACKEND_ABI_VERSION;
    info.ir_protocol_version = JMS_IR_PROTOCOL_VERSION;
    info.flags = 0;   // no instruction selector yet
    std::memcpy(info.platform_id, "RV64", 4);
    std::memcpy(info.platform_fp, riscv_desc().platform_fp.data(), 16);
    info.translator_rev = 0;
    info.name = riscv_desc().name;
    info.subset_name = "no emitter (explicit refusal)";
    info.revision = "r0";
    return info;
}

const JmsBackendInfo kInfo = make_info();

int backend_init(const JmsBackendHost* host) {
    if (!host || host->abi_version != JMS_BACKEND_ABI_VERSION ||
        host->ir_protocol_version != JMS_IR_PROTOCOL_VERSION ||
        host->ir_layout_tag != JMS_IR_LAYOUT_TAG ||
        host->image_layout_tag != JMS_IMAGE_LAYOUT_TAG ||
        host->context_layout_tag != JMS_CONTEXT_LAYOUT_TAG) return 0;
    g_host = host;
    return 1;
}
const JmsBackendInfo* info() { return &kInfo; }
int supports(uint8_t) { return 0; }
int needs_service(uint8_t op) {
    return backend_support::service_opcode(op) ? 1 : 0;
}
int translate(const void*, uint32_t, int, JmsNativeCode*) { return 1; }
void free_code(JmsNativeCode*) {}
int64_t execute(const JmsNativeCode*, void*, void*) {
    if (g_host) g_host->error(g_host->host_ctx, "riscv64 backend has no emitter");
    return 0;
}
int64_t execute_program(const JmsNativeCode* const*, uint32_t, uint32_t,
                        void*, void*, uint32_t) {
    if (g_host) g_host->error(g_host->host_ctx, "riscv64 backend has no emitter");
    return 0;
}
int selftest() { return 1; }

const JmsBackendVTable kVTable = {
    &backend_init, &info, &supports, &needs_service,
    &translate, &free_code, &execute, &execute_program, &selftest
};

#ifndef JMS_BACKEND_DSO
struct Registrar {
    Registrar() { jms_backend_register_v1(&kVTable); }
} registrar;
#endif

} // namespace
} // namespace jms

#ifdef JMS_BACKEND_DSO
extern "C" JMS_BACKEND_EXPORT const jms::JmsBackendVTable* jms_backend_entry(
    uint32_t abi_version, uint32_t ir_protocol_version) {
    if (abi_version != jms::JMS_BACKEND_ABI_VERSION ||
        ir_protocol_version != jms::JMS_IR_PROTOCOL_VERSION) return nullptr;
    return &jms::kVTable;
}
#endif

extern "C" void jms_backend_link_riscv() {}
