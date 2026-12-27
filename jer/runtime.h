#pragma once
#include "common/jms_core.h"
#include "jer/filesys.h"
#include "jer/ffi.h"
#include "jer/native.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <map>

namespace jms {

class ReadOnlyImage;   // 3.2: OS-level read-only mapping, defined in runtime.cpp
struct FunctionObject { uint32_t index = 0; };   // 3.1 dispatch handle

// ---------------------------------------------------------------------------
// Loaded image. The OS-mapped image is read-only and is never written to.
// Placeholder resolution writes only into `functions[].insts` (the work copy),
// which is the interpreter-side realization of INV-2.
// ---------------------------------------------------------------------------
struct LoadedFunction {
    std::string         name;
    std::vector<IRInst> insts;
    std::vector<Scope>  scopes;
    uint32_t reg_count      = PUBLIC_REG_BUDGET;
    uint32_t spill_count    = 0;
    uint32_t file_inst_base = 0;   // absolute byte offset of insts[0] in the file
};
struct LoadedPlaceholder {
    uint32_t offset;
    uint8_t  kind;
    uint8_t  stage;
    int64_t  value;
    uint32_t func_index;
    uint32_t inst_index;
};
// 2.8 / 4.6: an RS_RUNTIME placeholder is NEVER patched into the IR. It is
// instead bound to a writable dispatch slot at load time.
struct ExportEntry {
    std::string name;
    uint32_t    index = 0;
};

struct LoadedMsrt {
    MsrtHeader header{};
    std::vector<LoadedFunction>    functions;
    std::vector<LoadedPlaceholder> placeholders;
    std::vector<AbiDecl>           abis;
    std::vector<ChangeSpec>        changes;
    std::vector<RuntimeSlotSpec>   runtime_slots;
    std::vector<FfiSymDecl>        ffi_syms;
    std::vector<FfiFieldDecl>      ffi_fields;
    std::vector<FfiStructDecl>     ffi_structs;
    std::vector<FfiCallbackDecl>   ffi_callbacks;
    std::vector<HookDecl>          hooks;      // @edit / @add, v3+
    std::vector<SigDecl>           sigs;       // v4
    std::vector<LogicDecl>         logic;      // v4
    ModuleDecl                     module;     // v5
    std::string                    feature_text; // human form of module.features
    // "IR + package name": origin id -> qualified name / line, read from the
    // image's origin table (FLAG_ORIGIN_TABLE). Index 0 means "no origin".
    std::vector<Origin>            origins;
    // Class descriptions: never read from the IR file (it does not carry
    // them), always attached from the bundle's `classes/*.cls`.
    std::vector<ClassDesc>         classes;
    uint32_t                       class_layout_hash = 0;
    bool                           has_class_layout = false;
    std::vector<ExportEntry>       exports;    // v6 export directory
    std::vector<ChangeSetSpec>     change_sets; // v6 $load/$unload
    uint32_t                       meta_init = 0xFFFFFFFF;  // v6 label hook
    std::vector<uint8_t>           data;       // v6 read-only data section
    std::vector<ImportDecl>        imports;    // v5
    // Build-time platform fingerprint (FLAG_PLATFORM_FP), empty if none.
    std::array<uint8_t, 16>        platform_fp{};
    bool                           has_platform_fp = false;
    // 3.2 / INV-2: the file is mapped read-only by the OS. `image_bytes` is
    // a view into that mapping; no writable copy of the image exists.
    std::shared_ptr<ReadOnlyImage> image;
    mutable const uint8_t*         image_bytes = nullptr;
    size_t                         image_size = 0;
    // Selftest-only writable shadow used to inject an image mutation while
    // the real view stays OS-read-only. Empty during normal execution.
    mutable std::shared_ptr<std::vector<uint8_t>> shadow;
    std::string                    path;
};

LoadedMsrt  load_msrt(const std::string& path);   // throws JmsError
// Same parse, from bytes the caller owns: no filesystem round trip.
LoadedMsrt  load_msrt_bytes(std::vector<uint8_t> bytes, const std::string& name);
std::string dump_msrt(const LoadedMsrt& m);
// Selftest-only helpers for the INV-2 guard: temporarily toggle the
// protection of the OS-mapped read-only image. Never used during execution.
uint8_t debug_flip_image_byte(const LoadedMsrt& m, size_t off);
void    debug_restore_image_byte(const LoadedMsrt& m, size_t off, uint8_t old);

// C++-level assertions for the 4.6 dispatch-slot protocol and the 5.1
// six-level pool. Exposed through `jms selftest` so the regression suite can
// check protocols that have no dedicated IR opcode.
bool spec_protocol_selftest();

// ---------------------------------------------------------------------------
// Minimal runtime pieces
// ---------------------------------------------------------------------------
class LogicStack {
public:
    void    push(int64_t v);
    int64_t pop();
    void    logic_and();
    void    logic_or();
    void    logic_not();
    void    scope_push();
    void    scope_pop();
    void    set_short_circuit(bool v) { sc_ = v; }
    bool    short_circuit() const { return sc_; }
    void    clear();
private:
    std::vector<int64_t> data_;
    std::vector<bool>    sc_frames_;
    bool                 sc_ = false;
};

// Whitepaper 5.1–5.7: six residency/locality levels plus the stage-3
// mechanisms. A level hint is a suggestion; the runtime degrades when needed.
// 5.2 eval is a SINK tendency (0 hot -> 100 cold); 5.3 2-Base decides whether
// a full IntrusiveToken is worth keeping; 5.7 migration happens only inside a
// safepoint critical section, and external ABI references are always handle
// IDs (7.3), so on_migrate is the only external rewrite needed.
class HandleTable;   // 7.3, defined in ffi.h

class MemoryPool {
public:
    // Two residency states. RAM is the only executable state and, like C++,
    // is never moved or compacted. FLASH is storage: `$Core::GC` demotes cold,
    // long-resident data there and loads it back on access.
    enum State : uint8_t { RAM = 0, FLASH = 1 };

    struct Block {
        // Payload lives in the pool ARENA, not in its own heap block: one
        // contiguous region means neighbour allocations share cache lines, and
        // a LOAD is [deque block] -> data, instead of
        // vector<unique_ptr> -> Block -> vector -> data. `data` is null while
        // the block is demoted (its bytes are in flash_).
        uint8_t* data = nullptr;
        bool     alive = false;          // slot in use (blocks_ is a deque now)
        State    state = RAM;
        bool     frag = true;            // allocation FORM, not movability
        bool     pinned = false;         // never demoted
        bool     tracked = false;        // under cold/hot accounting
        uint64_t access_count = 0;
        uint64_t last_access_ms = 0;
        uint32_t size = 0;               // payload bytes, kept across demotion
        uint32_t created_line = 0;       // dbg leak report
        double   cold = 0.0;             // 0 hot .. 100 cold
        uint8_t  htype = HT_RAW;         // HandleType of the block
        uint8_t  hclass = 0;             // class id when htype == HT_OBJ
        uint32_t alloc_depth = 0;        // frame depth at allocation (try rollback)
    };
    // Strategy parameters for demotion (initial estimates; calibrate later).
    struct Hint { double k_access = 1000.0, k_idle = 3600000.0,
                         k_size = 4096.0, k_refcount = 100.0;
                  double w[4] = {0.4, 0.3, 0.2, 0.1}; };
    // What happens when an instruction touches a demoted (FLASH) block.
    // kTransparent: get() reloads it (default, backwards compatible).
    // kStrict: get() reports EK_HANDLE instead of silently warming it; the
    // program must call $Core::GC::load(h) first. Enabled by JMS_COLD_STRICT=1.
    enum class ColdAccess : uint8_t { kTransparent = 0, kStrict = 1 };
    void set_cold_access(ColdAccess p) { cold_access_ = p; }
    ColdAccess cold_access() const { return cold_access_; }

    MemoryPool();

    int64_t alloc(uint8_t level, uint32_t size);   // legacy: always RAM
    int64_t alloc_ex(uint32_t size, bool frag);    // `new` form
    // Typed allocation: the returned handle carries `type` (and `cls` for
    // objects), so the caller gets a self-describing handle.
    int64_t alloc_typed(uint8_t type, uint8_t cls, uint32_t size, bool frag,
                       uint32_t depth = 0);
    void    free(int64_t handle);
    Block*  get(int64_t handle);                   // transparent load
    // Like get(), but verifies the handle's type tag. `why` receives the kind
    // to report when the tag does not match; HT_RAW passes through (legacy).
    Block*  get_typed(int64_t handle, uint8_t expect, int64_t& why);

    // String literals are cached PER DATA-SECTION OFFSET: the first time an
    // instruction produces one, its handle is remembered and every later
    // evaluation reuses it. A literal inside a loop no longer allocates once
    // per iteration (docs/SUSPECTS.md A4). On a cache MISS it allocates and
    // copies `len` bytes from `src` (then NUL-pads); on a HIT it returns the
    // stored handle unchanged. `data_offset` is the immutable offset into the
    // image's data section.
    int64_t str_literal(uint32_t data_offset, const uint8_t* src, size_t len,
                        uint32_t padded_size);
    const Block* get_const(int64_t handle) const;
    uint8_t state_of(int64_t handle) const;        // State, or 255 if dead
    uint8_t level_of(int64_t handle) const;        // 1 = RAM, 6 = FLASH
    bool    exposes_raw_ptr(int64_t handle) const; // RAM only
    size_t  live_count() const;
    size_t  watermark() const { return blocks_.size(); }

    // Native inline LOAD descriptor. `blocks_` is a RESERVED vector whose
    // storage never moves, so base stays valid for the whole run. The emitter
    // reads these offsets (computed with offsetof) to dereference a handle
    // directly, skipping the service call on the hot path.
    struct BlockView {
        const uint8_t* base = nullptr;
        uint64_t       count = 0;
        uint32_t       stride = 0;
        uint32_t       off_data = 0, off_alive = 0, off_state = 0, off_size = 0;
    };
    BlockView block_view() const {
        BlockView v;
        v.base     = reinterpret_cast<const uint8_t*>(blocks_.data());
        v.count    = blocks_.size();
        v.stride   = static_cast<uint32_t>(sizeof(Block));
        v.off_data = static_cast<uint32_t>(offsetof(Block, data));
        v.off_alive= static_cast<uint32_t>(offsetof(Block, alive));
        v.off_state= static_cast<uint32_t>(offsetof(Block, state));
        v.off_size = static_cast<uint32_t>(offsetof(Block, size));
        return v;
    }
    void    rollback_to(size_t wm, const std::vector<int64_t>& keep = {});
    // `again`: free every block allocated at frame depth >= `depth`. This is
    // the ownership-correct rollback (docs/SUSPECTS C6): a block allocated in
    // a callee still belongs to the try frame chain, but one allocated BEFORE
    // the try and merely reused inside it is left alone.
    void    rollback_to_depth(uint32_t depth);

    // ---- $Core::GC: cold demotion, never reclamation ----
    bool track(int64_t handle);      void untrack(int64_t handle);
    bool pin(int64_t handle);        void unpin(int64_t handle);
    bool demote(int64_t handle);     // write to flash, release RAM bytes
    bool load(int64_t handle);       // move back into RAM
    size_t collect();                // demote every cold eligible block
    double coldness(int64_t handle) const;   // exponential decay, 0..100

    size_t   ram_blocks() const;
    size_t   flash_blocks() const;
    uint64_t demotions() const { return demotions_; }
    uint64_t loads() const { return loads_; }
    // Disk-backed FLASH (JMS_FLASH_DISK=1). The counters measure the real
    // write/read amplification of demotion, not a RAM memcpy.
    bool     disk_flash() const { return disk_flash_; }
    uint64_t flash_write_bytes() const { return flash_write_bytes_; }
    uint64_t flash_read_bytes() const { return flash_read_bytes_; }
    uint64_t flash_write_ops() const { return flash_write_ops_; }
    uint64_t flash_read_ops() const { return flash_read_ops_; }

    void set_hint(const Hint& h) { hint_ = h; }
    const Hint& hint() const { return hint_; }

private:
    bool alloc_ram(uint32_t size, bool frag, int64_t& out_handle,
                  uint8_t type = HT_RAW, uint8_t cls = 0,
                  uint32_t depth = 0);
    // allow_load=false -> strict cold access: a FLASH block is an error.
    Block* get_by_index(uint64_t idx, bool allow_load = true);
    // Metadata-only lookup: returns the Block without triggering the
    // transparent FLASH->RAM load that get() performs. Used by
    // track/pin/demote so operating on a cold block never silently warms it.
    Block* block_meta(int64_t handle);
    // Arena primitives (see runtime.cpp): take an 8-byte-aligned span of
    // `size` bytes (zeroed), give it back with neighbour merging.
    static constexpr size_t kBlockReserve = 1u << 16;   // 65536 blocks
    uint8_t* arena_take(uint32_t size);
    void     arena_give(uint8_t* p, uint32_t size);
    static uint64_t now_ms();
    // 1-based. A std::vector with a RESERVED capacity, not a deque: the arena
    // needs pointers that survive later allocations (so no reallocation), but
    // deque::operator[] costs a division plus two dependent loads on every
    // pool access -- 300k random LOADs made that dominant. block_limit() is
    // the reserved size; exceeding it is reported, never silently reallocated.
    std::vector<Block>                                 blocks_;
    // One contiguous arena. Allocation is first-fit over `spans_`, else a bump
    // from `arena_used_`; freeing returns a span and merges neighbours.
    std::vector<uint8_t>                               arena_;
    uint64_t                                           arena_used_ = 0;
    struct Span { uint32_t off = 0, len = 0; };
    std::vector<Span>                                  spans_;
    std::unordered_map<int64_t, std::vector<uint8_t>>  flash_;
    // Disk mode: flash_ is only a residency marker; bytes live in these files.
    bool        disk_flash_ = false;
    std::string flash_dir_;
    std::unordered_map<int64_t, std::string> flash_files_;
    uint64_t    flash_write_bytes_ = 0, flash_read_bytes_ = 0;
    uint64_t    flash_write_ops_ = 0, flash_read_ops_ = 0;
    std::string flash_path(int64_t index) const;
    // data-section offset -> cached literal handle (lives for the whole run)
    std::unordered_map<uint32_t, int64_t> str_literals_;
    Hint     hint_;
    uint64_t ram_cap_   = 1ull << 30;      // 1 GiB
    uint64_t flash_cap_ = 256ull << 20;    // 256 MiB
    uint64_t ram_used_  = 0;
    uint64_t flash_used_ = 0;
    uint64_t demotions_ = 0;
    uint64_t loads_     = 0;
    ColdAccess cold_access_ = ColdAccess::kTransparent;
};

// Whitepaper 4.6 dispatch-slot protocol:
//   * main_table is allocated ONCE at load time from compile-time declarations,
//     copied into the writable slot page, then frozen and never resized.
//   * registration / unregistration writes ONLY the slot page or the extension
//     chain; the main table, the IR and the code page stay untouched.
class ChangeTable {
public:
    ChangeTable(const std::vector<ChangeSpec>& specs, size_t func_count,
                const std::vector<RuntimeSlotSpec>& runtime_slots = {});
    uint32_t dispatch(uint32_t owner, uint32_t di) const;   // reads slots only
    bool     has(uint32_t owner, uint32_t di) const;
    void     register_ext(uint32_t owner, uint32_t di, uint32_t impl,
                          uint32_t lib_id = 0);
    // Drop every entry contributed by one library (dynamic unload).
    void     unregister_lib(uint32_t lib_id);
    // Overwrite a writable slot in place (change v2 `$load` / `$unload`).
    void     set(uint32_t owner, uint32_t di, uint32_t impl);
    // Drop an explicit override so dispatch falls back to the extension chain
    // (or the root's default). `$unload` uses this instead of installing `$none`.
    void     clear(uint32_t owner, uint32_t di);
    void     unregister_ext(uint32_t owner, uint32_t di);
    size_t   main_size(uint32_t owner) const;   // invariant across runtime
    size_t   ext_count(uint32_t owner) const;
    void     fill_dispatch_desc(JmsDispatchDesc& out) const;
    size_t   runtime_slot_count() const { return runtime_slot_count_; }
    bool     frozen() const { return frozen_; }
private:
    struct ExtEntry {
        uint32_t lib_id;   // 0 = the image itself; >0 = a loaded library
        uint32_t di;
        uint32_t impl;
    };
    struct Owner {
        std::vector<int32_t> main;      // frozen, load-time declarations
        std::vector<int32_t> slots;     // writable dispatch slot page
        // Extension chain, in registration order. Later entries win, and a
        // whole library can be dropped by lib_id without touching anything else
        // -- that is what a dynamically loaded library needs.
        std::vector<ExtEntry> ext;
        int32_t default_impl = -1;
    };
    int32_t resolve_impl(uint32_t owner, uint32_t di) const;
    void    rebuild_dispatch_flat() const;
    void    refresh_dispatch_slot(uint32_t owner, uint32_t di) const;
    std::vector<Owner> owners_;         // fixed size, never resized after load
    mutable std::vector<int32_t> dispatch_flat_;  // native view, kept in sync
    size_t runtime_slot_count_ = 0;
    bool   frozen_ = false;
};

// Whitepaper 3.1 component surface. JER owns the components; every
// Interpreter shares them (the thread-local logic stack stays on the
// Interpreter, following 6.1). `change` also serves as the 4.6 slot table.
struct JerComponents {
    std::unique_ptr<MemoryPool>  pools;
    std::unique_ptr<ChangeTable> change;
    FfiRuntime*                  abi_registry = nullptr;
    // v2 super-binding: contiguous RAM backing all compile-time-proven local
    // valt arrays. Sized at setup from the IR_STACK_AREA hints. Both engines
    // index it by (base disp + byte offset); native reads its address via
    // ctx.load_desc.stack_base.
    std::vector<int64_t>         stack_area;
};

// Whitepaper 3.7: AUTO lets the loader translate when it can and otherwise
// keep the function in TRACK_UNRESOLVED; NATIVE/TEMPLATE force one track and
// are used by the conformance tests to compare both engines.
enum class Engine : uint8_t { AUTO, NATIVE, TEMPLATE };
struct RunOptions {
    bool    trace     = false;
    uint64_t max_steps = 10000000;
    Engine  engine    = Engine::AUTO;
    // Run a specific @entry instead of the image default (empty = default).
    std::string entry;
    // Print the @edit/@add decision list (which patch applied, which was
    // skipped and why).
    bool    show_hooks = false;
    // Arguments for argc() / argv(i); supplied by the runner.
    std::vector<std::string> args;
};
struct RunResult {
    // One line per hook: applied/skipped plus the condition that decided it.
    std::vector<std::string> hooks;
    int64_t     value     = 0;
    uint64_t    steps     = 0;
    std::string trace_log;
    std::string engine_used;      // "native" or "template"
    uint64_t    native_hash = 0;  // deterministic machine-code hash (3.3)
};


// ---------------------------------------------------------------------------
// TRACK_UNRESOLVED template stub (whitepaper 3.7). It is the deterministic
// fallback for functions whose IR is not in the translator's emitted subset,
// and the reference oracle used to verify translated code. It never profiles,
// specialises or deoptimises (INV-1).
// ---------------------------------------------------------------------------
class Interpreter {
public:
    Interpreter(const LoadedMsrt& m, FfiRuntime& ffi, JerComponents& comps,
                RunOptions opt = {});
    RunResult run();
    RunResult run_entry(uint32_t entry_index) { return run_loop(entry_index, nullptr, 0); }
    // Entry point used by the reverse bridge: a fresh invocation context for
    // a JMS function called from foreign C through an libffi closure.
    int64_t  run_function(uint32_t func_index, const int64_t* args, uint32_t argc);
    MemoryPool&  pool()   { return pool_; }
    ChangeTable& change() { return change_; }

    // 3.3 runtime service stub. Executes exactly ONE IR instruction (plus any
    // frames a CALL/DISPATCH needs) against the register/frame arrays owned by
    // the translated code. Uses the SAME step_once() as the template stub, so
    // both tracks have identical semantics. Returns 0 / an error code and
    // never throws across the machine-code boundary.
    int32_t  service_step(uint32_t func_index, uint32_t pc, int64_t* slots,
                          int64_t* frame, uint32_t frame_count);
    const char* last_error() const { return last_error_.c_str(); }
    uint64_t steps_consumed() const { return service_steps_total_; }
private:
    enum class StepOutcome : uint8_t { CONTINUE, DONE };
    StepOutcome step_once();
    RunResult run_loop(uint32_t start_func, const int64_t* args, uint32_t argc);
    // One active `try` inside a frame. Handlers never cross frames: an error
    // raised in a callee unwinds that frame and lands in its caller's handler.
    struct Handler {
        uint32_t catch_pc = 0;
        uint32_t try_pc   = 0;     // first instruction of the body
        size_t   watermark = 0;    // allocation count at TRY_BEGIN
        uint32_t try_depth = 0;     // frame depth at TRY_BEGIN (ownership rollback)
        uint8_t  code_slot = 0;    // frame slot that receives the error code
        bool     caught = false;
        int64_t  last_code = 0;
        // `again` retry bound: an unproductive retry loop (no allocation, no
        // progress) must terminate, and the only fallback that makes sense is
        // the catch block's `break` path with an error code (docs/SUSPECTS C3).
        uint32_t retries = 0;
        // Write-undo log: every STORE inside a wundo-enabled try records its
        // previous value here, so `again(wundo)` can restore it.
    bool     wundo = false;
    // C6: handles allocated inside the try that are still live in the frame
    // when the try succeeds; `again` must not roll them back.
    std::vector<int64_t> escaped;
    struct Undo { uint64_t index; size_t off; int64_t old; };
        std::vector<Undo> undos;
    };
    struct Frame {
        uint32_t func_index = 0;
        uint32_t pc = 0;
        int64_t  regs[SLOT_COUNT]{};
        // Spill area: a FIXED array, not a std::vector. push_frame used to do
        // `slots.assign(...)`, i.e. ONE heap allocation per call -- deep
        // recursion paid it 46k times for fib(24), which dominated the call
        // dimension. kInlineSpill covers every function in the corpus; the
        // vector below exists only for the pathological overflow case.
        // 8 covers every function in the corpus (dump shows spill=8). Keeping
        // the inline area SMALL matters: Frame is moved into the frame stack on
        // every call, so a 64-slot inline array (512 B) costs more memcpy than
        // the allocation it replaces. Anything larger spills into the vector.
        static constexpr uint32_t kInlineSpill = 8;
        int64_t  spill[kInlineSpill]{};
        uint32_t spill_n = 0;                 // spill slots the frame uses
        std::vector<int64_t> spill_over;      // [] unless spill_n > kInlineSpill
        uint8_t  ret_dst = 0;
        bool     has_ret = false;
        std::vector<Handler> handlers;
    };

    // ---- frame pool -------------------------------------------------------
    // Frames are REUSED, not constructed/destroyed per call. `push_frame` used
    // to build a Frame (with its two vectors) and `finish_frame` destroy it --
    // for fib(24) that is 46k constructor+destructor pairs. The pool keeps the
    // storage and the vectors' capacity; only the fields are reset.
    std::vector<Frame> frame_pool_;
    uint32_t           frame_n_ = 0;
    Frame& frames_back() { return frame_pool_[frame_n_ - 1]; }
    const Frame& frames_back() const { return frame_pool_[frame_n_ - 1]; }
    size_t frames_size() const { return frame_n_; }
    bool   frames_empty() const { return frame_n_ == 0; }
    void   frames_clear() { frame_n_ = 0; }
    void   frames_pop() { if (frame_n_) --frame_n_; }
    void   frames_push(Frame&& f) {
        if (frame_n_ < frame_pool_.size()) {
            Frame& slot = frame_pool_[frame_n_];
            slot.func_index = f.func_index;
            slot.pc         = f.pc;
            std::memcpy(slot.regs, f.regs, sizeof slot.regs);
            slot.spill_n = f.spill_n;
            std::memcpy(slot.spill, f.spill, sizeof slot.spill);
            slot.spill_over.swap(f.spill_over);
            slot.ret_dst = f.ret_dst;
            slot.has_ret = f.has_ret;
            slot.handlers.clear();            // keep the capacity
            slot.handlers.swap(f.handlers);
            ++frame_n_;
            return;
        }
        frame_pool_.push_back(std::move(f));
        ++frame_n_;
    }

    const LoadedMsrt& m_;
    FfiRuntime&       ffi_;
    RunOptions        opt_;
    std::deque<Frame> frames_;      // deque keeps references stable across push
    LogicStack        logic_;       // thread-local / per-invocation (6.1)
    MemoryPool&       pool_;        // JER-owned component (3.1)
    std::vector<int64_t>& stack_area_; // v2 stack arrays (shared with native)
    FileSystem        fs_;          // REAL or VIRTUAL, probed once
    ChangeTable&      change_;      // JER-owned component (3.1 / 4.6)
    RunResult         result_;
    std::string       last_error_;  // service-stub error text (3.3)
    uint64_t          service_steps_total_ = 0;
    // Startup environment object (created by IR_ENV INIT from the entry
    // environment list and an optional converter function).
    int64_t           env_handle_ = 0;
    bool              env_allow_io_ = true;
    bool              env_utf8_ = true;

    // Unwind to the nearest handler; false when the error escapes the program.
    bool handle_error(int64_t code, int64_t kind);
    // "name:line" of the instruction at (func, pc), or "" when unknown.
    std::string origin_text(uint32_t func, uint32_t pc) const;
    // Kind of the most recent system fault. `catch (e)` sees one negative code
    // for every fault, so `err_kind(e)` reads this back to tell them apart.
    int64_t err_kind_ = EK_NONE;
    static int64_t& slot_ref(Frame& f, uint8_t reg);
    // Spill area accessor: index < kInlineSpill lives inline, the rest in the
    // overflow vector (allocated only when a function really needs that many).
    static int64_t& spill_ref(Frame& f, size_t i) {
        return i < Frame::kInlineSpill ? f.spill[i]
                                       : f.spill_over[i - Frame::kInlineSpill];
    }
    static size_t spill_size(const Frame& f) { return f.spill_n; }
    // Initialise the spill area for `n` slots: zero it and remember the size.
    static void spill_init(Frame& f, size_t n, int64_t fill = 0) {
        f.spill_n = static_cast<uint32_t>(n);
        const size_t inl = std::min<size_t>(n, Frame::kInlineSpill);
        for (size_t i = 0; i < inl; ++i) f.spill[i] = fill;
        if (n > Frame::kInlineSpill)
            f.spill_over.assign(n - Frame::kInlineSpill, fill);
        else
            f.spill_over.clear();
    }
    static int64_t  slot_val(const Frame& f, uint8_t reg);
    // Right operand of an integer ALU instruction: `flags != 0` selects the
    // immediate field instead of a register (front-end constant folding).
    static int64_t  alu_rhs(const Frame& f, const IRInst& in) {
        return in.flags ? in.imm : slot_val(f, in.src2);
    }
    void  push_frame(uint32_t target, const Frame& caller, uint8_t ret_dst);
    void  finish_frame(int64_t value);
    void  finish_frame_pair(int64_t hi, int64_t lo);
    void  trace(const Frame& f, const IRInst& in);
};

// Whitepaper 3.1 JER facade: load -> translate -> execute, plus the runtime
// maintenance surface and the component registry. The interpreting framework
// remains available as the 3.7 TRACK_UNRESOLVED template stub.
class JER {
public:
    bool       init(const std::string& path);
    bool       setup();
    // Load an image produced by the in-memory linker.
    bool       init_from_bytes(std::vector<uint8_t> bytes, const std::string& name);
    void       shutdown();
    LoadedMsrt* load(const std::string& path);
    NativeFunction* translate(uint32_t func_index, bool is_entry = true);
    RunResult  execute(RunOptions opt = {});
    const LoadedMsrt& program() const { return *msrt_; }
    void       verify_image_immutable() const;

    // Runtime maintenance (3.1). The signature follows the specification;
    // the returned void* is an OPAQUE HANDLE, not a dereferenceable address
    // (7.3 forbids exposing a long-lived raw pointer). The integer form is
    // kept for the IR / template-stub path.
    void*      alloc(uint8_t level, uint32_t size);
    void       free(void* ptr);
    int64_t    alloc_handle(uint8_t level, uint32_t size);
    void       free_block(int64_t handle);
    // Memory v2: demote a block to FLASH / load it back. The ABI keeps using
    // handle IDs (7.3), so no address is rewritten here.
    // ---- bundle metadata (docs/BUNDLE.md) ----
    // Attaches the class descriptions of a bundle. When the image carries a
    // layout fingerprint, the set must reproduce it: a stale or hand-edited
    // `.cls` is refused here rather than silently redefining a field offset.
    void attach_classes(std::vector<ClassDesc> classes);
    const std::vector<ClassDesc>& classes() const;
    // True when this image declares a class layout (i.e. it has classes).
    bool has_class_layout() const;

    bool       demote_block(int64_t handle);
    bool       load_block(int64_t handle);
    uint32_t   dispatch(uint32_t owner, uint32_t di);
    void*      dispatch(FunctionObject* func, uint64_t tag);

    // Component registry (3.1).
    MemoryPool&  pools()         { return *comps_->pools; }
    ChangeTable& change()        { return *comps_->change; }
    ChangeTable& slots()         { return *comps_->change; }   // 4.6 slot table
    FfiRuntime&  abi_registry()  { return *ffi_; }
    size_t       handle_count() const { return ffi_->live_handles(); }
    size_t       side_entry_count() const { return ffi_->side_entries(); }

    const std::vector<FunctionState>& states() const { return states_; }
    const PlatformDesc& platform() const { return platform_; }
    // 3.4: select a different platform descriptor (for conformance tests of
    // backends without an emitter). Resets translation state and cache key.
    void set_platform(const PlatformDesc& p);
    // Runtime symbols a hook condition may test (`___windows___ = 10`).
    void set_env(const std::string& sym, int64_t value);
    // Directory for the translation cache ("" disables it).
    static std::string ump_root();
    // True when the loaded image is a library (MDLL) rather than a program.
    bool is_library() const;
    size_t       translated_count() const;
    size_t       unresolved_count() const;
    // Total bytes emitted by the native emitter for this image (deterministic;
    // unaffected by machine load). Fill in by translate() as functions map.
    uint32_t     native_code_bytes() const {
        uint32_t n = 0;
        for (const auto& kv : code_bytes_) n += kv.second;
        return n;
    }
    // The loaded image (read-only view); `jms disasm` walks its function list.
    const LoadedMsrt& image() const { return *msrt_; }
    // Translate on demand and hand back the emitted bytes, for `jms disasm`.
    // Returns empty when the function is outside the translated subset.
    std::vector<uint8_t> native_code_of(uint32_t func_index);
    uint32_t     native_code_bytes(uint32_t func_index) const {
        auto it = code_bytes_.find(func_index);
        return it == code_bytes_.end() ? 0 : it->second;
    }
private:
    int64_t invoke_function(uint32_t func_index, const int64_t* args, uint32_t argc);
    std::unique_ptr<LoadedMsrt>    msrt_;
    std::unique_ptr<FfiRuntime>    ffi_;
    std::unique_ptr<JerComponents> comps_;
    std::vector<FunctionState>     states_;
    std::unique_ptr<UmpCache>      cache_;
    std::map<uint32_t, uint32_t>   code_bytes_;   // func -> emitted bytes
    PlatformDesc                   platform_ = current_platform();
    bool                           platform_overridden_ = false;
    // Runtime symbols a hook condition may test. The defaults describe the
    // host this process runs on; `set_env` overrides them (tests, CI).
    std::map<std::string, int64_t> env_;
    std::vector<std::string>       hooks_decision_;
};

// Compile-time fingerprint of the in-memory image view passed to backend
// plugins as the opaque `msrt` pointer. LoadedMsrt / LoadedFunction contain STL
// containers whose layout is not guaranteed across C++ standard library
// implementations even when the POD IR protocol matches. Including their sizes
// in the handshake lets a plugin refuse a host with an incompatible STL layout
// instead of silently reading garbage.
constexpr uint64_t jms_image_layout_tag() {
    uint64_t h = 14695981039346656037ull;
    h = jms_layout_mix(h, sizeof(LoadedMsrt));
    h = jms_layout_mix(h, sizeof(LoadedFunction));
    h = jms_layout_mix(h, sizeof(Scope));
    h = jms_layout_mix(h, sizeof(std::vector<IRInst>));
    h = jms_layout_mix(h, sizeof(std::vector<Scope>));
    h = jms_layout_mix(h, sizeof(std::string));
    return h;
}
constexpr uint64_t JMS_IMAGE_LAYOUT_TAG = jms_image_layout_tag();

} // namespace jms
