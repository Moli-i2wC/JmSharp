#include "jer/backends/rwx.h"
#include "jer/runtime.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace jms {
namespace backend_support {

// 3.3 inline CALL: all frames live in one area and are addressed in layers
// via the frame-base register, so recursion never overwrites a caller's slots.
uint32_t frame_stride(const LoadedMsrt& m) {
    uint32_t mx = 8;
    for (const auto& f : m.functions)
        mx = std::max(mx, std::max<uint32_t>(f.spill_count, 1) * 8u);
    return (mx + 7u) & ~7u;
}

bool service_opcode(uint8_t op) {
    // Effects outside the register file: pool, logic stack, ABI boundary,
    // call frames, checked division and memory LOAD/STORE. These use the
    // error-code service protocol (never a C++ exception across the call).
    switch (op) {
        case IR_LOAD: case IR_STORE: case IR_DIV: case IR_MOD: case IR_ALEN:
        case IR_STACK_LOAD: case IR_STACK_STORE: case IR_STACK_AREA:
        case IR_ADDR_OF: case IR_POOL_ADDR: case IR_ADDR_LOAD:
        case IR_ADDR_STORE: case IR_STORE_BYTE: case IR_ENV:
        case IR_TABLE_ADD:
        case IR_CALL: case IR_DISPATCH:
        case IR_POOL_ALLOC: case IR_POOL_FREE: case IR_POOL_EVAL:
        case IR_FREE:
        case IR_LOGIC_PUSH: case IR_LOGIC_POP: case IR_LOGIC_AND:
        case IR_LOGIC_OR: case IR_LOGIC_NOT:
        case IR_LOGIC_SCOPE_PUSH: case IR_LOGIC_SCOPE_POP:
        case IR_FFI_CALL: case IR_PTR_BIND: case IR_PTR_FIELD:
        case IR_PTR_STORE: case IR_PTR_QUERY: case IR_PTR_RELEASE:
        case IR_FFI_CLOSURE: case IR_FFI_CB_FREE:
        case IR_FFI_BOX: case IR_FFI_BOX_SET: case IR_FFI_BOX_GET:
        case IR_FFI_BOX_FREE:
        case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV:
        case IR_FCMP:
        case IR_STR_FMT: case IR_STR_APPEND: case IR_PRINT: case IR_STRLEN:
        case IR_STR_CMP: case IR_READ: case IR_STR_CONCAT:
        case IR_ARGC: case IR_ARGV: case IR_STR_LIT: case IR_CHANGE_SET:
        case IR_FULL_ADD: case IR_FULL_SUB: case IR_FULL_MUL:
        case IR_FULL_DIV: case IR_FULL_CMP:
        case IR_FULL_FROM_F64: case IR_FULL_TO_F64:
        case IR_F32_ADD: case IR_F32_SUB: case IR_F32_MUL: case IR_F32_DIV:
        case IR_F32_CMP: case IR_F32_FROM_F64: case IR_F32_TO_F64:
        case IR_FNEG: case IR_FULL_NEG:
        case IR_I2F64: case IR_F64_TO_I:
        case IR_I2FULL: case IR_FULL_TO_I:
            return true;
        default:
            return false;
    }
}

int64_t runtime_result(JmsContext* ctx) {
    if (ctx->error != 0) {
        std::string msg;
        if (ctx->error == 1) msg = "step limit exceeded (possible infinite loop)";
        else if (ctx->last_error && ctx->service_self) {
            const char* s = ctx->last_error(ctx->service_self);
            msg = (s && *s) ? s : "runtime service stub reported an error";
        } else msg = "translated execution reported a runtime error";
        throw JmsError(msg);
    }
    return ctx->result;
}

int64_t execute_rwx(const uint8_t* code, size_t size, size_t entry_offset,
                    void* ctx, void* frame_base, const JmsBackendHost* host,
                    const uint32_t* func_offsets, uint32_t func_count,
                    void** code_addrs) {
    if (!ctx || !code || size == 0 || entry_offset >= size) return 0;
    try {
#ifdef _WIN32
        void* mem = VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!mem) throw JmsError("executor: cannot allocate RW code page");
        std::memcpy(mem, code, size);
        DWORD old = 0;
        if (!VirtualProtect(mem, size, PAGE_EXECUTE_READ, &old)) {
            VirtualFree(mem, 0, MEM_RELEASE);
            throw JmsError("executor: RW->RX switch failed");
        }
        // No-op on x86, required on Windows ARM64 (split D/I caches).
        FlushInstructionCache(GetCurrentProcess(), mem, size);
#else
        long ps = sysconf(_SC_PAGESIZE);
        size_t mapped = ((size + ps - 1) / ps) * ps;
        void* mem = mmap(nullptr, mapped, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mem == MAP_FAILED) throw JmsError("executor: cannot allocate RW code page");
        std::memcpy(mem, code, size);
        if (mprotect(mem, mapped, PROT_READ | PROT_EXEC) != 0) {
            munmap(mem, mapped);
            throw JmsError("executor: RW->RX switch failed");
        }
        // ARM64 has a split D/I cache: freshly written instructions can stay in
        // D-cache and the I-cache may fetch stale bytes after RW->RX. GCC/Clang
        // emit a no-op on x86 and the required icache invalidate on AArch64.
#if defined(__GNUC__) || defined(__clang__)
        __builtin___clear_cache(static_cast<char*>(mem),
                                static_cast<char*>(mem) + size);
#endif
#endif
        // 3.3 inline IR_DISPATCH: publish the absolute entry address of every
        // function in the linked code page before entering native code.
        if (func_offsets && code_addrs) {
            for (uint32_t i = 0; i < func_count; ++i)
                code_addrs[i] = static_cast<uint8_t*>(mem) + func_offsets[i];
        }
        using EntryFn = int64_t (*)(JmsContext*, void*);
        EntryFn entry = reinterpret_cast<EntryFn>(
            static_cast<uint8_t*>(mem) + entry_offset);
        (void)entry(static_cast<JmsContext*>(ctx), frame_base);
#ifdef _WIN32
        VirtualFree(mem, 0, MEM_RELEASE);
#else
        munmap(mem, mapped);
#endif
        return runtime_result(static_cast<JmsContext*>(ctx));
    } catch (const JmsError& e) {
        if (host && host->error) host->error(host->host_ctx, e.what());
        return 0;
    } catch (...) {
        if (host && host->error)
            host->error(host->host_ctx, "backend executor failed");
        return 0;
    }
}

} // namespace backend_support

uint64_t native_code_hash(const std::vector<uint8_t>& code) {
    uint64_t h = 14695981039346656037ull;
    for (uint8_t b : code) { h ^= b; h *= 1099511628211ull; }
    return h;
}

} // namespace jms
