#pragma once
// Internal support shared by JER backend plugins (not part of the C ABI).
#include "jer/backend_api.h"
#include "jer/native.h"

#include <cstddef>
#include <cstdint>

namespace jms {
struct LoadedMsrt;

namespace backend_support {

// Shared context/frame protocol constants used by every backend plugin.
constexpr int32_t SLOT_BYTES = 8;
constexpr int32_t kRegOff = static_cast<int32_t>(offsetof(NativeContext, regs));
uint32_t frame_stride(const LoadedMsrt& m);

// Shared opcode -> service-stub classification. Both x86-64 and AArch64
// backends route the same IR opcodes through the fixed service site.
bool service_opcode(uint8_t op);

// RW -> RX one-way code page (W^X), icache flush, call, unmap. Never lets a
// C++ exception escape: failures are reported through host->error.
int64_t execute_rwx(const uint8_t* code, size_t size, size_t entry_offset,
                    void* ctx, void* frame_base, const JmsBackendHost* host,
                    const uint32_t* func_offsets = nullptr,
                    uint32_t func_count = 0,
                    void** code_addrs = nullptr);

// Shared error translation for ctx->error (step limit / service stub).
int64_t runtime_result(JmsContext* ctx);

} // namespace backend_support
} // namespace jms
