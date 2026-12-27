#include <iostream>

#include "jer/runtime.h"
#include "common/classfile.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <thread>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <sstream>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX            // windows.h's min/max macros clash with std::min
#define NOMINMAX            // (MinGW already defines it as 1)
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace jms {

namespace {
// Raise a system fault: one negative code (ERR_SYSTEM) for every kind, with the
// kind carried alongside, so `err_kind(e)` can answer "which one".
[[noreturn]] void fk(int64_t kind, const std::string& msg, bool fatal = false) {
    throw JmsError(msg, ERR_SYSTEM, fatal, kind);
}
} // namespace

// ---------------------------------------------------------------------------
// 128-bit fixed point ("full"): one int64 integer part plus one uint64
// fractional part with unit 2^-64. Value = hi + lo * 2^-64. Splitting the
// precision into TWO registers keeps the VM integer-only and gives 64 bits
// before AND after the radix point (vs f64's 53-bit significand).
// ---------------------------------------------------------------------------
struct Full {
    int64_t  hi = 0;
    uint64_t lo = 0;
    static Full from_bits(int64_t h, int64_t l) { return Full{h, static_cast<uint64_t>(l)}; }
    static Full from_f64_bits(int64_t bits) {
        double d = 0;
        std::memcpy(&d, &bits, sizeof(d));
        if (!std::isfinite(d))
            fk(EK_ARITH, "full conversion needs a finite f64");
        double ip = 0;
        double frac = std::modf(d, &ip);
        // int64 part is exact for values representable in the full domain.
        if (ip > static_cast<double>(INT64_MAX) ||
            ip < static_cast<double>(INT64_MIN))
            fk(EK_RANGE, "full conversion: integer part out of range");
        Full r;
        r.hi = static_cast<int64_t>(ip);
        // Scale [0,1) to [0,2^64). long double keeps enough bits (64-bit
        // mantissa on x86-64 / MSVC) to round the fractional part correctly.
        long double f = static_cast<long double>(frac);
        if (f < 0) f = -f;                 // hi carries the sign of d
        long double scaled = f * 18446744073709551616.0L;
        if (scaled >= 18446744073709551616.0L) scaled = 18446744073709551615.0L;
        r.lo = static_cast<uint64_t>(scaled);
        if (frac < 0 && r.lo != 0) {       // negative non-integer: borrow one
            --r.hi;
            r.lo = (~r.lo) + 1u;           // two's complement of the fraction
        }
        return r;
    }
    int64_t to_f64_bits() const {
        long double v = static_cast<long double>(hi) +
                        static_cast<long double>(lo) / 18446744073709551616.0L;
        double d = static_cast<double>(v);
        int64_t bits = 0;
        std::memcpy(&bits, &d, sizeof(bits));
        return bits;
    }
    static int cmp(const Full& a, const Full& b) {
        if (a.hi != b.hi) return a.hi < b.hi ? -1 : 1;
        if (a.lo != b.lo) return a.lo < b.lo ? -1 : 1;
        return 0;
    }
    static Full add(const Full& a, const Full& b) {
        Full r;
        r.lo = a.lo + b.lo;
        uint64_t carry = (r.lo < a.lo) ? 1u : 0u;
        r.hi = static_cast<int64_t>(static_cast<uint64_t>(a.hi) +
                                    static_cast<uint64_t>(b.hi) + carry);
        return r;
    }
    static Full sub(const Full& a, const Full& b) {
        Full r;
        r.lo = a.lo - b.lo;
        uint64_t borrow = (r.lo > a.lo) ? 1u : 0u;
        r.hi = static_cast<int64_t>(static_cast<uint64_t>(a.hi) -
                                    static_cast<uint64_t>(b.hi) - borrow);
        return r;
    }
    // (a.hi + a.lo/2^64) * (b.hi + b.lo/2^64).
    // Split into 32-bit limbs and accumulate the 128-bit product explicitly.
    // A 128-bit result is {P3,P2,P1,P0} of 32-bit words; our Q64.64 result
    // takes the top 64 bits of that product (shift right by 64).
    static Full mul(const Full& a, const Full& b) {
        auto mul64 = [](uint64_t x, uint64_t y, uint64_t& h, uint64_t& l) {
            const uint64_t x0 = x & 0xFFFFFFFFu, x1 = x >> 32;
            const uint64_t y0 = y & 0xFFFFFFFFu, y1 = y >> 32;
            const uint64_t q0 = x0 * y0, q1 = x0 * y1;
            const uint64_t q2 = x1 * y0, q3 = x1 * y1;
            const uint64_t mid = (q0 >> 32) + (q1 & 0xFFFFFFFFu) +
                                 (q2 & 0xFFFFFFFFu);
            l = (q0 & 0xFFFFFFFFu) | (mid << 32);
            h = q3 + (q1 >> 32) + (q2 >> 32) + (mid >> 32);
        };
        uint64_t hh, hl, c1h, c1l, c2h, c2l, llh, lll;
        mul64(static_cast<uint64_t>(a.hi), static_cast<uint64_t>(b.hi), hh, hl);
        mul64(static_cast<uint64_t>(a.hi), b.lo, c1h, c1l);
        mul64(static_cast<uint64_t>(b.hi), a.lo, c2h, c2l);
        mul64(a.lo, b.lo, llh, lll);
        (void)hh; (void)lll;
        Full r;
        const uint64_t frac = c1l + c2l + llh;
        const uint64_t into = c1h + c2h + (frac < c1l ? 1u : 0u);
        r.hi = static_cast<int64_t>(hl + into);
        r.lo = frac;
        return r;
    }
    static Full div(const Full& a, const Full& b) {
        if (b.hi == 0 && b.lo == 0) fk(EK_ARITH, "full division by zero");
        // Convert to long double for the reciprocal; full's extra precision
        // is preserved on the operands, the quotient is then re-normalised.
        const long double x = static_cast<long double>(hi_of(a)) +
                              static_cast<long double>(a.lo) / 18446744073709551616.0L;
        const long double y = static_cast<long double>(hi_of(b)) +
                              static_cast<long double>(b.lo) / 18446744073709551616.0L;
        const long double q = x / y;
        Full r = from_long_double(q);
        return r;
    }
    static int64_t hi_of(const Full& f) { return f.hi; }
    static Full from_long_double(long double v) {
        if (!std::isfinite(static_cast<double>(v)) ||
            v > static_cast<long double>(INT64_MAX) ||
            v < static_cast<long double>(INT64_MIN))
            fk(EK_RANGE, "full division: quotient out of range");
        Full r;
        bool neg = v < 0;
        long double av = neg ? -v : v;
        r.hi = static_cast<int64_t>(av);
        long double frac = av - static_cast<long double>(r.hi);
        long double scaled = frac * 18446744073709551616.0L;
        if (scaled >= 18446744073709551616.0L) scaled = 18446744073709551615.0L;
        r.lo = static_cast<uint64_t>(scaled);
        if (neg && r.lo != 0) { --r.hi; r.lo = (~r.lo) + 1u; }
        return r;
    }
};

// ---------------------------------------------------------------------------
// Whitepaper 3.2 / INV-2: the loader maps the WHOLE .msrt file read-only at
// OS level. There is no writable copy to drift from, and any runtime write to
// the view is a protection fault. `debug_flip` exists only for the selftest
// that proves verify_image_immutable() actually detects a write.
// ---------------------------------------------------------------------------
class ReadOnlyImage {
public:
    static std::shared_ptr<ReadOnlyImage> map(const std::string& path) {
        auto img = std::shared_ptr<ReadOnlyImage>(new ReadOnlyImage);
#ifdef _WIN32
        const std::wstring w = std::filesystem::path(path).wstring();
        // FILE_SHARE_WRITE lets the selftest rewrite a separate on-disk copy
        // while this mapping is alive; the COW view itself is never written.
        img->file_ = CreateFileW(w.c_str(), GENERIC_READ,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (img->file_ == INVALID_HANDLE_VALUE)
            fk(EK_IO, "cannot open: " + path);
        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(img->file_, &sz))
            fk(EK_IO, "cannot stat: " + path);
        img->size_ = static_cast<size_t>(sz.QuadPart);
        // A copy-on-write mapping is used so the selftest can temporarily
        // raise the protection to prove the INV-2 guard, while the on-disk
        // file is never modified. The view is immediately demoted to a
        // strictly read-only page for the whole normal execution path.
        img->map_ = CreateFileMappingW(img->file_, nullptr, PAGE_WRITECOPY, 0, 0, nullptr);
        if (!img->map_) fk(EK_IO, "cannot create read-only mapping: " + path);
        img->view_ = MapViewOfFile(img->map_, FILE_MAP_COPY, 0, 0, 0);
        if (!img->view_) fk(EK_IO, "cannot map read-only view: " + path);
        if (img->size_) {
            DWORD oldProt = 0;
            if (!VirtualProtect(img->view_, img->size_, PAGE_READONLY, &oldProt))
                fk(EK_IO, "cannot protect the .msrt view as read-only");
        }
#else
        img->fd_ = ::open(path.c_str(), O_RDONLY);
        if (img->fd_ < 0) fk(EK_IO, "cannot open: " + path);
        struct stat st{};
        if (::fstat(img->fd_, &st) != 0) fk(EK_IO, "cannot stat: " + path);
        img->size_ = static_cast<size_t>(st.st_size);
        const long ps = ::sysconf(_SC_PAGESIZE);
        img->mapped_ = ((img->size_ + ps - 1) / ps) * ps;
        void* p = ::mmap(nullptr, img->mapped_, PROT_READ, MAP_PRIVATE, img->fd_, 0);
        if (p == MAP_FAILED) {
            // Fallback for hosts without usable mmap (minimal kernels, some
            // sandboxes, unusual filesystems): read the file into RAM with
            // plain read(2). The image is immutable either way; losing the
            // zero-copy mapping costs memory, never correctness.
            std::vector<uint8_t> bytes(img->size_);
            if (::lseek(img->fd_, 0, SEEK_SET) < 0)
                fk(EK_IO, "cannot rewind: " + path);
            size_t got = 0;
            while (got < bytes.size()) {
                ssize_t r = ::read(img->fd_, bytes.data() + got, bytes.size() - got);
                if (r < 0) { if (errno == EINTR) continue;
                             fk(EK_IO, "cannot read: " + path); }
                if (r == 0) break;
                got += static_cast<size_t>(r);
            }
            bytes.resize(got);
            return from_bytes(std::move(bytes));
        }
        img->view_ = p;
#endif
        return img;
    }
    // In-memory image: the bytes are owned here, so there is no mapping to
    // tear down. Used when the loader links modules itself.
    static std::shared_ptr<ReadOnlyImage> from_bytes(std::vector<uint8_t> bytes) {
        auto img = std::shared_ptr<ReadOnlyImage>(new ReadOnlyImage);
        img->owned_ = std::move(bytes);
        img->view_ = img->owned_.data();
        img->size_ = img->owned_.size();
        img->in_memory_ = true;
        return img;
    }
    ~ReadOnlyImage() {
        if (in_memory_) return;
#ifdef _WIN32
        if (view_) UnmapViewOfFile(view_);
        if (map_) CloseHandle(map_);
        if (file_ != INVALID_HANDLE_VALUE && file_) CloseHandle(file_);
#else
        if (view_) ::munmap(view_, mapped_);
        if (fd_ >= 0) ::close(fd_);
#endif
    }
    ReadOnlyImage(const ReadOnlyImage&) = delete;
    ReadOnlyImage& operator=(const ReadOnlyImage&) = delete;
    const uint8_t* data() const { return static_cast<const uint8_t*>(view_); }
    size_t size() const { return size_; }

private:
    ReadOnlyImage() = default;
    void*  view_ = nullptr;
    std::vector<uint8_t> owned_;
    bool   in_memory_ = false;
    size_t size_ = 0;
    size_t mapped_ = 0;
#ifdef _WIN32
    HANDLE file_ = INVALID_HANDLE_VALUE;
    HANDLE map_ = nullptr;
#else
    int fd_ = -1;
#endif
};

uint8_t debug_flip_image_byte(const LoadedMsrt& m, size_t off) {
    // The real view is OS-read-only and is never written. To prove the INV-2
    // hash guard, the selftest swaps in a writable SHADOW copy for the hash
    // computation, flips one byte there, and restores the view afterwards.
    if (!m.image || !m.image_bytes) fk(EK_RANGE, "no read-only image mapped");
    if (off >= m.image_size) fk(EK_RANGE, "INV-2 selftest offset out of range");
    m.shadow = std::make_shared<std::vector<uint8_t>>(
        m.image->data(), m.image->data() + m.image_size);
    const uint8_t old = (*m.shadow)[off];
    (*m.shadow)[off] = static_cast<uint8_t>(old ^ 0xFF);
    m.image_bytes = m.shadow->data();
    return old;
}
void debug_restore_image_byte(const LoadedMsrt& m, size_t off, uint8_t old) {
    if (m.shadow && off < m.shadow->size()) (*m.shadow)[off] = old;
    if (m.image) m.image_bytes = m.image->data();
    m.shadow.reset();
}

namespace {

constexpr int64_t kInt64Min = std::numeric_limits<int64_t>::min();

std::string reg_str(uint8_t r) {
    if (r == 0) return "-";
    char c = (reg_class(r) == REG_LOGIC) ? 'l' : 'r';
    return std::string(1, c) + std::to_string(reg_index(r));
}

std::string stage_str(uint8_t s) {
    switch (s) {
        case RS_LOAD: return "LOAD";
        case RS_FIRST_CALL: return "FIRST_CALL";
        case RS_RUNTIME: return "RUNTIME";
        default: return "UNKNOWN";
    }
}

void check_jump(int64_t target, size_t inst_count) {
    if (target < 0 || static_cast<uint64_t>(target) >= inst_count)
        fk(EK_RANGE, "jump target out of range: " + std::to_string(target));
}

void check_signature_structs(const std::string& text,
                             const std::vector<FfiStructDecl>& structs,
                             const std::string& where) {
    FfiSignature sig = parse_ffi_signature(text);
    auto one = [&](const FfiTypeRef& r) {
        if (r.type != FFI_STRUCT) return;
        bool found = false;
        for (const auto& s : structs) if (s.name == r.struct_name) { found = true; break; }
        if (!found)
            fk(EK_FFI, "unknown struct '" + r.struct_name + "' in " + where);
    };
    one(sig.ret);
    for (uint8_t i = 0; i < sig.argc; ++i) one(sig.params[i]);
}

} // namespace

// ---------------------------------------------------------------------------
// Loader
// ---------------------------------------------------------------------------
static LoadedMsrt load_msrt_impl(std::shared_ptr<ReadOnlyImage> image,
                                 const std::string& path) {
    if (!is_little_endian()) fk(EK_INTERNAL, "host is not little endian");

    LoadedMsrt m;
    m.image = std::move(image);
    m.image_bytes = m.image->data();
    m.image_size = m.image->size();
    m.path = path;
    if (m.image_size < sizeof(MsrtHeader)) fk(EK_INTERNAL, "file too small for header");
    const uint8_t* base = m.image_bytes;

    MsrtHeader h{};
    std::memcpy(&h, base, sizeof(h));
    const bool is_mdll = std::memcmp(h.magic, "MDLL", 4) == 0;
    if (!is_mdll && std::memcmp(h.magic, "MSRT", 4) != 0)
        fk(EK_INTERNAL, "bad magic: expected MSRT (program) or MDLL (library)");
    // v2 images predate the hook table and stay loadable; v3 is current.
    if (h.version != 2 && h.version != MSRT_VERSION)
        fk(EK_INTERNAL, "unsupported version: " + std::to_string(h.version));
    if (h.header_size != MSRT_HEADER_SIZE) fk(EK_INTERNAL, "bad header_size");
    if (hash_msrt(base, m.image_size) != h.content_hash)
        fk(EK_FFI, "content hash mismatch (corrupt or externally modified .msrt)");
    if (h.flags & ~(FLAG_PLATFORM_FP | FLAG_DEBUG | FLAG_CHANGE_TABLE |
                    FLAG_FFI_TABLE | FLAG_STRUCT_TABLE | FLAG_CALLBACK_TABLE |
                    FLAG_HOOK_TABLE | FLAG_SIG_TABLE | FLAG_MODULE_TABLE |
                    FLAG_IMPORT_TABLE | FLAG_EXPORT_TABLE | FLAG_DATA_SECTION |
                    FLAG_CHANGE_SETS | FLAG_RUNTIME_SLOTS | FLAG_META_INIT |
                    FLAG_FEATURE_TABLE | FLAG_CLASS_LAYOUT | FLAG_ORIGIN_TABLE |
                    FLAG_ENV_UTF8))
        fk(EK_INTERNAL, "unknown header flags");
    if (h.func_count > 4096 || h.placeholder_count > 65536 || h.abi_count > 1024)
        fk(EK_INTERNAL, "implausible section count");
    m.header = h;

    size_t cursor = sizeof(MsrtHeader);
    auto need = [&](size_t n, const char* what) {
        if (cursor > m.image_size || n > m.image_size - cursor)
            fk(EK_INTERNAL, std::string("truncated .msrt while reading ") + what);
    };
    auto take = [&](void* dst, size_t n, const char* what) {
        need(n, what);
        if (n) std::memcpy(dst, base + cursor, n);
        cursor += n;
    };
    auto take_string = [&](uint32_t len, const char* what) {
        need(len, what);
        std::string s(reinterpret_cast<const char*>(base + cursor), len);
        cursor += len;
        return s;
    };
    auto take_u32 = [&](const char* what) {
        uint32_t v = 0;
        take(&v, sizeof(v), what);
        return v;
    };

    // [1] FunctionTable
    for (uint32_t i = 0; i < h.func_count; ++i) {
        MsrtFunctionRecord r{};
        take(&r, sizeof(r), "function record");
        if (r.inst_count > (1u << 20) || r.scope_count > (1u << 16))
            fk(EK_INTERNAL, "implausible function size");
        LoadedFunction f;
        f.name           = take_string(r.name_len, "function name");
        f.reg_count      = r.reg_count;
        f.spill_count    = r.spill_count;
        f.file_inst_base = static_cast<uint32_t>(cursor);
        f.insts.resize(r.inst_count);
        if (r.inst_count) take(f.insts.data(), r.inst_count * sizeof(IRInst), "instruction table");
        f.scopes.resize(r.scope_count);
        if (r.scope_count) take(f.scopes.data(), r.scope_count * sizeof(Scope), "scope table");
        m.functions.push_back(std::move(f));
    }

    // [2] PlaceholderTable (file level, not inside function records)
    for (uint32_t i = 0; i < h.placeholder_count; ++i) {
        MsrtPlaceholderRecord r{};
        take(&r, sizeof(r), "placeholder record");
        need(r.data_size, "placeholder data");
        int64_t value = 0;
        if (r.data_size >= 8) std::memcpy(&value, base + cursor, 8);
        else if (r.data_size == 4) {
            uint32_t v = 0; std::memcpy(&v, base + cursor, 4); value = v;
        }
        cursor += r.data_size;

        bool found = false;
        uint32_t fi = 0, ii = 0;
        for (uint32_t k = 0; k < m.functions.size(); ++k) {
            const auto& f = m.functions[k];
            uint64_t begin = f.file_inst_base;
            uint64_t end   = begin + static_cast<uint64_t>(f.insts.size()) * sizeof(IRInst);
            if (r.offset >= begin && r.offset < end) {
                uint64_t rel = r.offset - begin;
                if (rel % sizeof(IRInst) != 8)
                    fk(EK_INTERNAL, "placeholder offset must target an IRInst.imm field");
                fi = k;
                ii = static_cast<uint32_t>(rel / sizeof(IRInst));
                found = true;
                break;
            }
        }
        if (!found) fk(EK_RANGE, "placeholder offset outside instruction tables");
        m.placeholders.push_back({r.offset, r.kind, r.resolve_stage, value, fi, ii});
    }

    // [3] AbiDeclTable
    for (uint32_t i = 0; i < h.abi_count; ++i) {
        uint32_t nl = take_u32("abi name length");
        uint32_t ll = take_u32("abi lib length");
        AbiDecl a;
        a.abi_name = take_string(nl, "abi name");
        a.lib_name = take_string(ll, "abi lib");
        m.abis.push_back(std::move(a));
    }

    // [4] optional build-time platform fingerprint (E6)
    if (h.flags & FLAG_PLATFORM_FP) {
        need(16, "platform fingerprint");
        std::memcpy(m.platform_fp.data(), base + cursor, 16);
        m.has_platform_fp = true;
        cursor += 16;
    }
    // [5] debug symbols: not supported by the minimal runtime
    if (h.flags & FLAG_DEBUG)
        fk(EK_INTERNAL, "debug symbol section is not supported by the minimal JER");

    // [6] ChangeDeclTable (implementation extension, appended last)
    if (h.flags & FLAG_CHANGE_TABLE) {
        uint32_t n = take_u32("change table count");
        if (n > 4096) fk(EK_CHANGE, "implausible change table size");
        for (uint32_t i = 0; i < n; ++i) {
            ChangeDecl d{};
            take(&d, sizeof(d), "change decl");
            m.changes.push_back({d.owner_func, d.dispatch_index, d.impl_func});
        }
    }
    // [7] FfiDeclTable: compile-time symbol/field declarations. Function
    // addresses are platform facts and are resolved by FfiRuntime at load time.
    if (h.flags & FLAG_FFI_TABLE) {
        uint32_t nsym = take_u32("ffi symbol count");
        if (nsym > 4096) fk(EK_FFI, "implausible FFI symbol count");
        for (uint32_t i = 0; i < nsym; ++i) {
            MsrtFfiSymRecord r{};
            take(&r, sizeof(r), "ffi symbol record");
            FfiSymDecl d;
            d.abi_index = r.abi_index;
            d.name      = take_string(r.name_len, "ffi symbol name");
            d.signature = take_string(r.sig_len, "ffi signature");
            (void)parse_ffi_signature(d.signature);   // validate at load time
            if (d.abi_index >= m.abis.size())
                fk(EK_FFI, "ffi symbol references an unknown ABI index");
            m.ffi_syms.push_back(std::move(d));
        }
        uint32_t nfield = take_u32("ffi field count");
        if (nfield > 4096) fk(EK_FFI, "implausible FFI field count");
        for (uint32_t i = 0; i < nfield; ++i) {
            MsrtFfiFieldRecord r{};
            take(&r, sizeof(r), "ffi field record");
            FfiFieldDecl d;
            d.abi_index = r.abi_index;
            d.offset    = r.offset;
            d.width     = r.width;
            d.type      = r.type;
            d.name      = take_string(r.name_len, "ffi field name");
            if (d.abi_index >= m.abis.size())
                fk(EK_FFI, "ffi field references an unknown ABI index");
            if (d.width == 0 || d.width > sizeof(int64_t))
                fk(EK_FFI, "ffi field has an invalid width: " + d.name);
            m.ffi_fields.push_back(std::move(d));
        }
    }
    // [8] appended sections. Their presence is flag-driven so an older image
    // (which simply ends after the FFI section) stays loadable.
    if (!(h.flags & FLAG_FFI_TABLE) &&
        (h.flags & (FLAG_STRUCT_TABLE | FLAG_CALLBACK_TABLE)))
        fk(EK_FFI, "struct/callback table present without an FFI table");
    if (h.flags & FLAG_STRUCT_TABLE) {
        uint32_t ns = take_u32("ffi struct count");
        if (ns > 1024) fk(EK_FFI, "implausible FFI struct count");
        for (uint32_t i = 0; i < ns; ++i) {
            MsrtFfiStructRecord r{};
            take(&r, sizeof(r), "ffi struct record");
            FfiStructDecl d;
            d.abi_index = r.abi_index;
            d.name      = take_string(r.name_len, "ffi struct name");
            d.size      = r.size;
            d.align     = r.align;
            if (d.abi_index >= m.abis.size())
                fk(EK_FFI, "ffi struct references an unknown ABI index");
            // Keep this bound tied to the FfiRuntime::call return buffer.
            if (r.field_count == 0 || r.field_count > 64 || d.size == 0 ||
                d.size > FFI_MAX_STRUCT_SIZE)
                fk(EK_FFI, "implausible ffi struct layout: " + d.name);
            for (uint32_t k = 0; k < r.field_count; ++k) {
                MsrtFfiStructFieldRecord fr{};
                take(&fr, sizeof(fr), "ffi struct field record");
                FfiStructField f;
                f.name   = take_string(fr.name_len, "ffi struct field name");
                f.offset = fr.offset;
                f.type   = fr.type;
                if (f.type == FFI_VOID || f.type == FFI_STRUCT || f.type > FFI_TYPE_MAX ||
                    fr.offset + ffi_type_size(f.type) > d.size)
                    fk(EK_FFI, "invalid ffi struct field: " + f.name);
                d.fields.push_back(std::move(f));
            }
            m.ffi_structs.push_back(std::move(d));
        }
    }
    if (h.flags & FLAG_CALLBACK_TABLE) {
        uint32_t nc = take_u32("ffi callback count");
        if (nc > 1024) fk(EK_FFI, "implausible FFI callback count");
        for (uint32_t i = 0; i < nc; ++i) {
            MsrtFfiCallbackRecord r{};
            take(&r, sizeof(r), "ffi callback record");
            FfiCallbackDecl d;
            d.abi_index = r.abi_index;
            d.name      = take_string(r.name_len, "ffi callback name");
            d.signature = take_string(r.sig_len, "ffi callback signature");
            d.target_func = r.target_func;
            if (d.abi_index >= m.abis.size())
                fk(EK_FFI, "ffi callback references an unknown ABI index");
            check_signature_structs(d.signature, m.ffi_structs, "callback " + d.name);
            m.ffi_callbacks.push_back(std::move(d));
        }
    }
    if (h.flags & FLAG_SIG_TABLE) {
        const uint32_t n = take_u32("signature count");
        if (n > 65536) fk(EK_INTERNAL, "implausible signature table size");
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t nlen = take_u32("signature name length");
            if (nlen > 4096) fk(EK_INTERNAL, "implausible signature name");
            SigDecl g;
            g.index = take_u32("signature function index");
            take(&g.ret, 1, "signature return type");
            const uint32_t pn = take_u32("signature parameter count");
            if (pn > 64) fk(EK_INTERNAL, "implausible parameter count");
            take(&g.flags, 1, "signature flags");
            const uint32_t names = take_u32("signature parameter name count");
            if (names > 64) fk(EK_INTERNAL, "implausible parameter name count");
            g.name = take_string(nlen, "signature name");
            g.params.resize(pn);
            if (pn) take(g.params.data(), pn, "signature parameter types");
            for (uint32_t k = 0; k < names; ++k) {
                const uint32_t l = take_u32("parameter name length");
                if (l > 256) fk(EK_INTERNAL, "implausible parameter name");
                g.param_names.push_back(take_string(l, "parameter name"));
            }
            m.sigs.push_back(std::move(g));
        }
        const uint32_t ln = take_u32("logic binding count");
        if (ln > 4096) fk(EK_INTERNAL, "implausible logic table size");
        for (uint32_t i = 0; i < ln; ++i) {
            const uint32_t olen = take_u32("logic operator length");
            const uint32_t flen = take_u32("logic function length");
            const uint32_t wlen = take_u32("logic owner length");
            if (olen > 32 || flen > 4096 || wlen > 4096)
                fk(EK_INTERNAL, "implausible logic string length");
            LogicDecl l;
            take(&l.type, 1, "logic type code");
            l.op    = take_string(olen, "logic operator");
            l.func  = take_string(flen, "logic function");
            l.owner = take_string(wlen, "logic owner");
            m.logic.push_back(std::move(l));
        }
    }

    if (h.flags & FLAG_META_INIT) {
        m.meta_init = take_u32("meta init function");
        if (m.meta_init >= m.functions.size())
            fk(EK_CHANGE, "meta init refers to a function outside the image");
    }
    if (h.flags & FLAG_RUNTIME_SLOTS) {
        const uint32_t n = take_u32("runtime slot count");
        if (n > 65536) fk(EK_CHANGE, "implausible runtime slot table");
        for (uint32_t i = 0; i < n; ++i) {
            RuntimeSlotSpec rs;
            rs.owner_func     = take_u32("slot owner");
            rs.dispatch_index = take_u32("slot index");
            rs.default_impl   = take_u32("slot default");
            m.runtime_slots.push_back(rs);
        }
    }
    if (h.flags & FLAG_CHANGE_SETS) {
        const uint32_t n = take_u32("change set count");
        if (n > 65536) fk(EK_CHANGE, "implausible change set table");
        for (uint32_t i = 0; i < n; ++i) {
            ChangeSetSpec cs;
            cs.owner = take_u32("change set owner");
            cs.di    = take_u32("change set slot");
            cs.impl  = take_u32("change set impl");
            take(&cs.at_load, 1, "change set timing");
            take(&cs.kind, 1, "change set kind");
            if (cs.owner >= m.functions.size() || cs.impl >= m.functions.size())
                fk(EK_CHANGE, "change set refers to a function outside the image");
            m.change_sets.push_back(cs);
        }
    }
    if (h.flags & FLAG_DATA_SECTION) {
        const uint32_t n = take_u32("data section size");
        if (n > (64u << 20)) fk(EK_INTERNAL, "implausible data section");
        m.data.resize(n);
        if (n) take(m.data.data(), n, "data section");
    }
    if (h.flags & FLAG_EXPORT_TABLE) {
        const uint32_t n = take_u32("export count");
        if (n > 65536) fk(EK_INTERNAL, "implausible export directory");
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t len = take_u32("export name length");
            if (len > 4096) fk(EK_INTERNAL, "implausible export name");
            const uint32_t idx = take_u32("export function index");
            ExportEntry e;
            e.name = take_string(len, "export name");
            e.index = idx;
            m.exports.push_back(std::move(e));
        }
    }
    if (h.flags & FLAG_MODULE_TABLE) {
        const uint32_t nlen = take_u32("module name length");
        m.module.version_major = take_u32("module major");
        m.module.version_minor = take_u32("module minor");
        m.module.requires_jms  = take_u32("module jms requirement");
        const uint32_t plen = take_u32("module platform length");
        const uint32_t dn   = take_u32("module dependency count");
        if (nlen > 256 || plen > 64 || dn > 64)
            fk(EK_INTERNAL, "implausible module descriptor");
        m.module.name     = take_string(nlen, "module name");
        m.module.platform = take_string(plen, "module platform");
        for (uint32_t i = 0; i < dn; ++i) {
            const uint32_t l = take_u32("dependency name length");
            if (l > 256) fk(EK_INTERNAL, "implausible dependency name");
            m.module.deps.push_back(take_string(l, "dependency"));
        }
    }
    if (h.flags & FLAG_FEATURE_TABLE) {
        m.module.features = take_u32("feature mask");
        const uint32_t tlen = take_u32("feature text length");
        if (tlen > 128) fk(EK_INTERNAL, "implausible feature text");
        m.feature_text = take_string(tlen, "feature text");
        // An image that needs a subsystem this runtime was built without is
        // refused HERE, with a name, instead of failing on an unknown opcode.
        const uint32_t missing = m.module.features & ~host_features();
        if (missing)
            fk(EK_INTERNAL, 
                "image requires feature(s) this runtime was built without: " +
                feature_list(missing) + " (image needs: " +
                feature_list(m.module.features) + ", host has: " +
                feature_list(host_features()) + ")");
    }
    if (h.flags & FLAG_CLASS_LAYOUT) {
        m.class_layout_hash = take_u32("class layout hash");
        m.has_class_layout = true;
    }
    if (h.flags & FLAG_ORIGIN_TABLE) {
        const uint32_t n = take_u32("origin count");
        if (n > 70000) fk(EK_INTERNAL, "implausible origin count");
        for (uint32_t i = 0; i < n; ++i) {
            Origin o;
            const uint32_t nl = take_u32("origin name length");
            o.line = take_u32("origin line");
            o.name = take_string(nl, "origin name");
            m.origins.push_back(std::move(o));
        }
    }
    if (h.flags & FLAG_IMPORT_TABLE) {
        const uint32_t n = take_u32("import count");
        if (n > 65536) fk(EK_INTERNAL, "implausible import table");
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t nlen = take_u32("import name length");
            const uint32_t slen = take_u32("import signature length");
            ImportDecl im;
            im.virtual_index = take_u32("import virtual index");
            const uint32_t pn = take_u32("import parameter count");
            if (nlen > 4096 || slen > 256 || pn > 64)
                fk(EK_INTERNAL, "implausible import record");
            take(&im.ret, 1, "import return type");
            im.name = take_string(nlen, "import name");
            im.sig  = take_string(slen, "import signature");
            im.params.resize(pn);
            if (pn) take(im.params.data(), pn, "import parameter types");
            m.imports.push_back(std::move(im));
        }
    }

    if ((h.flags & FLAG_HOOK_TABLE) && h.version >= 3) {
        uint32_t n = take_u32("hook table count");
        if (n > 4096) fk(EK_INTERNAL, "implausible hook table size");
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t olen = take_u32("hook object length");
            const uint32_t mlen = take_u32("hook member length");
            const uint32_t clen = take_u32("hook condition length");
            if (olen > 256 || mlen > 256 || clen > 512)
                fk(EK_INTERNAL, "implausible hook string length");
            uint8_t is_edit = 0;
            take(&is_edit, sizeof(is_edit), "hook kind");
            HookDecl k;
            k.is_edit = is_edit;
            k.object  = take_string(olen, "hook object");
            k.member  = take_string(mlen, "hook member");
            k.cond    = take_string(clen, "hook condition");
            m.hooks.push_back(std::move(k));
        }
    }

    // Every symbol signature is also checked against the struct table here.
    for (const auto& s : m.ffi_syms)
        check_signature_structs(s.signature, m.ffi_structs, "symbol " + s.name);

    // A module says what it needs; refusing here is the only chance, because
    // the IR below may use instructions this runtime does not have.
    if (!m.module.name.empty()) {
        if (m.module.requires_jms > MSRT_VERSION)
            fk(EK_INTERNAL, "module '" + m.module.name +
                           "' requires JMS image v" +
                           std::to_string(m.module.requires_jms) +
                           ", this runtime is v" + std::to_string(MSRT_VERSION));
        if (!m.module.platform.empty() &&
            m.module.platform != current_platform().name)
            fk(EK_INTERNAL, "module '" + m.module.name + "' is built for platform '" +
                           m.module.platform + "', this host is '" +
                           current_platform().name + "'");
    }

    if (h.entry_index >= m.functions.size())
        fk(EK_RANGE, "entry_index out of range");

    // Resolve placeholders into the WORK COPY only. The OS-mapped image stays untouched (INV-2).
    for (const auto& ph : m.placeholders) {
        if (ph.stage == RS_RUNTIME) {
            // 2.8 / 4.6: RS_RUNTIME never reaches the IR. It creates a
            // writable dispatch-slot binding instead.
            const IRInst& inst = m.functions[ph.func_index].insts[ph.inst_index];
            RuntimeSlotSpec rs;
            rs.default_impl = static_cast<uint32_t>(ph.value);
            if (inst.opcode == IR_DISPATCH) {
                rs.owner_func     = static_cast<uint32_t>(inst.imm);
                rs.dispatch_index = inst.src1;
            } else {
                rs.owner_func     = ph.func_index;
                rs.dispatch_index = 0;
            }
            m.runtime_slots.push_back(rs);
            continue;
        }
        m.functions[ph.func_index].insts[ph.inst_index].imm = ph.value;
    }
    return m;
}

LoadedMsrt load_msrt(const std::string& path) {
    return load_msrt_impl(ReadOnlyImage::map(path), path);
}

LoadedMsrt load_msrt_bytes(std::vector<uint8_t> bytes, const std::string& name) {
    return load_msrt_impl(ReadOnlyImage::from_bytes(std::move(bytes)), name);
}

std::vector<SigDecl> read_image_signatures(const std::string& path) {
    return load_msrt(path).sigs;
}

std::string dump_msrt(const LoadedMsrt& m) {
    std::ostringstream os;
    os << "JMS " << (std::memcmp(m.header.magic, "MDLL", 4) == 0 ? "mdll"
                                                               : "msrt")
       << " v" << m.header.version << "  " << m.path << "\n"
       << "  bytes=" << m.image_size
       << "  hash=0x" << std::hex << m.header.content_hash << std::dec << " (verified)\n"
       << "  entry=" << m.header.entry_index
       << "  funcs=" << m.header.func_count
       << "  abis=" << m.header.abi_count
       << "  placeholders=" << m.header.placeholder_count
       << "  changes=" << m.changes.size()
       << "  runtime_slots=" << m.runtime_slots.size()
       << "  flags=0x" << std::hex << m.header.flags << std::dec << "\n";
    // What this image REQUIRES: empty means it runs on a bare runtime.
    if (m.header.flags & FLAG_FEATURE_TABLE)
        os << "  features=" << (m.feature_text.empty() ? "-" : m.feature_text)
           << "  host=" << feature_list(host_features()) << "\n";
    // Class descriptions live in the bundle, not in the image; when the loader
    // was handed them, a dump shows the layout a field offset refers to.
    if (!m.origins.empty()) {
        os << "  origins=" << m.origins.size() << "\n";
        for (size_t i = 0; i < m.origins.size(); ++i)
            os << "    [" << (i + 1) << "] " << m.origins[i].name
               << ":" << m.origins[i].line << "\n";
    }
    if (!m.classes.empty() || m.has_class_layout) {
        os << "  classes=" << m.classes.size();
        if (m.has_class_layout)
            os << "  layout=0x" << std::hex << m.class_layout_hash << std::dec;
        os << "\n";
        for (const auto& c : m.classes) {
            os << "    " << c.name << "  id=" << c.id
               << "  size=" << c.size << "  align=" << c.align
               << "  fields=" << c.fields.size();
            if (c.flags & CLASS_TEMPLATE_RECORD) os << " template";
            if (c.flags & CLASS_HAS_PADDING)     os << " padded";
            os << "\n";
            for (const auto& f : c.fields)
                os << "      +" << f.offset << " " << class_type_code_name(f.type)
                   << (f.type_name.empty() ? "" : " " + f.type_name)
                   << " " << f.name << " (" << f.size << "B)\n";
            if (c.tail_pad) os << "      tail_pad " << c.tail_pad << "B\n";
        }
    }
    if (!m.module.name.empty())
        os << "  module=" << m.module.name
           << " v" << m.module.version_major << "." << m.module.version_minor
           << (m.module.platform.empty() ? "" : " platform=" + m.module.platform)
           << "\n";

    // v4 contract surfaces: what the module exports, what still has holes, and
    // which operator bindings it carries.
    if (!m.sigs.empty()) {
        size_t exported = 0, holes = 0;
        for (const auto& g : m.sigs) {
            if (g.flags & SigDecl::kExported) ++exported;
            if (g.flags & SigDecl::kHoles) ++holes;
        }
        os << "  sigs=" << m.sigs.size() << " exported=" << exported
           << " holes=" << holes << "\n";
        if (m.sigs.size() <= 16) {
            os << "    exports:";
            for (const auto& g : m.sigs) {
                if (!(g.flags & SigDecl::kExported)) continue;
                os << " " << g.name << "@" << g.index;
                if (g.flags & SigDecl::kEntry) os << "(entry)";
            }
            os << "\n";
        }
        for (const auto& g : m.sigs) {
            if (!(g.flags & SigDecl::kHoles)) continue;
            os << "    hole " << g.name << "(";
            for (size_t i = 0; i < g.params.size(); ++i) {
                if (i) os << ", ";
                if (g.params[i] == 9 && i < g.param_names.size() &&
                    !g.param_names[i].empty())
                    os << g.param_names[i];
                else
                    os << type_code_name(g.params[i]);
            }
            os << ")\n";
        }
    }
    if (!m.module.name.empty()) {
        os << "  module=" << m.module.name << " v" << m.module.version_major
           << "." << m.module.version_minor
           << " requires_jms=" << m.module.requires_jms
           << " platform=" << (m.module.platform.empty() ? "any" : m.module.platform)
           << "\n";
        if (!m.module.deps.empty()) {
            os << "  deps:";
            for (const auto& d : m.module.deps) os << " " << d;
            os << "\n";
        }
    }
    if (!m.imports.empty()) {
        os << "  imports=" << m.imports.size() << "\n";
        for (const auto& im : m.imports)
            os << "    need " << im.name << " " << im.sig
               << " @virtual " << im.virtual_index << "\n";
    }
    if (!m.logic.empty()) {
        os << "  logic:";
        for (const auto& l : m.logic)
            os << " " << l.op << "@" << type_code_name(l.type)
               << "->" << l.func;
        os << "\n";
    }

    for (size_t fi = 0; fi < m.functions.size(); ++fi) {
        const auto& f = m.functions[fi];
        os << "[" << fi << "] " << (f.name.empty() ? "<anon>" : f.name)
           << "  insts=" << f.insts.size()
           << "  regs=" << f.reg_count
           << "  spill=" << f.spill_count
           << "  scopes=" << f.scopes.size() << "\n";
        for (size_t pc = 0; pc < f.insts.size(); ++pc) {
            const IRInst& in = f.insts[pc];
            // src1 holds a numeric hint (level / dispatch_index) for two opcodes.
            std::string a_field =
                (in.opcode == IR_POOL_ALLOC || in.opcode == IR_DISPATCH ||
                 in.opcode == IR_FFI_CALL)
                ? "#" + std::to_string(static_cast<int>(in.src1))
                : reg_str(in.src1);
            os << "  " << std::right << std::setw(4) << std::setfill('0') << pc << "  "
               << std::left << std::setw(18) << std::setfill(' ') << opcode_name(in.opcode)
               << " d=" << std::left << std::setw(4) << reg_str(in.dst)
               << " a=" << std::setw(4) << a_field
               << " b=" << std::setw(4) << reg_str(in.src2)
               << " imm=" << in.imm;
            // Comparison relation / STR_FMT format kind live in flags.
            if (in.flags) os << " f=" << static_cast<int>(in.flags);
            // origin id ("IR + package name")
            const uint32_t oid = static_cast<uint32_t>(in.reserved[0]) |
                                 (static_cast<uint32_t>(in.reserved[1]) << 8);
            if (oid) os << " o=" << oid;
            os << "\n";
        }
    }
    if (!m.placeholders.empty()) {
        os << "placeholders:\n";
        for (size_t i = 0; i < m.placeholders.size(); ++i) {
            const auto& ph = m.placeholders[i];
            os << "  [" << i << "] " << placeholder_name(ph.kind)
               << " offset=0x" << std::hex << ph.offset << std::dec
               << " stage=" << stage_str(ph.stage)
               << " value=" << ph.value
               << " -> " << m.functions[ph.func_index].name
               << "[" << ph.inst_index << "]"
               << (ph.stage == RS_RUNTIME
                       ? "  (bound to a dispatch slot, never patched into IR)"
                       : "  (patched at load)") << "\n";
        }
    }
    if (!m.abis.empty()) {
        os << "abi decls:\n";
        for (const auto& a : m.abis)
            os << "  " << a.abi_name << "  lib=" << (a.lib_name.empty() ? "<registry>" : a.lib_name) << "\n";
    }
    if (!m.changes.empty()) {
        os << "change main table (dispatch slots):\n";
        for (const auto& c : m.changes)
            os << "  owner=" << c.owner_func << " di=" << c.dispatch_index
               << " -> impl=" << c.impl_func << "\n";
    }
    if (!m.ffi_syms.empty() || !m.ffi_fields.empty() ||
        !m.ffi_structs.empty() || !m.ffi_callbacks.empty()) {
        os << "ffi decls (read-only image; addresses resolved at load):\n";
        for (const auto& s : m.ffi_syms)
            os << "  sym   " << s.name << "  " << s.signature
               << "  abi=" << s.abi_index << "\n";
        for (const auto& f : m.ffi_fields)
            os << "  field " << f.name << "  off=" << f.offset
               << "  width=" << f.width << "  type=" << ffi_type_name(f.type)
               << "  abi=" << f.abi_index << "\n";
        for (const auto& s : m.ffi_structs) {
            os << "  struct " << s.name << "  size=" << s.size
               << "  align=" << s.align << "  abi=" << s.abi_index << "\n";
            for (const auto& f : s.fields)
                os << "    " << f.name << "  off=" << f.offset
                   << "  type=" << ffi_type_name(f.type) << "\n";
        }
        for (const auto& c : m.ffi_callbacks)
            os << "  callback " << c.name << "  " << c.signature
               << "  abi=" << c.abi_index << "\n";
    }
    return os.str();
}

// ---------------------------------------------------------------------------
// Specification conformance self-test (4.6 / 5.1)
// ---------------------------------------------------------------------------
bool spec_protocol_selftest() {
    // 4.6: main table frozen at load time; runtime rebinding touches only the
    // writable slot page / extension chain and never grows the main table.
    std::vector<ChangeSpec> specs = {{0, 0, 2}};
    std::vector<RuntimeSlotSpec> rslots = {{0, 0, 0}};
    ChangeTable ct(specs, 3, rslots);
    if (!ct.frozen() || ct.runtime_slot_count() != 1) return false;
    const size_t main_size = ct.main_size(0);
    if (ct.dispatch(0, 0) != 2) return false;
    ct.register_ext(0, 0, 1);
    if (ct.dispatch(0, 0) != 1 || ct.main_size(0) != main_size) return false;
    ct.unregister_ext(0, 0);
    if (ct.dispatch(0, 0) != 2) return false;          // falls back to main
    ct.register_ext(0, 99, 1);                          // out-of-range -> ext
    if (ct.main_size(0) != main_size || ct.ext_count(0) != 1) return false;
    if (ct.dispatch(0, 99) != 1 || !ct.has(0, 99)) return false;
    ct.unregister_ext(0, 99);
    if (ct.has(0, 99)) return false;

    // Two libraries may extend the same slot: the later registration wins, and
    // dropping one leaves the other in place (what a dynamic unload needs).
    ct.register_ext(0, 99, 1, 7);
    ct.register_ext(0, 99, 3, 8);
    if (ct.dispatch(0, 99) != 3) return false;
    if (ct.ext_count(0) != 2) return false;
    ct.unregister_lib(8);
    if (ct.dispatch(0, 99) != 1) return false;
    ct.unregister_lib(7);
    if (ct.has(0, 99)) return false;

    // Memory v2: RAM never moves; demotion moves payload to FLASH and back.
    MemoryPool pool;
    int64_t a = pool.alloc(1, 64);
    if (pool.level_of(a) != 1 || !pool.exposes_raw_ptr(a)) return false;
    uint8_t* p0 = pool.get(a)->data;
    for (int i = 0; i < 100; ++i)                       // address stability
        if (pool.get(a)->data != p0) return false;
    pool.get(a)->data[0] = 0xAB;
    if (pool.flash_blocks() != 0 || pool.ram_blocks() != 1) return false;

    if (!pool.demote(a)) return false;
    if (pool.flash_blocks() != 1 || pool.ram_blocks() != 0) return false;
    if (pool.level_of(a) != 6 || pool.exposes_raw_ptr(a)) return false;
    if (pool.get(a)->data[0] != 0xAB) return false;    // transparent load
    if (pool.flash_blocks() != 0 || pool.loads() == 0) return false;
    if (pool.demotions() != 1) return false;

    // A pinned or nofrag block must never be demoted.
    int64_t c1 = pool.alloc_ex(32, true);
    int64_t c2 = pool.alloc_ex(32, true);
    pool.pin(c2);
    if (pool.demote(c2)) return false;
    if (!pool.demote(c1)) return false;

    // collect(): only tracked blocks whose coldness crosses the threshold.
    int64_t cold1 = pool.alloc_ex(32, true);
    int64_t cold2 = pool.alloc_ex(32, true);
    pool.track(cold1);
    pool.track(cold2);
    pool.pin(cold2);
    MemoryPool::Hint h;
    h.k_idle = 1.0;                                     // 1 ms of idleness
    pool.set_hint(h);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    if (pool.collect() == 0) return false;
    if (pool.state_of(cold1) != MemoryPool::FLASH) return false;
    if (pool.state_of(cold2) != MemoryPool::RAM) return false;

    return true;
}

// ---------------------------------------------------------------------------
// LogicStack
// ---------------------------------------------------------------------------
void LogicStack::push(int64_t v) { data_.push_back(v); }
int64_t LogicStack::pop() {
    if (data_.empty()) fk(EK_INTERNAL, "logic stack underflow");
    int64_t v = data_.back();
    data_.pop_back();
    return v;
}
void LogicStack::logic_and() {
    int64_t b = pop(), a = pop();
    push((a != 0 && b != 0) ? 1 : 0);
}
void LogicStack::logic_or() {
    int64_t b = pop(), a = pop();
    push((a != 0 || b != 0) ? 1 : 0);
}
void LogicStack::logic_not() { push(pop() ? 0 : 1); }
void LogicStack::scope_push() {
    sc_frames_.push_back(sc_);
    sc_ = false;
}
void LogicStack::scope_pop() {
    if (sc_frames_.empty()) fk(EK_INTERNAL, "logic scope underflow");
    sc_ = sc_frames_.back();
    sc_frames_.pop_back();
}
void LogicStack::clear() {
    data_.clear();
    sc_frames_.clear();
    sc_ = false;
}

// ---------------------------------------------------------------------------
// MemoryPool (whitepaper 5.1: six residency / locality levels)
// ---------------------------------------------------------------------------
// L1 is value/frame residency (scalar replacement, 2.7); the interpreting
// Memory model v2. RAM holds executable data and never moves; FLASH holds
// demoted (cold, long-resident) payloads. There is no compaction and no
// automatic reclamation: `free` is explicit, `$Core::GC` only demotes.
MemoryPool::MemoryPool() {
    // Reserve once so Block addresses stay stable for the whole run.
    blocks_.reserve(kBlockReserve);
    arena_.reserve(1u << 20);       // 1 MiB initial arena, grows geometrically
    // Strict cold access: touching a demoted block is an error instead of a
    // silent FLASH->RAM reload. Opt in with JMS_COLD_STRICT=1 so the default
    // hot path keeps its transparent-load semantics.
    if (std::getenv("JMS_COLD_STRICT")) cold_access_ = ColdAccess::kStrict;
    // Optional disk-backed FLASH. Default stays RAM-only so existing programs
    // keep their latency; opt in with JMS_FLASH_DISK=1 and optionally redirect
    // the directory with JMS_FLASH_DIR.
    if (std::getenv("JMS_FLASH_DISK")) {
        disk_flash_ = true;
        const char* dir = std::getenv("JMS_FLASH_DIR");
        flash_dir_ = (dir && *dir) ? dir : (os_exe_dir() + "/jms_flash");
        std::error_code ec;
        std::filesystem::create_directories(flash_dir_, ec);
        if (ec) disk_flash_ = false;   // fall back to RAM if no directory
    }
}

std::string MemoryPool::flash_path(int64_t index) const {
    char name[40];
    std::snprintf(name, sizeof(name), "flash_%016llx.bin",
                  static_cast<unsigned long long>(index));
    return (std::filesystem::path(flash_dir_) / name).string();
}

uint64_t MemoryPool::now_ms() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

// Arena allocation: first-fit over freed spans, else a bump from arena_used_.
// Everything is 8-byte aligned so an int64 slot never straddles a boundary.
uint8_t* MemoryPool::arena_take(uint32_t size) {
    const uint32_t need = (size + 7u) & ~7u;
    for (size_t i = 0; i < spans_.size(); ++i) {
        if (spans_[i].len < need) continue;
        const uint32_t off = spans_[i].off;
        spans_[i].off += need;
        spans_[i].len -= need;
        if (spans_[i].len == 0) spans_.erase(spans_.begin() + static_cast<long>(i));
        std::memset(arena_.data() + off, 0, need);
        return arena_.data() + off;
    }
    if (arena_used_ + need > arena_.size()) {
        // Grow geometrically; the arena never moves existing bytes because the
        // copy below re-homes nothing -- data pointers are computed from
        // arena_.data() at allocation time, so a realloc would invalidate them.
        // Therefore growth happens BEFORE any block points into the new tail,
        // and old bytes are copied to the same offsets in the new buffer.
        const size_t want = std::max<size_t>(arena_.size() * 2, arena_used_ + need);
        std::vector<uint8_t> bigger(want, 0);
        // Capture the OLD base BEFORE the vector is replaced: computing
        // `b.data - arena_.data()` after the move subtracts a pointer into a
        // freed buffer from one into the new buffer (UB, and the offset comes
        // out garbage -- it corrupted filesystem path strings in lang_fs).
        uint8_t* old_base = arena_.empty() ? nullptr : arena_.data();
        if (old_base) std::memcpy(bigger.data(), old_base, arena_used_);
        arena_ = std::move(bigger);
        // Existing blocks must be re-pointed: their offsets are unchanged.
        if (old_base) {
            for (auto& b : blocks_)
                if (b.alive && b.data && b.state == RAM)
                    b.data = arena_.data() + (b.data - old_base);
        }
    }
    const uint32_t off = static_cast<uint32_t>(arena_used_);
    arena_used_ += need;
    std::memset(arena_.data() + off, 0, need);
    return arena_.data() + off;
}

void MemoryPool::arena_give(uint8_t* p, uint32_t size) {
    if (!p || size == 0) return;
    const uint32_t need = (size + 7u) & ~7u;
    const uint32_t off = static_cast<uint32_t>(p - arena_.data());
    Span sp{off, need};
    // Insert sorted by offset, then merge with both neighbours so a freed
    // block does not fragment the arena.
    size_t i = 0;
    while (i < spans_.size() && spans_[i].off < off) ++i;
    spans_.insert(spans_.begin() + static_cast<long>(i), sp);
    for (size_t k = 0; k + 1 < spans_.size();) {
        if (spans_[k].off + spans_[k].len == spans_[k + 1].off) {
            spans_[k].len += spans_[k + 1].len;
            spans_.erase(spans_.begin() + static_cast<long>(k + 1));
        } else {
            ++k;
        }
    }
}

bool MemoryPool::alloc_ram(uint32_t size, bool frag, int64_t& out_handle,
                          uint8_t type, uint8_t cls, uint32_t depth) {
    if (size == 0 || size > (1u << 24)) return false;
    if (ram_used_ + size > ram_cap_) return false;
    // Reallocation would invalidate every Block* the runtime is holding.
    if (blocks_.size() >= kBlockReserve)
        fk(EK_POOL, "pool block limit reached (" +
                        std::to_string(kBlockReserve) + ")");
    Block b;
    b.data   = arena_take(size);
    b.alive  = true;
    b.state  = RAM;
    b.frag   = frag;
    b.size   = size;
    b.htype  = type;
    b.hclass = cls;
    b.alloc_depth = depth;
    b.last_access_ms = now_ms();
    b.cold   = 0.0;
    ram_used_ += size;
    blocks_.push_back(b);
    out_handle = make_handle(type, cls,
                             static_cast<uint64_t>(blocks_.size()));
    return true;
}

int64_t MemoryPool::alloc_typed(uint8_t type, uint8_t cls, uint32_t size,
                                bool frag, uint32_t depth) {
    int64_t h = 0;
    if (!alloc_ram(size, frag, h, type, cls, depth))
        fk(EK_POOL, "pool exhausted: cannot allocate " + std::to_string(size) +
                       " bytes in RAM");
    return h;
}

int64_t MemoryPool::alloc(uint8_t /*level*/, uint32_t size) {
    return alloc_typed(HT_RAW, 0, size, true);
}

int64_t MemoryPool::alloc_ex(uint32_t size, bool frag) {
    return alloc_typed(HT_RAW, 0, size, frag);
}

MemoryPool::Block* MemoryPool::get(int64_t handle) {
    const uint64_t idx = handle_index(static_cast<uint64_t>(handle));
    if (idx == 0 || idx > blocks_.size()) return nullptr;
    return get_by_index(idx, cold_access_ != ColdAccess::kStrict);
}

MemoryPool::Block* MemoryPool::get_by_index(uint64_t idx, bool allow_load) {
    Block* b = &blocks_[idx - 1];
    if (!b->alive) return nullptr;
    if (b->state == FLASH) {
        if (!allow_load)
            fk(EK_HANDLE, "demoted block accessed (JMS_COLD_STRICT): "
                          "call $Core::GC::load(h) first");
        auto it = flash_.find(static_cast<int64_t>(idx));
        if (it == flash_.end())
            fk(EK_HANDLE, "FLASH block has no backing bytes (corrupt handle)");
        b->data = arena_take(b->size);
        if (disk_flash_) {
            auto fit = flash_files_.find(static_cast<int64_t>(idx));
            if (fit == flash_files_.end())
                fk(EK_IO, "FLASH block has no backing file (corrupt handle)");
            if (std::getenv("JMS_FLASH_FAIL_READ"))
                fk(EK_IO, "FLASH read failed (JMS_FLASH_FAIL_READ)");
            std::ifstream in(fit->second, std::ios::binary);
            if (!in) fk(EK_IO, "cannot open FLASH file: " + fit->second);
            in.read(reinterpret_cast<char*>(b->data), b->size);
            if (!in)
                fk(EK_IO, "short FLASH read: " + fit->second);
            ++flash_read_ops_;
            flash_read_bytes_ += b->size;
            flash_files_.erase(fit);
        } else {
            std::memcpy(b->data, it->second.data(), b->size);
            it->second = {};
        }
        flash_.erase(it);
        flash_used_ -= b->size;
        ram_used_   += b->size;
        b->state = RAM;
        ++loads_;
    }
    if (b->tracked) {
        ++b->access_count;
        b->last_access_ms = now_ms();
    }
    return b;
}

MemoryPool::Block* MemoryPool::get_typed(int64_t handle, uint8_t expect,
                                         int64_t& why) {
    const uint8_t got = handle_type(static_cast<uint64_t>(handle));
    if (got == HT_RAW) { why = EK_NONE; return get(handle); }   // legacy: no tag
    if (got != expect) { why = EK_TYPE; return nullptr; }
    why = EK_NONE;
    return get(handle);
}

int64_t MemoryPool::str_literal(uint32_t data_offset, const uint8_t* src,
                                size_t len, uint32_t padded_size) {
    auto it = str_literals_.find(data_offset);
    if (it != str_literals_.end()) return it->second;
    const int64_t h = alloc_typed(HT_STR, 0, padded_size, true);
    Block* b = get(h);
    if (len) std::memcpy(b->data, src, len);
    std::memset(b->data + len, 0, padded_size - len);
    str_literals_[data_offset] = h;
    return h;
}


const MemoryPool::Block* MemoryPool::get_const(int64_t handle) const {
    const uint64_t idx = handle_index(static_cast<uint64_t>(handle));
    if (idx == 0 || idx > blocks_.size()) return nullptr;
    const Block& b = blocks_[idx - 1];
    return b.alive ? &b : nullptr;
}

void MemoryPool::free(int64_t handle) {
    const uint64_t idx = handle_index(static_cast<uint64_t>(handle));
    if (idx == 0 || idx > blocks_.size()) return;
    Block& b = blocks_[idx - 1];
    if (!b.alive) return;
    if (b.state == RAM) {
        arena_give(b.data, b.size);
        ram_used_ = (ram_used_ >= b.size) ? ram_used_ - b.size : 0;
    } else {
        flash_used_ = (flash_used_ >= b.size) ? flash_used_ - b.size : 0;
        if (disk_flash_) {
            auto fit = flash_files_.find(static_cast<int64_t>(idx));
            if (fit != flash_files_.end()) {
                std::error_code ec;
                std::filesystem::remove(fit->second, ec);   // best effort: handle is dead
                flash_files_.erase(fit);
            }
        }
        flash_.erase(static_cast<int64_t>(idx));
    }
    b.data  = nullptr;
    b.alive = false;
}

uint8_t MemoryPool::state_of(int64_t handle) const {
    const Block* b = get_const(handle);
    return b ? static_cast<uint8_t>(b->state) : 255;
}
uint8_t MemoryPool::level_of(int64_t handle) const {
    const Block* b = get_const(handle);
    if (!b) return 0;
    return b->state == RAM ? 1 : 6;
}
bool MemoryPool::exposes_raw_ptr(int64_t handle) const {
    const Block* b = get_const(handle);
    return b && b->state == RAM;   // demoted payload lives in flash only
}
void MemoryPool::rollback_to(size_t wm, const std::vector<int64_t>& keep) {
    // Allocation-only rollback (writing is NOT undone; that needs try(wundo)).
    // C6: handles that escaped the try and are still live are preserved.
    auto preserved = [&](size_t idx) {
        for (int64_t h : keep)
            if (handle_index(static_cast<uint64_t>(h)) == idx) return true;
        return false;
    };
    for (size_t i = wm; i < blocks_.size(); ++i)
        if (blocks_[i].alive && !preserved(i + 1))
            free(make_handle(blocks_[i].htype, blocks_[i].hclass, i + 1));
}

void MemoryPool::rollback_to_depth(uint32_t depth) {
    // Ownership-correct rollback: only blocks allocated AT OR BELOW this frame
    // depth are released (i.e. inside the try body and its callees). A block
    // that predates the try survives, however much the try reused it.
    for (size_t i = 0; i < blocks_.size(); ++i)
        if (blocks_[i].alive && blocks_[i].alloc_depth >= depth)
            free(make_handle(blocks_[i].htype, blocks_[i].hclass, i + 1));
}
size_t MemoryPool::live_count() const {
    size_t n = 0;
    for (const auto& b : blocks_) if (b.alive) ++n;
    return n;
}
size_t MemoryPool::ram_blocks() const {
    size_t n = 0;
    for (const auto& b : blocks_) if (b.alive && b.state == RAM) ++n;
    return n;
}
size_t MemoryPool::flash_blocks() const {
    size_t n = 0;
    for (const auto& b : blocks_) if (b.alive && b.state == FLASH) ++n;
    return n;
}

MemoryPool::Block* MemoryPool::block_meta(int64_t handle) {
    const uint64_t idx = handle_index(static_cast<uint64_t>(handle));
    if (idx == 0 || idx > blocks_.size()) return nullptr;
    Block* b = &blocks_[idx - 1];
    return b->alive ? b : nullptr;
}

bool MemoryPool::track(int64_t handle) {
    Block* b = block_meta(handle);
    if (!b) return false;
    b->tracked = true;
    b->last_access_ms = now_ms();
    return true;
}
void MemoryPool::untrack(int64_t handle) {
    Block* b = block_meta(handle);
    if (b) b->tracked = false;
}
bool MemoryPool::pin(int64_t handle) {
    Block* b = block_meta(handle);
    if (!b) return false;
    b->pinned = true;
    return true;
}
void MemoryPool::unpin(int64_t handle) {
    Block* b = block_meta(handle);
    if (b) b->pinned = false;
}

bool MemoryPool::demote(int64_t handle) {
    Block* b = block_meta(handle);   // never silently warm a FLASH block
    if (!b || b->state != RAM) return false;
    if (b->pinned || !b->frag) return false;        // continuous/foreign-visible
    if (flash_used_ + b->size > flash_cap_) return false;
    const int64_t idx = static_cast<int64_t>(handle_index(
        static_cast<uint64_t>(handle)));
    std::vector<uint8_t> payload;                  // RAM mode only
    if (disk_flash_) {
        // Write BEFORE releasing RAM: a full/read-only disk must leave the
        // block intact rather than turning it into a lost handle.
        if (std::getenv("JMS_FLASH_FAIL_WRITE")) return false;
        const std::string path = flash_path(idx);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(reinterpret_cast<const char*>(b->data), b->size);
        out.close();
        if (!out) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
            return false;
        }
        flash_files_[idx] = path;
        ++flash_write_ops_;
        flash_write_bytes_ += b->size;
    } else {
        payload.assign(b->data, b->data + b->size);
    }
    arena_give(b->data, b->size);
    b->data = nullptr;
    b->state = FLASH;
    ram_used_   = (ram_used_ >= b->size) ? ram_used_ - b->size : 0;
    flash_used_ += b->size;
    flash_[idx] = std::move(payload);              // residency marker in disk mode
    ++demotions_;
    return true;
}

bool MemoryPool::load(int64_t handle) {
    const Block* cb = get_const(handle);
    if (!cb || cb->state != FLASH) return false;
    // Explicit load must work in BOTH policies -- it is the user's way to
    // opt back in after a strict-mode access was refused.
    Block* b = get_by_index(handle_index(static_cast<uint64_t>(handle)), true);
    return b && b->state == RAM;
}

// Coldness is an exponential-decay estimate: e is the natural base because the
// decay of "recently used" over time is multiplicative, not linear.
//   decay = exp(-idle / tau)        tau = Hint::k_idle
//   cold  = 100 * (1 - decay) / (1 + ln(1 + access_count))
// Fresh blocks score 0; long-idle blocks approach 100; hot blocks stay low.
double MemoryPool::coldness(int64_t handle) const {
    const Block* b = get_const(handle);
    if (!b) return 100.0;
    const double idle  = static_cast<double>(now_ms() - b->last_access_ms);
    const double tau   = hint_.k_idle > 0 ? hint_.k_idle : 1.0;
    const double decay = std::exp(-idle / tau);
    return 100.0 * (1.0 - decay) / (1.0 + std::log1p(static_cast<double>(b->access_count)));
}

size_t MemoryPool::collect() {
    size_t n = 0;
    for (size_t i = 0; i < blocks_.size(); ++i) {
        Block* b = &blocks_[i];
        if (!b->alive || b->state != RAM || !b->tracked || b->pinned || !b->frag)
            continue;
        if (coldness(static_cast<int64_t>(i) + 1) < 60.0) continue;
        if (demote(static_cast<int64_t>(i) + 1)) ++n;
    }
    return n;
}

// ---------------------------------------------------------------------------
// ChangeTable / dispatch-slot protocol (whitepaper 4.6)
// ---------------------------------------------------------------------------
ChangeTable::ChangeTable(const std::vector<ChangeSpec>& specs, size_t func_count,
                         const std::vector<RuntimeSlotSpec>& runtime_slots) {
    owners_.resize(std::max<size_t>(func_count, 1));

    // Step 1: size the main table ONCE from compile-time declarations.
    // RS_RUNTIME entries never enlarge it (4.6 rule 5: no main-table growth).
    for (const auto& s : specs) {
        if (s.owner_func >= owners_.size()) continue;
        Owner& o = owners_[s.owner_func];
        if (s.dispatch_index >= o.main.size()) o.main.resize(s.dispatch_index + 1, -1);
    }
    for (const auto& s : specs) {
        if (s.owner_func >= owners_.size()) continue;
        Owner& o = owners_[s.owner_func];
        o.main[s.dispatch_index] = static_cast<int32_t>(s.impl_func);
        if (o.default_impl < 0) o.default_impl = static_cast<int32_t>(s.impl_func);
    }
    // Step 2: RS_RUNTIME placeholders bind slots, never the IR (2.8 / 4.6).
    for (const auto& r : runtime_slots) {
        if (r.owner_func >= owners_.size()) continue;
        Owner& o = owners_[r.owner_func];
        if (o.default_impl < 0) o.default_impl = static_cast<int32_t>(r.default_impl);
        if (r.dispatch_index >= o.main.size()) {
            // Out-of-range runtime tags live in the extension chain, not the
            // frozen main table.
            o.ext.push_back({0, r.dispatch_index, r.default_impl});
        } else if (o.main[r.dispatch_index] < 0) {
            o.main[r.dispatch_index] = static_cast<int32_t>(r.default_impl);
        }
        ++runtime_slot_count_;
    }
    // Step 3: copy main -> writable slot page, then freeze the main table.
    for (auto& o : owners_) o.slots = o.main;
    frozen_ = true;
}
int32_t ChangeTable::resolve_impl(uint32_t owner, uint32_t di) const {
    if (owner >= owners_.size()) return -1;
    const Owner& o = owners_[owner];
    if (di < o.slots.size() && o.slots[di] >= 0)
        return o.slots[di];                               // explicit `$load`
    // Extension chain, newest first: the last library to register wins.
    for (auto it = o.ext.rbegin(); it != o.ext.rend(); ++it)
        if (it->di == di) return static_cast<int32_t>(it->impl);
    // No override and nothing in the chain: fall back to the root's own
    // default (@Lchange, or the `$none` stub). Unregistering an extension must
    // land here rather than throwing.
    return o.default_impl;
}
uint32_t ChangeTable::dispatch(uint32_t owner, uint32_t di) const {
    const int32_t impl = resolve_impl(owner, di);
    if (impl < 0)
        fk(EK_CHANGE, "change tag not found: owner=" + std::to_string(owner) +
                       " di=" + std::to_string(di));
    return static_cast<uint32_t>(impl);
}
bool ChangeTable::has(uint32_t owner, uint32_t di) const {
    if (owner >= owners_.size()) return false;
    const Owner& o = owners_[owner];
    // A default implementation is a fallback, not a registration: `has` reports
    // only explicit overrides and chain entries.
    if (di < o.slots.size() && o.slots[di] >= 0) return true;
    for (const auto& e : o.ext) if (e.di == di) return true;
    return false;
}
void ChangeTable::clear(uint32_t owner, uint32_t di) {
    if (owner >= owners_.size()) return;
    auto& o = owners_[owner];
    if (di < o.slots.size()) o.slots[di] = -1;    // drop the explicit override
    refresh_dispatch_slot(owner, di);
}

void ChangeTable::set(uint32_t owner, uint32_t di, uint32_t impl) {
    if (owner >= owners_.size()) fk(EK_RANGE, "change slot owner out of range");
    auto& o = owners_[owner];
    // The writable page grows on demand: a slot that only exists as an
    // extension entry (created from a runtime-slot declaration) still has to
    // accept `$load` without changing the frozen main table.
    if (di >= o.slots.size()) o.slots.resize(di + 1, -1);
    o.slots[di] = static_cast<int32_t>(impl);
    refresh_dispatch_slot(owner, di);
}

void ChangeTable::register_ext(uint32_t owner, uint32_t di, uint32_t impl,
                               uint32_t lib_id) {
    if (!frozen_) fk(EK_RANGE, "register_ext before the main table is frozen");
    if (owner >= owners_.size()) fk(EK_RANGE, "change owner out of range");
    Owner& o = owners_[owner];
    if (di < o.slots.size()) o.slots[di] = static_cast<int32_t>(impl);
    else o.ext.push_back({lib_id, di, impl});   // no main-table growth
    refresh_dispatch_slot(owner, di);
}
void ChangeTable::unregister_lib(uint32_t lib_id) {
    // A dynamically unloaded library drops only its own chain entries; every
    // other library keeps working and no call site needs relocating.
    for (auto& o : owners_) {
        o.ext.erase(std::remove_if(o.ext.begin(), o.ext.end(),
                                   [lib_id](const ExtEntry& e) {
                                       return e.lib_id == lib_id;
                                   }),
                    o.ext.end());
    }
    if (!dispatch_flat_.empty()) rebuild_dispatch_flat();
}
void ChangeTable::unregister_ext(uint32_t owner, uint32_t di) {
    if (owner >= owners_.size()) return;
    auto& o = owners_[owner];
    // Drop every chain entry for this slot, whichever library contributed it.
    o.ext.erase(std::remove_if(o.ext.begin(), o.ext.end(),
                               [di](const ExtEntry& e) { return e.di == di; }),
                o.ext.end());
    if (di < o.slots.size())
        o.slots[di] = o.main[di] >= 0 ? o.main[di] : o.default_impl;
    refresh_dispatch_slot(owner, di);
}

void ChangeTable::rebuild_dispatch_flat() const {
    dispatch_flat_.resize(owners_.size() * JMS_DISPATCH_DI_LIMIT, -1);
    for (size_t o = 0; o < owners_.size(); ++o)
        for (uint32_t di = 0; di < JMS_DISPATCH_DI_LIMIT; ++di)
            dispatch_flat_[o * JMS_DISPATCH_DI_LIMIT + di] =
                resolve_impl(static_cast<uint32_t>(o), di);
}
void ChangeTable::refresh_dispatch_slot(uint32_t owner, uint32_t di) const {
    if (owner < owners_.size() && di < JMS_DISPATCH_DI_LIMIT &&
        !dispatch_flat_.empty())
        dispatch_flat_[owner * JMS_DISPATCH_DI_LIMIT + di] =
            resolve_impl(owner, di);
}
void ChangeTable::fill_dispatch_desc(JmsDispatchDesc& out) const {
    rebuild_dispatch_flat();
    out.flat = dispatch_flat_.data();
    out.owner_count = static_cast<uint32_t>(owners_.size());
}
size_t ChangeTable::main_size(uint32_t owner) const {
    return owner < owners_.size() ? owners_[owner].main.size() : 0;
}
size_t ChangeTable::ext_count(uint32_t owner) const {
    return owner < owners_.size() ? owners_[owner].ext.size() : 0;
}

// ---------------------------------------------------------------------------
// Interpreter
// ---------------------------------------------------------------------------
Interpreter::Interpreter(const LoadedMsrt& m, FfiRuntime& ffi,
                         JerComponents& comps, RunOptions opt)
    : m_(m), ffi_(ffi), opt_(opt),
      pool_(*comps.pools), stack_area_(comps.stack_area), change_(*comps.change) {
    // Preallocate the frame pool so no Frame is constructed on the call path.
    // 512 is the JER's documented call-depth limit (push_frame enforced it),
    // so the pool can never need to grow during execution.
    frame_pool_.resize(512);
}

int64_t& Interpreter::slot_ref(Frame& f, uint8_t reg) {
    // Whitepaper 3.4: the low nibble is the platform-independent slot number;
    // the high nibble (class) is only a hint and does not affect slot selection.
    return f.regs[reg_index(reg)];
}
int64_t Interpreter::slot_val(const Frame& f, uint8_t reg) {
    return f.regs[reg_index(reg)];
}

void Interpreter::push_frame(uint32_t target, const Frame& caller, uint8_t ret_dst) {
    if (target >= m_.functions.size())
        fk(EK_RANGE, "call target out of range: " + std::to_string(target));
    if (frames_size() >= 512) fk(EK_RANGE, "call stack overflow");
    Frame nf;
    nf.func_index = target;
    nf.pc = 0;
    std::copy(caller.regs, caller.regs + SLOT_COUNT, nf.regs);   // pass arguments by value
    spill_init(nf, std::max<size_t>(8, m_.functions[target].spill_count), 0);
    nf.ret_dst = ret_dst;
    nf.has_ret = true;
    frames_push(std::move(nf));
}

void Interpreter::finish_frame(int64_t value) {
    bool    has_ret = frames_back().has_ret;
    uint8_t ret_dst = frames_back().ret_dst;
    frames_pop();
    if (frames_empty()) {
        result_.value = value;
        return;
    }
    Frame& caller = frames_back();
    if (has_ret) slot_ref(caller, ret_dst) = value;
    ++caller.pc;   // step over the CALL / DISPATCH instruction
}

void Interpreter::finish_frame_pair(int64_t hi, int64_t lo) {
    bool    has_ret = frames_back().has_ret;
    uint8_t ret_dst = frames_back().ret_dst;
    frames_pop();
    if (frames_empty()) {
        result_.value = hi;
        return;
    }
    Frame& caller = frames_back();
    if (has_ret) {
        slot_ref(caller, ret_dst) = hi;
        slot_ref(caller, static_cast<uint8_t>(ret_dst + 1)) = lo;
    }
    ++caller.pc;
}

// "name:line" for the instruction at (func, pc), or "" when the image carries
// no origin table or this instruction has no origin.
std::string Interpreter::origin_text(uint32_t func, uint32_t pc) const {
    if (func >= m_.functions.size()) return {};
    const LoadedFunction& fn = m_.functions[func];
    if (pc >= fn.insts.size()) return {};
    const IRInst& in = fn.insts[pc];
    const uint32_t id = static_cast<uint32_t>(in.reserved[0]) |
                        (static_cast<uint32_t>(in.reserved[1]) << 8);
    if (id == 0 || id > m_.origins.size()) return {};
    const Origin& o = m_.origins[id - 1];
    return o.name + ":" + std::to_string(o.line);
}

void Interpreter::trace(const Frame& f, const IRInst& in) {
    std::ostringstream os;
    os << "[" << f.func_index << ":" << f.pc << "] "
       << opcode_name(in.opcode)
       << " d=" << reg_str(in.dst)
       << " a=" << reg_str(in.src1)
       << " b=" << reg_str(in.src2)
       << " imm=" << in.imm << "\n";
    result_.trace_log += os.str();
}

RunResult Interpreter::run() {
    return run_loop(m_.header.entry_index, nullptr, 0);
}

int64_t Interpreter::run_function(uint32_t func_index,
                                  const int64_t* args, uint32_t argc) {
    return run_loop(func_index, args, argc).value;
}

RunResult Interpreter::run_loop(uint32_t start_func,
                                const int64_t* args, uint32_t argc) {
    result_ = RunResult{};
    err_kind_ = EK_NONE;
    frames_clear();
    logic_.clear();

    if (start_func >= m_.functions.size())
        fk(EK_RANGE, "entry function out of range");
    Frame f0;
    f0.func_index = start_func;
    spill_init(f0, std::max<size_t>(8, m_.functions[start_func].spill_count), 0);
    f0.has_ret = false;
    if (args)
        for (uint32_t i = 0; i < argc && i < SLOT_COUNT; ++i) f0.regs[i] = args[i];
    frames_push(std::move(f0));

    // The handler sits OUTSIDE the step loop: one landing pad per run instead
    // of one per instruction. `handle_error` rewinds the frame's pc, so
    // restarting the loop resumes exactly where the `catch` wants to continue.
    for (;;) {
        try {
            for (;;) {
                if (frames_empty()) return result_;
                if (step_once() == StepOutcome::DONE) return result_;
            }
        } catch (const JmsError& e) {
            // Where were we? Snapshot BEFORE unwinding: handle_error pops
            // frames, so the failing frame is gone by the time we rethrow.
            const uint32_t at_func =
                frames_empty() ? 0u : frames_back().func_index;
            const uint32_t at_pc = frames_empty() ? 0u : frames_back().pc;
            // Fatal errors bypass every handler (pool exhaustion, step budget,
            // internal faults). Everything else unwinds to the nearest `try`.
            if (e.fatal || !handle_error(e.code, e.kind)) {
                // Unhandled: report "IR + package name", so the message names
                // the `$Core::*` entry rather than only a byte offset.
                const std::string where = origin_text(at_func, at_pc);
                if (where.empty()) throw;
                throw JmsError(std::string(e.what()) + "\n  at " + where,
                               e.code, e.fatal, e.kind);
            }
        }
    }
}

bool Interpreter::handle_error(int64_t code, int64_t kind) {
    err_kind_ = kind;
    while (!frames_empty()) {
        Frame& f = frames_back();
        if (!f.handlers.empty()) {
            Handler& h = f.handlers.back();
            h.caught    = true;
            h.last_code = code;
            if (h.code_slot < spill_size(f)) spill_ref(f, h.code_slot) = code;
            f.pc = h.catch_pc;
            return true;
        }
        frames_pop();        // the error crosses this frame
    }
    return false;
}

// A single deterministic IR step. Both the 3.7 template stub and the 3.3
// runtime service stub go through here, so the two execution tracks cannot
// drift apart semantically.
Interpreter::StepOutcome Interpreter::step_once() {
    if (++result_.steps > opt_.max_steps)
        fk(EK_STEP, "step limit exceeded (possible infinite loop)", true);

    {
        Frame& f = frames_back();
        const LoadedFunction& fn = m_.functions[f.func_index];
        if (f.pc >= fn.insts.size()) {   // implicit RET_VOID
            finish_frame(0);
            return frames_empty() ? StepOutcome::DONE : StepOutcome::CONTINUE;
        }

        const IRInst& in = fn.insts[f.pc];
        if (opt_.trace) trace(f, in);

        auto jump = [&](int64_t target) {
            check_jump(target, fn.insts.size());
            f.pc = static_cast<uint32_t>(target);
        };
        bool advance = true;

        switch (in.opcode) {
            // ---- data movement ----
            case IR_MOV_IMM:
            case IR_MOV_IMM64: slot_ref(f, in.dst) = in.imm; break;
            case IR_MOV_REG:   slot_ref(f, in.dst) = slot_val(f, in.src1); break;
            case IR_STACK_AREA:
                break; // compile-time hint; used at setup, no-op at runtime
            case IR_STACK_LOAD: {
                // v2 super-binding: one indexed read from the contiguous area.
                // flags&1 => static: imm already holds disp+off (byte).
                // otherwise: imm = array base disp, src2 = byte offset reg.
                uint64_t addr = static_cast<uint64_t>(in.imm);
                if (!(in.flags & 1))
                    addr += static_cast<uint64_t>(slot_val(f, in.src2));
                const uint64_t bytes = stack_area_.size() * sizeof(int64_t);
                if (addr + 8 > bytes)
                    fk(EK_RANGE, "STACK_LOAD out of bounds");
                int64_t v = 0;
                std::memcpy(&v, reinterpret_cast<const char*>(stack_area_.data()) + addr, 8);
                slot_ref(f, in.dst) = v;
                break;
            }
            case IR_STACK_STORE: {
                uint64_t addr = static_cast<uint64_t>(in.imm);
                if (!(in.flags & 1))
                    addr += static_cast<uint64_t>(slot_val(f, in.src2));
                const uint64_t bytes = stack_area_.size() * sizeof(int64_t);
                if (addr + 8 > bytes)
                    fk(EK_RANGE, "STACK_STORE out of bounds");
                const int64_t sv = slot_val(f, in.dst);
                std::memcpy(reinterpret_cast<char*>(stack_area_.data()) + addr,
                            &sv, 8);
                break;
            }
            case IR_LOAD: {
                // flags & 0x0F, when non-zero, is the HandleType this load
                // EXPECTS: a mistyped handle is a runtime fault (EK_TYPE), not
                // bytes silently read through the wrong lens. Zero = legacy.
                int64_t why = EK_NONE;
                MemoryPool::Block* b =
                    (in.flags & 0x0F)
                        ? pool_.get_typed(slot_val(f, in.src1), in.flags & 0x0F, why)
                        : pool_.get(slot_val(f, in.src1));
                if (why == EK_TYPE)
                    fk(EK_TYPE, "LOAD on a handle of the wrong type");
                if (!b) fk(EK_HANDLE, "LOAD on invalid pool handle");
                // A negative immediate selects a register-held offset (src2),
                // so dynamic subscripts need no new opcode or image format.
                size_t off = static_cast<size_t>(in.imm);
                if (in.imm < 0) {
                    if (reg_class(in.src2) != REG_ARITH)
                        fk(EK_INTERNAL, "LOAD with a dynamic offset needs a valid src2");
                    off = static_cast<size_t>(slot_val(f, in.src2));
                }
                if (off + sizeof(int64_t) > b->size)
                    fk(EK_RANGE, "LOAD out of bounds");
                int64_t v = 0;
                std::memcpy(&v, b->data + off, sizeof(v));
                slot_ref(f, in.dst) = v;
                break;
            }
            case IR_LOAD_BYTE: {
                int64_t why = EK_NONE;
                MemoryPool::Block* b =
                    (in.flags & 0x0F)
                        ? pool_.get_typed(slot_val(f, in.src1), in.flags & 0x0F, why)
                        : pool_.get(slot_val(f, in.src1));
                if (why == EK_TYPE)
                    fk(EK_TYPE, "LOAD_BYTE on a handle of the wrong type");
                if (!b) fk(EK_HANDLE, "LOAD_BYTE on invalid handle");
                const size_t off =
                    in.imm < 0 ? static_cast<size_t>(slot_val(f, in.src2))
                               : static_cast<size_t>(in.imm);
                if (off >= b->size)
                    fk(EK_RANGE, "byte index out of bounds");
                slot_ref(f, in.dst) = b->data[off];
                break;
            }
            case IR_ADDR_OF: {
                const uint64_t disp = static_cast<uint64_t>(in.imm);
                if (disp + 8 > stack_area_.size() * sizeof(int64_t))
                    fk(EK_RANGE, "ADDR_OF out of bounds");
                slot_ref(f, in.dst) = static_cast<int64_t>(
                    reinterpret_cast<uintptr_t>(stack_area_.data() +
                                                disp / sizeof(int64_t)));
                break;
            }
            case IR_POOL_ADDR: {
                int64_t why = EK_NONE;
                MemoryPool::Block* b =
                    (in.flags & 0x0F)
                        ? pool_.get_typed(slot_val(f, in.src1), in.flags & 0x0F, why)
                        : pool_.get(slot_val(f, in.src1));
                if (why == EK_TYPE)
                    fk(EK_TYPE, "POOL_ADDR on a handle of the wrong type");
                if (!b) fk(EK_HANDLE, "POOL_ADDR on invalid handle");
                const int64_t idx = in.imm < 0 ? slot_val(f, in.src2) : in.imm;
                if (idx < 0 || (idx + 1) * 8 > static_cast<int64_t>(b->size))
                    fk(EK_RANGE, "POOL_ADDR out of bounds");
                slot_ref(f, in.dst) = static_cast<int64_t>(
                    reinterpret_cast<uintptr_t>(b->data + idx * 8));
                break;
            }
            case IR_ADDR_LOAD: {
                const uintptr_t addr = static_cast<uintptr_t>(slot_val(f, in.src1));
                if (!addr) fk(EK_HANDLE, "ADDR_LOAD on null pointer");
                int64_t v = 0;
                std::memcpy(&v, reinterpret_cast<const void*>(addr), sizeof(v));
                slot_ref(f, in.dst) = v;
                break;
            }
            case IR_ADDR_STORE: {
                const uintptr_t addr = static_cast<uintptr_t>(slot_val(f, in.src1));
                if (!addr) fk(EK_HANDLE, "ADDR_STORE on null pointer");
                const int64_t v = slot_val(f, in.dst);
                std::memcpy(reinterpret_cast<void*>(addr), &v, sizeof(v));
                break;
            }
            case IR_ENV: {
                // Startup environment object and `$Core::env::*` builtins.
                // imm selects the operation (see common/jms_core.h).
                auto key_text = [&](int64_t h) -> std::string {
                    MemoryPool::Block* b = pool_.get(h);
                    if (!b) fk(EK_HANDLE, "$Core::env: invalid string key handle");
                    size_t n = 0;
                    while (n < b->size && b->data[n] != 0) ++n;
                    return std::string(reinterpret_cast<const char*>(b->data), n);
                };
                auto ensure_env = [&]() -> MemoryPool::Block* {
                    if (!env_handle_ || !pool_.get(env_handle_)) {
                        env_handle_ = pool_.alloc_typed(HT_ENV, 0, 256, true, 0);
                        pool_.track(env_handle_);
                    }
                    MemoryPool::Block* b = pool_.get(env_handle_);
                    if (!b || b->size < 16) fk(EK_HANDLE, "invalid environment object");
                    return b;
                };
                auto find_pair = [&](MemoryPool::Block* b, const std::string& k,
                                     int64_t* slot) -> bool {
                    int64_t count = 0;
                    std::memcpy(&count, b->data + 8, sizeof(count));
                    if (count < 0 || 16 + count * 16 > static_cast<int64_t>(b->size))
                        fk(EK_RANGE, "corrupt environment key table");
                    for (int64_t i = 0; i < count; ++i) {
                        const size_t off = 16 + static_cast<size_t>(i) * 16;
                        int64_t kh = 0;
                        std::memcpy(&kh, b->data + off, sizeof(kh));
                        if (key_text(kh) == k) { *slot = static_cast<int64_t>(off); return true; }
                    }
                    *slot = 16 + count * 16;
                    return false;
                };
                switch (in.imm) {
                    case 0: {  // INIT
                        env_allow_io_ = (in.flags & 0x01) != 0;
                        env_utf8_     = (in.flags & 0x02) != 0;
                        MemoryPool::Block* b = ensure_env();
                        const int64_t flags = (env_allow_io_ ? 1 : 0) |
                                              (env_utf8_ ? 2 : 0);
                        std::memcpy(b->data, &flags, sizeof(flags));
                        slot_ref(f, in.dst) = env_handle_;
                        break;
                    }
                    case 6: {  // ADOPT
                        const int64_t h = slot_val(f, in.src1);
                        MemoryPool::Block* nb = pool_.get(h);
                        if (!nb)
                            fk(EK_TYPE, "environment converter must return a valt object");
                        const int64_t old = env_handle_;
                        env_handle_ = h;
                        pool_.track(env_handle_);
                        // Keys the converter wrote through `$Core::env::set`
                        // live in the default block; carry them over.
                        if (old && old != h) {
                            MemoryPool::Block* ob = pool_.get(old);
                            if (ob) {
                                int64_t count = 0;
                                std::memcpy(&count, ob->data + 8, sizeof(count));
                                const size_t need = 16 +
                                    (count > 0 ? static_cast<size_t>(count) * 16 : 0);
                                if (need <= nb->size)
                                    std::memcpy(nb->data, ob->data, need);
                            }
                        }
                        break;
                    }
                    case 1:  // ALLOW_IO
                        slot_ref(f, in.dst) = env_allow_io_ ? 1 : 0;
                        break;
                    case 2: {  // ENCODING
                        const char* text = "UTF-8";
                        const uint32_t n = 6;   // includes NUL
                        const int64_t h = pool_.alloc_typed(HT_STR, 0, (n + 7u) & ~7u, true);
                        MemoryPool::Block* b = pool_.get(h);
                        if (!b) fk(EK_HANDLE, "cannot allocate encoding name");
                        std::memcpy(b->data, text, n);
                        slot_ref(f, in.dst) = h;
                        break;
                    }
                    case 3: {  // GET
                        MemoryPool::Block* b = ensure_env();
                        int64_t off = 0;
                        int64_t v = 0;
                        if (find_pair(b, key_text(slot_val(f, in.src1)), &off))
                            std::memcpy(&v, b->data + off + 8, sizeof(v));
                        slot_ref(f, in.dst) = v;
                        break;
                    }
                    case 4: {  // SET
                        MemoryPool::Block* b = ensure_env();
                        const std::string k = key_text(slot_val(f, in.src1));
                        int64_t off = 0;
                        const bool found = find_pair(b, k, &off);
                        if (!found) {
                            int64_t count = 0;
                            std::memcpy(&count, b->data + 8, sizeof(count));
                            if (off + 16 > static_cast<int64_t>(b->size))
                                fk(EK_RANGE, "environment key capacity exceeded");
                            const int64_t kh = pool_.alloc_typed(
                                HT_STR, 0, static_cast<uint32_t>((k.size() + 9u) & ~7u), true);
                            MemoryPool::Block* kb = pool_.get(kh);
                            if (!kb) fk(EK_HANDLE, "cannot allocate environment key");
                            std::memcpy(kb->data, k.data(), k.size());
                            kb->data[k.size()] = 0;
                            std::memcpy(b->data + off, &kh, sizeof(kh));
                            ++count;
                            std::memcpy(b->data + 8, &count, sizeof(count));
                        }
                        const int64_t v = slot_val(f, in.src2);
                        std::memcpy(b->data + off + 8, &v, sizeof(v));
                        break;
                    }
                    case 5: {  // HAS
                        MemoryPool::Block* b = ensure_env();
                        int64_t off = 0;
                        slot_ref(f, in.dst) =
                            find_pair(b, key_text(slot_val(f, in.src1)), &off) ? 1 : 0;
                        break;
                    }
                    default: fk(EK_INTERNAL, "unknown ENV operation");
                }
                break;
            }
            case IR_STORE_BYTE: {
                int64_t why = EK_NONE;
                MemoryPool::Block* b =
                    (in.flags & 0x0F)
                        ? pool_.get_typed(slot_val(f, in.src1), in.flags & 0x0F, why)
                        : pool_.get(slot_val(f, in.src1));
                if (why == EK_TYPE)
                    fk(EK_TYPE, "STORE_BYTE on a handle of the wrong type");
                if (!b) fk(EK_HANDLE, "STORE_BYTE on invalid handle");
                const size_t off =
                    in.imm < 0 ? static_cast<size_t>(slot_val(f, in.src2))
                               : static_cast<size_t>(in.imm);
                if (off >= b->size) fk(EK_RANGE, "byte index out of bounds");
                b->data[off] = static_cast<uint8_t>(slot_val(f, in.dst) & 0xFF);
                break;
            }
            case IR_STORE: {
                int64_t why = EK_NONE;
                MemoryPool::Block* b =
                    (in.flags & 0x0F)
                        ? pool_.get_typed(slot_val(f, in.src1), in.flags & 0x0F, why)
                        : pool_.get(slot_val(f, in.src1));
                if (why == EK_TYPE)
                    fk(EK_TYPE, "STORE on a handle of the wrong type");
                if (!b) fk(EK_HANDLE, "STORE on invalid pool handle");
                // A negative immediate selects a register-held offset (src2),
                // so dynamic subscripts need no new opcode or image format.
                size_t off = static_cast<size_t>(in.imm);
                if (in.imm < 0) {
                    if (reg_class(in.src2) != REG_ARITH)
                        fk(EK_INTERNAL, "STORE with a dynamic offset needs a valid src2");
                    off = static_cast<size_t>(slot_val(f, in.src2));
                }
                if (off + sizeof(int64_t) > b->size)
                    fk(EK_RANGE, "STORE out of bounds");
                // Write-undo: before clobbering the slot, remember its old
                // value in the nearest write-logging try, so `again(wundo)`
                // can put it back.
                if (!f.handlers.empty() && f.handlers.back().wundo) {
                    Handler::Undo u;
                    u.index = handle_index(
                        static_cast<uint64_t>(slot_val(f, in.src1)));
                    u.off = off;
                    std::memcpy(&u.old, b->data + off, sizeof(int64_t));
                    f.handlers.back().undos.push_back(u);
                }
                // Static STORE (and all .msa images) keep the value in src2;
                // a dynamic offset moves it to dst so src2 can hold the offset.
                int64_t v = slot_val(f, in.imm < 0 ? in.dst : in.src2);
                std::memcpy(b->data + off, &v, sizeof(v));
                break;
            }
            case IR_TABLE_JUMP: {
                // Dense dispatch: one bounds check, one table read.
                const size_t off = static_cast<size_t>(in.imm);
                if (off + 8 > m_.data.size())
                    fk(EK_INTERNAL, "TABLE_JUMP outside the data section");
                auto rd = [&](size_t o) {
                    uint32_t v = 0;
                    for (int i = 0; i < 4; ++i)
                        v |= static_cast<uint32_t>(m_.data[o + static_cast<size_t>(i)])
                             << (8 * i);
                    return v;
                };
                const uint32_t count = rd(off);
                const int64_t idx = slot_val(f, in.src1);
                uint32_t target;
                if (idx < 0 || static_cast<uint32_t>(idx) >= count)
                    target = rd(off + 4);                 // default arm
                else
                    target = rd(off + 8 + static_cast<size_t>(idx) * 4);
                if (target >= fn.insts.size())
                    fk(EK_INTERNAL, "TABLE_JUMP target out of range");
                f.pc = static_cast<uint32_t>(target);
                advance = false;
                break;
            }
            case IR_TABLE_ADD: {
                // Branchless dense dispatch: dst += deltas[idx].
                // Table: [u32 count][u32 pad][count x i64 delta] in m_.data.
                const size_t off = static_cast<size_t>(in.imm);
                if (off + 8 > m_.data.size())
                    fk(EK_INTERNAL, "TABLE_ADD outside the data section");
                uint32_t count = 0;
                std::memcpy(&count, m_.data.data() + off, 4);
                const int64_t idx = slot_val(f, in.src1);
                // Any index outside [0,count) selects the default delta,
                // stored as entry `count` (mirrors the switch's else arm).
                const uint64_t sel = (idx < 0 || static_cast<uint64_t>(idx) > count)
                    ? count : static_cast<uint64_t>(idx);
                const size_t at = off + 8 + static_cast<size_t>(sel) * 8;
                if (at + 8 > m_.data.size())
                    fk(EK_INTERNAL, "TABLE_ADD delta out of range");
                int64_t delta = 0;
                std::memcpy(&delta, m_.data.data() + at, 8);
                slot_ref(f, in.dst) = slot_val(f, in.dst) + delta;
                break;
            }
            case IR_SPILL: {
                if (in.imm < 0 || static_cast<size_t>(in.imm) >= spill_size(f))
                    fk(EK_RANGE, "SPILL slot out of range");
                spill_ref(f, static_cast<size_t>(in.imm)) = slot_val(f, in.src1);
                break;
            }
            case IR_RELOAD: {
                if (in.imm < 0 || static_cast<size_t>(in.imm) >= spill_size(f))
                    fk(EK_RANGE, "RELOAD slot out of range");
                slot_ref(f, in.dst) = spill_ref(f, static_cast<size_t>(in.imm));
                break;
            }

            // ---- arithmetic / bitwise ----
            // `flags != 0` means the right operand is the `imm` field, not a
            // register: the front end folds `x + 3` into one instruction.
            case IR_ADD: slot_ref(f, in.dst) = slot_val(f, in.src1) + alu_rhs(f, in); break;
            case IR_SUB: slot_ref(f, in.dst) = slot_val(f, in.src1) - alu_rhs(f, in); break;
            case IR_MUL: slot_ref(f, in.dst) = slot_val(f, in.src1) * alu_rhs(f, in); break;
            case IR_DIV: {
                int64_t a = slot_val(f, in.src1), b = alu_rhs(f, in);
                if (b == 0) fk(EK_ARITH, "division by zero");
                // INT64_MIN / -1 is undefined behaviour (SIGFPE on x86).
                if (a == kInt64Min && b == -1)
                    fk(EK_ARITH, "integer overflow in division");
                slot_ref(f, in.dst) = a / b;
                break;
            }
            case IR_MOD: {
                int64_t a = slot_val(f, in.src1), b = alu_rhs(f, in);
                if (b == 0) fk(EK_ARITH, "modulo by zero");
                if (a == kInt64Min && b == -1)
                    fk(EK_ARITH, "integer overflow in modulo");
                slot_ref(f, in.dst) = a % b;
                break;
            }
            case IR_NEG: slot_ref(f, in.dst) = -slot_val(f, in.src1); break;
            case IR_AND:
                slot_ref(f, in.dst) = slot_val(f, in.src1) &
                    (in.flags ? in.imm : slot_val(f, in.src2));
                break;
            case IR_OR:
                slot_ref(f, in.dst) = slot_val(f, in.src1) |
                    (in.flags ? in.imm : slot_val(f, in.src2));
                break;
            case IR_XOR:
                slot_ref(f, in.dst) = slot_val(f, in.src1) ^
                    (in.flags ? in.imm : slot_val(f, in.src2));
                break;
            case IR_NOT: slot_ref(f, in.dst) = ~slot_val(f, in.src1); break;
            case IR_SHL: {
                int64_t n = in.flags ? in.imm : slot_val(f, in.src2);
                slot_ref(f, in.dst) = (n < 0 || n >= 64)
                    ? 0 : static_cast<int64_t>(static_cast<uint64_t>(slot_val(f, in.src1)) << n);
                break;
            }
            case IR_SHR: {
                int64_t n = in.flags ? in.imm : slot_val(f, in.src2);
                int64_t a = slot_val(f, in.src1);
                // Spell out an arithmetic shift: C++17 leaves >> on negative
                // signed values implementation-defined.
                slot_ref(f, in.dst) = (n < 0 || n >= 64) ? 0
                    : (a >= 0 ? (a >> n) : ~((~a) >> n));
                break;
            }

            // ---- compare ----
            case IR_CMP: {
                int64_t a = slot_val(f, in.src1), b = slot_val(f, in.src2);
                slot_ref(f, in.dst) = (a < b) ? -1 : ((a > b) ? 1 : 0);
                break;
            }
            case IR_TEST: slot_ref(f, in.dst) = slot_val(f, in.src1) != 0 ? 1 : 0; break;

            // ---- control flow ----
            case IR_JUMP: jump(in.imm); advance = false; break;
            case IR_BRANCH_TRUE:
                if (slot_val(f, in.src1) != 0) { jump(in.imm); advance = false; }
                break;
            case IR_BRANCH_FALSE:
                if (slot_val(f, in.src1) == 0) { jump(in.imm); advance = false; }
                break;
            case IR_CALL:
                push_frame(static_cast<uint32_t>(in.imm), f, in.dst);
                advance = false;
                break;
            case IR_CALL_INDIRECT: {
                // src1 holds a pool handle; the first 8 bytes at `imm` are the
                // callee's function index. This is how an escaped closure is
                // invoked (docs/CLOSURE.md stage 4).
                MemoryPool::Block* b = pool_.get(slot_val(f, in.src1));
                if (!b) fk(EK_HANDLE, "CALL_INDIRECT on invalid pool handle");
                int64_t idx = 0;
                std::memcpy(&idx, b->data + in.imm, sizeof idx);
                push_frame(static_cast<uint32_t>(idx), f, in.dst);
                advance = false;
                break;
            }
            #ifndef JMS_NO_TRY   // compiled out when the build has no exceptions
            case IR_TRY_BEGIN: {
                Handler h;
                h.catch_pc  = static_cast<uint32_t>(in.imm);
                h.try_pc    = f.pc + 1;
                h.watermark = pool_.watermark();
                h.try_depth = static_cast<uint32_t>(frames_size());
                h.code_slot = static_cast<uint8_t>(in.src1);
                h.wundo     = (in.flags & 1) != 0;   // body has again(wundo)
                f.handlers.push_back(h);
                break;
            }
            case IR_TRY_END: {
                if (f.handlers.empty())
                    fk(EK_INTERNAL, "TRY_END without a matching TRY_BEGIN");
                Handler& h = f.handlers.back();
                // C6 escape protection: any handle allocated inside the try
                // that is still live in this frame when the try succeeds must
                // survive a later `again` rollback.
                auto scan = [&](int64_t v) {
                    const uint8_t ht = handle_type(static_cast<uint64_t>(v));
                    if (ht == HT_NONE || ht == HT_RAW) return;
                    if (handle_index(static_cast<uint64_t>(v)) < h.watermark) return;
                    if (!pool_.get(v)) return;
                    if (std::find(h.escaped.begin(), h.escaped.end(), v) == h.escaped.end())
                        h.escaped.push_back(v);
                };
                for (uint8_t i = 0; i < SLOT_COUNT; ++i) scan(f.regs[i]);
                for (uint32_t i = 0; i < spill_size(f); ++i) scan(spill_ref(f, i));
                f.handlers.pop_back();
                break;
            }
            case IR_RAISE: {
                // `fail(code)`; a runtime fault uses code 1 by default.
                const int64_t code =
                    in.imm == -1 ? slot_val(f, in.src1) : in.imm;
                err_kind_ = EK_NONE;      // a user failure has no system kind
                throw JmsError("fail(" + std::to_string(code) + ")", code, false,
                               EK_NONE);
            }
            case IR_AGAIN: {
                if (f.handlers.empty() || !f.handlers.back().caught)
                    fk(EK_INTERNAL, "'again' outside a catch block");
                Handler& h = f.handlers.back();
                // A retry loop with no progress must terminate: after
                // AGAIN_RETRY_LIMIT attempts, `again` behaves like `break` and
                // the catch block exits with a step error (docs/SUSPECTS C3).
                if (++h.retries > 64) {
                    h.caught = false;
                    h.last_code = ERR_SYSTEM;
                    err_kind_ = EK_STEP;
                    if (h.code_slot < spill_size(f))
                        spill_ref(f, h.code_slot) = ERR_SYSTEM;
                    f.handlers.pop_back();
                    break;                     // fall through past the try
                }
                // Allocations made after TRY_BEGIN are freed. The watermark
                // (a block COUNT) is what tells "inside the body" from
                // "before the try" -- frame depth cannot, because the body and
                // the code above it share one frame (freed a `new` placed just
                // above the try when this used depth).
                //
                // C6: live handles that escaped the try at TRY_END are kept.
                pool_.rollback_to(h.watermark, h.escaped);
                // `again(wundo)` also restores every write logged during the
                // body. Blocks freed just above have no live bytes to restore,
                // so only survivors are touched -- which is exactly right.
                if (in.flags & 1) {
                    for (const auto& u : h.undos) {
                        MemoryPool::Block* ub =
                            pool_.get(make_handle(HT_RAW, 0, u.index));
                        if (!ub) continue;         // freed: nothing to undo
                        if (u.off + sizeof(int64_t) <= ub->size)
                            std::memcpy(ub->data + u.off, &u.old,
                                        sizeof(int64_t));
                    }
                }
                h.undos.clear();
                h.caught = false;
                jump(h.try_pc);
                advance = false;
                break;
            }
            case IR_TRY_EXIT:
                if (!f.handlers.empty()) f.handlers.pop_back();
                break;
            #endif
            #ifndef JMS_NO_FS    // compiled out when the build has no file layer
            case IR_FS: {
                // $Core::FS: operands are string handles (NUL-terminated blocks).
                auto text_of = [&](uint8_t reg) {
                    MemoryPool::Block* b = pool_.get(slot_val(f, reg));
                    if (!b) fk(EK_HANDLE, "FS: invalid string handle");
                    size_t n = 0;
                    while (n < b->size && b->data[n] != 0) ++n;
                    return std::string(reinterpret_cast<const char*>(b->data), n);
                };
                auto make_str = [&](const std::string& s) -> int64_t {
                    const int64_t h = pool_.alloc_ex(
                        static_cast<uint32_t>(s.size()) + 1, true);
                    MemoryPool::Block* b = pool_.get(h);
                    std::memcpy(b->data, s.data(), s.size());
                    b->data[s.size()] = 0;
                    return h;
                };
                switch (in.imm) {
                    case 0:   // kind: 1 = real disk, 2 = virtual (no driver)
                        slot_ref(f, in.dst) =
                            fs_.kind() == FileSystem::REAL ? 1 : 2;
                        break;
                    case 1:   // write(path, text)
                        slot_ref(f, in.dst) =
                            fs_.write(text_of(in.src1), text_of(in.src2)) ? 1 : 0;
                        break;
                    case 2: { // read(path) -> str (empty when missing)
                        std::string out;
                        const bool ok = fs_.read(text_of(in.src1), out);
                        slot_ref(f, in.dst) = make_str(ok ? out : std::string());
                        break;
                    }
                    case 3:   // exists(path)
                        slot_ref(f, in.dst) = fs_.exists(text_of(in.src1)) ? 1 : 0;
                        break;
                    case 4:   // remove(path)
                        slot_ref(f, in.dst) = fs_.remove(text_of(in.src1)) ? 1 : 0;
                        break;
                    default: fk(EK_IO, "unknown FS operation");
                }
                break;
            }
            #endif
            #ifndef JMS_NO_GC    // compiled out when the build has no demotion
            case IR_GC: {
                // $Core::GC: cold demotion, never reclamation. imm selects the
                // operation; src1 carries the handle (0 for pool-wide calls).
                const int64_t h = slot_val(f, in.src1);
                int64_t r = 0;
                switch (in.imm) {
                    case 0: r = pool_.track(h) ? 1 : 0; break;
                    case 1: pool_.untrack(h); break;
                    case 2: r = pool_.pin(h) ? 1 : 0; break;
                    case 3: pool_.unpin(h); break;
                    case 4: r = pool_.demote(h) ? 1 : 0; break;
                    case 5: r = static_cast<int64_t>(pool_.collect()); break;
                    case 6: r = static_cast<int64_t>(pool_.ram_blocks()); break;
                    case 7: r = static_cast<int64_t>(pool_.flash_blocks()); break;
                    case 8: r = static_cast<int64_t>(pool_.demotions()); break;
                    case 9: r = static_cast<int64_t>(pool_.loads()); break;
                    case 10: r = pool_.load(h) ? 1 : 0; break;  // explicit warm-up
                    case 11: r = static_cast<int64_t>(pool_.flash_write_ops()); break;
                    case 12: r = static_cast<int64_t>(pool_.flash_read_ops()); break;
                    case 13: r = static_cast<int64_t>(pool_.flash_write_bytes()); break;
                    case 14: r = static_cast<int64_t>(pool_.flash_read_bytes()); break;
                    default: fk(EK_INTERNAL, "unknown GC operation");
                }
                slot_ref(f, in.dst) = r;
                break;
            }
            #endif
            case IR_DISPATCH: {
                uint32_t owner = static_cast<uint32_t>(in.imm);
                uint32_t impl  = change_.dispatch(owner, in.src1);   // src1 holds the di
                push_frame(impl, f, in.dst);
                advance = false;
                break;
            }
            case IR_CHANGE_SET: {
                // `$load(Root, "tag")`: install an implementation into the
                // writable slot. See ChangeTable::set.
                if (in.imm < 0 ||
                    static_cast<size_t>(in.imm) >= m_.change_sets.size())
                    fk(EK_RANGE, "CHANGE_SET index out of range");
                const ChangeSetSpec& cs = m_.change_sets[static_cast<size_t>(in.imm)];
                change_.set(cs.owner, cs.di, cs.impl);
                break;
            }
            case IR_RET: {
                if (in.flags & 1)
                    finish_frame_pair(slot_val(f, in.src1), slot_val(f, in.src2));
                else
                    finish_frame(slot_val(f, in.src1));
                advance = false;
                break;
            }
            case IR_RET_VOID: finish_frame(0); advance = false; break;

            // ---- short circuit markers (expression-level control flow) ----
            case IR_SHORT_CIRCUIT_TRUE:
                slot_ref(f, in.dst) = 1;
                jump(in.imm);
                advance = false;
                break;
            case IR_SHORT_CIRCUIT_FALSE:
                slot_ref(f, in.dst) = 0;
                jump(in.imm);
                advance = false;
                break;
            case IR_SHORT_CIRCUIT_VAR:
                slot_ref(f, in.dst) = slot_val(f, in.src1) != 0 ? 1 : 0;
                break;

            // ---- pool ----
            case IR_POOL_ALLOC: {
                // src1 encodes the allocation FORM (low 4 bits: 4 = frag,
                // 0 = nofrag) AND the block's HandleType (high 4 bits). A 0 in
                // the high nibble means "raw/legacy" (no type tag), which the
                // loader still accepts for old images.
                const uint8_t form  = in.src1 & 0x0F;
                const uint8_t htype = in.src1 >> 4;
                const int64_t bytes = in.imm < 0 ? slot_val(f, in.src2) : in.imm;
                if (bytes <= 0 || bytes > (1 << 24))
                    fk(EK_POOL, "pool allocation size out of range: " +
                                   std::to_string(bytes));
                const int64_t h = pool_.alloc_typed(
                    htype ? static_cast<uint8_t>(htype)
                          : static_cast<uint8_t>(HT_RAW),
                    0, static_cast<uint32_t>(bytes),
                    form != 0, static_cast<uint32_t>(frames_size()));
                // Closure / runtime environment blocks join the GC view at
                // birth so cold ones can be demoted instead of pinning RAM.
                if (htype == HT_ENV) pool_.track(h);
                slot_ref(f, in.dst) = h;
                break;
            }
            case IR_POOL_FREE:
                pool_.free(slot_val(f, in.src1));
                break;
            case IR_POOL_EVAL:
                slot_ref(f, in.dst) = pool_.level_of(slot_val(f, in.src1));
                break;

            // ---- logic stack ----
            case IR_LOGIC_PUSH: logic_.push(slot_val(f, in.src1)); break;
            case IR_LOGIC_POP:  slot_ref(f, in.dst) = logic_.pop(); break;
            case IR_LOGIC_AND:  logic_.logic_and(); break;
            case IR_LOGIC_OR:   logic_.logic_or();  break;
            case IR_LOGIC_NOT:  logic_.logic_not(); break;
            case IR_LOGIC_SCOPE_PUSH: logic_.scope_push(); break;
            case IR_LOGIC_SCOPE_POP:  logic_.scope_pop();  break;

            // ---- C FFI / intrusive pointer (whitepaper v1.1 chapters 7-10) ----
            case IR_FFI_CALL: {
                // Args are passed in r0..r(argc-1), mirroring IR_CALL's
                // by-value convention. src1 is the numeric argument count.
                uint32_t ffi_argc = in.src1;
                if (ffi_argc > FFI_MAX_ARGS || ffi_argc > SLOT_COUNT)
                    fk(EK_RANGE, "FFI_CALL argument count out of range");
                int64_t v = ffi_.call(static_cast<uint32_t>(in.imm), f.regs, ffi_argc);
                slot_ref(f, in.dst) = v;
                break;
            }
            case IR_PTR_BIND: {
                uint64_t id = ffi_.bind(slot_val(f, in.src1),
                                        static_cast<uint32_t>(in.imm));
                slot_ref(f, in.dst) = static_cast<int64_t>(id);
                break;
            }
            case IR_PTR_FIELD:
                slot_ref(f, in.dst) = ffi_.read_field(
                    static_cast<uint64_t>(slot_val(f, in.src1)),
                    static_cast<uint32_t>(in.imm));
                break;
            case IR_PTR_STORE:
                ffi_.store_field(static_cast<uint64_t>(slot_val(f, in.src1)),
                                 static_cast<uint32_t>(in.imm),
                                 slot_val(f, in.src2));
                break;
            case IR_PTR_QUERY:
                slot_ref(f, in.dst) = ffi_.query(
                    static_cast<uint64_t>(slot_val(f, in.src1)), in.imm);
                break;
            case IR_PTR_RELEASE:
                ffi_.release(static_cast<uint64_t>(slot_val(f, in.src1)));
                break;

            // ---- libffi bridge extensions ----
            case IR_FFI_CLOSURE: {
                // src1 = JMS function index (fixup), imm = callback signature.
                // The trampoline address is a transient raw pointer at the ABI
                // boundary; JMS never stores it as a long-lived object handle.
                // 10.4: prefer the load-time static thunk when the callback
                // declaration carries a target function; legacy declarations
                // (-1) still create a closure on first use.
                uint64_t code = ffi_.static_closure(static_cast<uint32_t>(in.imm));
                if (!code)
                    code = ffi_.make_closure(static_cast<uint32_t>(in.imm), in.src1);
                slot_ref(f, in.dst) = static_cast<int64_t>(code);
                break;
            }
            case IR_FFI_CB_FREE:
                ffi_.free_closure(static_cast<uint64_t>(slot_val(f, in.src1)));
                break;
            case IR_FFI_BOX:
                slot_ref(f, in.dst) = static_cast<int64_t>(
                    ffi_.box(static_cast<uint32_t>(in.imm)));
                break;
            case IR_FFI_BOX_SET:
                ffi_.box_set(static_cast<uint64_t>(slot_val(f, in.src1)),
                             static_cast<uint32_t>(in.imm),
                             slot_val(f, in.src2));
                break;
            case IR_FFI_BOX_GET:
                slot_ref(f, in.dst) = ffi_.box_get(
                    static_cast<uint64_t>(slot_val(f, in.src1)),
                    static_cast<uint32_t>(in.imm));
                break;
            case IR_FFI_BOX_FREE:
                ffi_.box_free(static_cast<uint64_t>(slot_val(f, in.src1)));
                break;

            // ---- native f64 / Q64.64 full arithmetic ----
            case IR_ALEN: {
                MemoryPool::Block* ab = pool_.get(slot_val(f, in.src1));
                if (!ab) fk(EK_HANDLE, "alen on an invalid handle");
                slot_ref(f, in.dst) =
                    static_cast<int64_t>(ab->size / 8);
                break;
            }
            case IR_STRLEN: {
                MemoryPool::Block* b = pool_.get(slot_val(f, in.src1));
                if (!b) fk(EK_CHANGE, "len on an invalid string handle");
                size_t n = 0;
                while (n < b->size && b->data[n] != 0) ++n;
                slot_ref(f, in.dst) = static_cast<int64_t>(n);
                break;
            }
            case IR_READ: {
                std::string line;
                // EOF is not an error: a closed stream yields the zero value,
                // the way an unset read leaves the target alone in C++. This
                // also keeps a program runnable with no piped input.
                if (!std::getline(std::cin, line)) line.clear();
                if (!line.empty() && line.back() == '\r') line.pop_back();
                switch (in.flags & 0x07) {
                    case 0: {
                        if (line.empty()) { slot_ref(f, in.dst) = 0; break; }
                        try { slot_ref(f, in.dst) = std::stoll(line); }
                        catch (...) {
                            fk(EK_TYPE, "expected an integer, got '" + line + "'");
                        }
                        break;
                    }
                    case 1:
                        slot_ref(f, in.dst) = (line == "true" || line == "1") ? 1 : 0;
                        break;
                    case 2: {
                        const float fv = std::strtof(line.c_str(), nullptr);
                        uint32_t bits = 0;
                        std::memcpy(&bits, &fv, sizeof(bits));
                        slot_ref(f, in.dst) = static_cast<int64_t>(bits);
                        break;
                    }
                    case 3: {
                        const double dv = std::strtod(line.c_str(), nullptr);
                        int64_t bits = 0;
                        std::memcpy(&bits, &dv, sizeof(bits));
                        slot_ref(f, in.dst) = bits;
                        break;
                    }
                    default: {
                        const size_t padded = ((line.size() + 8) / 8) * 8;
                        const int64_t h = pool_.alloc_typed(HT_STR, 0, static_cast<uint32_t>(padded), true);
                        MemoryPool::Block* b = pool_.get(h);
                        std::memcpy(b->data, line.data(), line.size());
                        std::memset(b->data + line.size(), 0,
                                    padded - line.size());
                        slot_ref(f, in.dst) = h;
                        break;
                    }
                }
                break;
            }
            case IR_ARGC:
                slot_ref(f, in.dst) = static_cast<int64_t>(opt_.args.size());
                break;
            case IR_ARGV: {
                const int64_t idx = slot_val(f, in.src1);
                std::string a;
                if (idx >= 0 && static_cast<size_t>(idx) < opt_.args.size())
                    a = opt_.args[static_cast<size_t>(idx)];
                const size_t padded = ((a.size() + 8) / 8) * 8;
                const int64_t h = pool_.alloc_typed(HT_STR, 0, static_cast<uint32_t>(padded), true);
                MemoryPool::Block* b = pool_.get(h);
                std::memcpy(b->data, a.data(), a.size());
                std::memset(b->data + a.size(), 0, padded - a.size());
                slot_ref(f, in.dst) = h;
                break;
            }
            case IR_STR_CONCAT: {
                auto text = [&](int64_t h) -> std::string {
                    MemoryPool::Block* b = pool_.get(h);
                    if (!b) fk(EK_HANDLE, "string concat on an invalid handle");
                    size_t n = 0;
                    while (n < b->size && b->data[n] != 0) ++n;
                    return std::string(reinterpret_cast<const char*>(b->data), n);
                };
                const std::string out = text(slot_val(f, in.src1)) +
                                        text(slot_val(f, in.src2));
                const size_t padded = ((out.size() + 8) / 8) * 8;
                const int64_t nh = pool_.alloc_typed(HT_STR, 0, static_cast<uint32_t>(padded), true);
                MemoryPool::Block* nb = pool_.get(nh);
                std::memcpy(nb->data, out.data(), out.size());
                std::memset(nb->data + out.size(), 0, padded - out.size());
                slot_ref(f, in.dst) = nh;
                break;
            }
            case IR_STR_LIT: {
                // A literal is cached PER DATA-SECTION OFFSET: the first
                // evaluation allocates the block and copies the bytes, every
                // later one reuses the same handle (docs/SUSPECTS.md A4). The
                // bytes are immutable -- str has no in-place write path -- so
                // sharing one block across all sites is sound.
                const int64_t off = in.imm;
                if (off < 0 ||
                    static_cast<size_t>(off) >= m_.data.size())
                    fk(EK_STRING, "string literal outside the data section");
                size_t len = 0;                    // up to the NUL
                while (static_cast<size_t>(off) + len < m_.data.size() &&
                       m_.data[static_cast<size_t>(off) + len] != 0)
                    ++len;
                const size_t padded = ((len + 8) / 8) * 8;
                const int64_t h = pool_.str_literal(
                    static_cast<uint32_t>(off), m_.data.data() + off, len,
                    static_cast<uint32_t>(padded));
                slot_ref(f, in.dst) = h;
                break;
            }
            case IR_STR_CMP: {
                MemoryPool::Block* a = pool_.get(slot_val(f, in.src1));
                MemoryPool::Block* b = pool_.get(slot_val(f, in.src2));
                if (!a || !b)
                    fk(EK_HANDLE, "string comparison on an invalid handle");
                const std::string sa(reinterpret_cast<const char*>(a->data),
                                     a->size);
                const std::string sb(reinterpret_cast<const char*>(b->data),
                                     b->size);
                const int c = sa.compare(sb);
                slot_ref(f, in.dst) = (c > 0) - (c < 0);
                break;
            }
            case IR_PRINT: {
                // Same text as IR_STR_FMT, straight to stdout. A string value
                // is a NUL-terminated pool block, so its length is the bytes
                // before the first zero.
                const int64_t v = slot_val(f, in.src1);
                char tmp[64];
                std::string out;
                switch (in.flags & 0x07) {
                    case 0:
                        out = std::to_string(static_cast<long long>(v));
                        break;
                    case 1:
                        out = v ? "true" : "false";
                        break;
                    case 2: {
                        const uint32_t bits = static_cast<uint32_t>(v);
                        float fv = 0;
                        std::memcpy(&fv, &bits, sizeof(fv));
                        const int n = std::snprintf(tmp, sizeof(tmp), "%.9g",
                                                    static_cast<double>(fv));
                        out.assign(tmp, static_cast<size_t>(n));
                        break;
                    }
                    case 3: {
                        double dv = 0;
                        std::memcpy(&dv, &v, sizeof(dv));
                        const int n = std::snprintf(tmp, sizeof(tmp), "%.17g", dv);
                        out.assign(tmp, static_cast<size_t>(n));
                        break;
                    }
                    case 4: {                     // Q64.64 register pair
                        // Same decomposition as IR_STR_FMT: integer half plus
                        // the fraction half scaled by 2^64.
                        const Full fv = Full::from_bits(
                            v, slot_val(f, static_cast<uint8_t>(
                                           reg_index(in.src1) + 1)));
                        const long double ld =
                            static_cast<long double>(fv.hi) +
                            static_cast<long double>(fv.lo) / 18446744073709551616.0L;
                        const int n = std::snprintf(tmp, sizeof(tmp), "%.20Lg", ld);
                        out.assign(tmp, static_cast<size_t>(n));
                        break;
                    }
                    default: {                    // string: bytes up to NUL
                        MemoryPool::Block* b = pool_.get(v);
                        if (!b) fk(EK_HANDLE, "print on an invalid string handle");
                        size_t n = 0;
                        while (n < b->size && b->data[n] != 0) ++n;
                        out.assign(reinterpret_cast<const char*>(b->data), n);
                        break;
                    }
                }
                if (in.flags & 0x08) out += '\n';
                std::fwrite(out.data(), 1, out.size(), stdout);
                std::fflush(stdout);
                break;
            }
            case IR_ICMP: {
                // One relation, one bool. Same flag encoding as FCMP/FULL_CMP.
                const int64_t a = slot_val(f, in.src1);
                // Bit 3 says "right operand is the immediate"; bits 0..2 are
                // the relation (same encoding as FCMP).
                const int64_t b = (in.flags & 0x08) ? in.imm : slot_val(f, in.src2);
                bool ok = false;
                switch (in.flags & 0x07) {
                    case 0: ok = (a == b); break;
                    case 1: ok = (a != b); break;
                    case 2: ok = (a <  b); break;
                    case 3: ok = (a <= b); break;
                    case 4: ok = (a >  b); break;
                    case 5: ok = (a >= b); break;
                    default: ok = (a == b); break;
                }
                slot_ref(f, in.dst) = ok ? 1 : 0;
                break;
            }
            case IR_FCMP: {
                const int64_t abits = slot_val(f, in.src1);
                const int64_t bbits = slot_val(f, in.src2);
                double a = 0, b = 0;
                std::memcpy(&a, &abits, sizeof(a));
                std::memcpy(&b, &bbits, sizeof(b));
                bool ok = false;
                switch (in.flags) {
                    case 0: ok = (a == b); break;
                    case 1: ok = (a != b); break;
                    case 2: ok = (a <  b); break;
                    case 3: ok = (a <= b); break;
                    case 4: ok = (a >  b); break;
                    case 5: ok = (a >= b); break;
                }
                slot_ref(f, in.dst) = ok ? 1 : 0;
                break;
            }
            case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV: {
                double a = 0, b = 0;
                std::memcpy(&a, &slot_ref(f, in.src1), sizeof(a));
                std::memcpy(&b, &slot_ref(f, in.src2), sizeof(b));
                double r = 0;
                switch (in.opcode) {
                    case IR_FADD: r = a + b; break;
                    case IR_FSUB: r = a - b; break;
                    case IR_FMUL: r = a * b; break;
                    case IR_FDIV:
                        if (b == 0.0) fk(EK_ARITH, "f64 division by zero");
                        r = a / b; break;
                }
                std::memcpy(&slot_ref(f, in.dst), &r, sizeof(r));
                break;
            }
            // ---- single precision: binary32 bits in the low 32 bits ----
            case IR_F32_CMP: {
                float a = 0, b = 0;
                const uint32_t ab = static_cast<uint32_t>(slot_val(f, in.src1));
                const uint32_t bb = static_cast<uint32_t>(slot_val(f, in.src2));
                std::memcpy(&a, &ab, sizeof(a));
                std::memcpy(&b, &bb, sizeof(b));
                bool ok = false;
                switch (in.flags) {
                    case 0: ok = (a == b); break;
                    case 1: ok = (a != b); break;
                    case 2: ok = (a <  b); break;
                    case 3: ok = (a <= b); break;
                    case 4: ok = (a >  b); break;
                    case 5: ok = (a >= b); break;
                }
                slot_ref(f, in.dst) = ok ? 1 : 0;
                break;
            }
            case IR_F32_ADD: case IR_F32_SUB:
            case IR_F32_MUL: case IR_F32_DIV: {
                float a = 0, b = 0, r = 0;
                const uint32_t ab = static_cast<uint32_t>(slot_val(f, in.src1));
                const uint32_t bb = static_cast<uint32_t>(slot_val(f, in.src2));
                std::memcpy(&a, &ab, sizeof(a));
                std::memcpy(&b, &bb, sizeof(b));
                switch (in.opcode) {
                    case IR_F32_ADD: r = a + b; break;
                    case IR_F32_SUB: r = a - b; break;
                    case IR_F32_MUL: r = a * b; break;
                    case IR_F32_DIV:
                        if (b == 0.0f) fk(EK_ARITH, "f32 division by zero");
                        r = a / b; break;
                }
                uint32_t rb = 0;
                std::memcpy(&rb, &r, sizeof(rb));
                slot_ref(f, in.dst) = static_cast<int64_t>(rb);
                break;
            }
            case IR_F32_FROM_F64: {
                double d = 0;
                std::memcpy(&d, &slot_ref(f, in.src1), sizeof(d));
                const float x = static_cast<float>(d);
                uint32_t b = 0;
                std::memcpy(&b, &x, sizeof(b));
                slot_ref(f, in.dst) = static_cast<int64_t>(b);
                break;
            }
            case IR_F32_TO_F64: {
                const uint32_t b = static_cast<uint32_t>(slot_val(f, in.src1));
                float x = 0;
                std::memcpy(&x, &b, sizeof(x));
                const double d = static_cast<double>(x);
                std::memcpy(&slot_ref(f, in.dst), &d, sizeof(d));
                break;
            }
            case IR_FNEG: {
                if (in.flags == 1) {
                    const uint32_t b = static_cast<uint32_t>(slot_val(f, in.src1))
                                     ^ 0x80000000u;
                    slot_ref(f, in.dst) = static_cast<int64_t>(b);
                } else {
                    const uint64_t b = static_cast<uint64_t>(slot_val(f, in.src1))
                                     ^ 0x8000000000000000ull;
                    slot_ref(f, in.dst) = static_cast<int64_t>(b);
                }
                break;
            }
            case IR_FULL_NEG: {
                Full a = Full::from_bits(
                    slot_val(f, in.src1),
                    slot_val(f, static_cast<uint8_t>(reg_index(in.src1) + 1)));
                Full r = Full::sub(Full{}, a);
                slot_ref(f, in.dst) = r.hi;
                slot_ref(f, static_cast<uint8_t>(reg_index(in.dst) + 1)) =
                    static_cast<int64_t>(r.lo);
                break;
            }
            case IR_FULL_ADD: case IR_FULL_SUB:
            case IR_FULL_MUL: case IR_FULL_DIV: case IR_FULL_CMP: {
                Full a = Full::from_bits(
                    slot_val(f, in.src1),
                    slot_val(f, static_cast<uint8_t>(reg_index(in.src1) + 1)));
                Full b = Full::from_bits(
                    slot_val(f, in.src2),
                    slot_val(f, static_cast<uint8_t>(reg_index(in.src2) + 1)));
                switch (in.opcode) {
                    case IR_FULL_ADD: {
                        Full r = Full::add(a, b);
                        slot_ref(f, in.dst) = r.hi;
                        slot_ref(f, static_cast<uint8_t>(reg_index(in.dst) + 1)) =
                            static_cast<int64_t>(r.lo);
                        break;
                    }
                    case IR_FULL_SUB: {
                        Full r = Full::sub(a, b);
                        slot_ref(f, in.dst) = r.hi;
                        slot_ref(f, static_cast<uint8_t>(reg_index(in.dst) + 1)) =
                            static_cast<int64_t>(r.lo);
                        break;
                    }
                    case IR_FULL_MUL: {
                        Full r = Full::mul(a, b);
                        slot_ref(f, in.dst) = r.hi;
                        slot_ref(f, static_cast<uint8_t>(reg_index(in.dst) + 1)) =
                            static_cast<int64_t>(r.lo);
                        break;
                    }
                    case IR_FULL_DIV: {
                        Full r = Full::div(a, b);
                        slot_ref(f, in.dst) = r.hi;
                        slot_ref(f, static_cast<uint8_t>(reg_index(in.dst) + 1)) =
                            static_cast<int64_t>(r.lo);
                        break;
                    }
                    case IR_FULL_CMP: {
                        const int c = Full::cmp(a, b);
                        bool ok = false;
                        switch (in.flags) {
                            case 0: ok = (c == 0); break;             // ==
                            case 1: ok = (c != 0); break;             // !=
                            case 2: ok = (c <  0); break;             // <
                            case 3: ok = (c <= 0); break;             // <=
                            case 4: ok = (c >  0); break;             // >
                            case 5: ok = (c >= 0); break;             // >=
                            default: ok = (c == 0); break;
                        }
                        slot_ref(f, in.dst) = ok ? 1 : 0;
                        break;
                    }
                }
                break;
            }
            case IR_FULL_FROM_F64: {
                Full r = Full::from_f64_bits(slot_val(f, in.src1));
                slot_ref(f, in.dst) = r.hi;
                slot_ref(f, static_cast<uint8_t>(reg_index(in.dst) + 1)) =
                    static_cast<int64_t>(r.lo);
                break;
            }
            case IR_FULL_TO_F64: {
                Full a = Full::from_bits(
                    slot_val(f, in.src1),
                    slot_val(f, static_cast<uint8_t>(reg_index(in.src1) + 1)));
                slot_ref(f, in.dst) = a.to_f64_bits();
                break;
            }
            // ---- explicit numeric conversions ----
            case IR_I2F64: {
                double d = static_cast<double>(slot_val(f, in.src1));
                int64_t bits = 0;
                std::memcpy(&bits, &d, sizeof(bits));
                slot_ref(f, in.dst) = bits;
                break;
            }
            case IR_F64_TO_I: {
                double d = 0;
                const int64_t bits = slot_val(f, in.src1);
                std::memcpy(&d, &bits, sizeof(d));
                // C-style conversion is UB outside the representable range;
                // this VM reports it instead of fabricating a value.
                if (!std::isfinite(d) || d >= 9223372036854775808.0 ||
                    d < -9223372036854775808.0)
                    fk(EK_ARITH, "to_int: value out of int64 range");
                slot_ref(f, in.dst) = static_cast<int64_t>(d);
                break;
            }
            case IR_I2FULL:
                // An integer is exactly representable: integer part = value,
                // fractional part = 0.
                slot_ref(f, in.dst) = slot_val(f, in.src1);
                slot_ref(f, static_cast<uint8_t>(reg_index(in.dst) + 1)) = 0;
                break;
            case IR_FULL_TO_I: {
                const int64_t hi = slot_val(f, in.src1);
                const uint64_t lo = static_cast<uint64_t>(
                    slot_val(f, static_cast<uint8_t>(reg_index(in.src1) + 1)));
                // Q64.64 keeps a negative value in two's complement, so a
                // negative NON-integer has hi one below the truncated value
                // (e.g. -1.75 -> hi = -2, lo = 2^62). Truncation toward zero
                // therefore adds 1 exactly for negative values with a non-zero
                // fraction. A positive fraction can also have lo >= 2^63, so
                // the sign of the whole value (hi), not of lo, decides.
                slot_ref(f, in.dst) = (hi < 0 && lo != 0) ? hi + 1 : hi;
                break;
            }

            case IR_STR_FMT: case IR_STR_APPEND: {
                // A pool block is rounded up to 8 bytes, so its bytes vector
                // carries trailing zero padding. The LOGICAL text therefore
                // ends at the first zero byte: without this, `a=${x}` would
                // store "a=" + 6 NULs + "42" and any real consumer would see
                // an empty string.
                auto block_text = [&](int64_t h) -> std::string {
                    MemoryPool::Block* b = pool_.get(h);
                    if (!b) fk(EK_HANDLE, "string operation on invalid handle");
                    size_t n = 0;
                    while (n < b->size && b->data[n] != 0) ++n;
                    return std::string(reinterpret_cast<const char*>(b->data), n);
                };
                std::string out = block_text(slot_val(f, in.src1));
                if (in.opcode == IR_STR_FMT) {
                    const int64_t v = slot_val(f, in.src2);
                    char tmp[80] = {};
                    int n = 0;
                    switch (in.flags) {
                        case 1: {                       // f64
                            double d = 0;
                            std::memcpy(&d, &v, sizeof(d));
                            n = std::snprintf(tmp, sizeof(tmp), "%.17g", d);
                            break;
                        }
                        case 2: {                       // f32
                            const uint32_t b = static_cast<uint32_t>(v);
                            float x = 0;
                            std::memcpy(&x, &b, sizeof(x));
                            n = std::snprintf(tmp, sizeof(tmp), "%.9g",
                                              static_cast<double>(x));
                            break;
                        }
                        case 3: {                       // full (register pair)
                            Full fv = Full::from_bits(
                                v, slot_val(f, static_cast<uint8_t>(
                                    reg_index(in.src2) + 1)));
                            const long double ld =
                                static_cast<long double>(fv.hi) +
                                static_cast<long double>(fv.lo) /
                                    18446744073709551616.0L;
                            n = std::snprintf(tmp, sizeof(tmp), "%.20Lg", ld);
                            break;
                        }
                        case 4:                         // bool
                            n = std::snprintf(tmp, sizeof(tmp), "%s",
                                              v ? "true" : "false");
                            break;
                        default:                        // int
                            n = std::snprintf(tmp, sizeof(tmp), "%lld",
                                              static_cast<long long>(v));
                            break;
                    }
                    if (n < 0) fk(EK_STRING, "string format failed");
                    out.append(tmp, static_cast<size_t>(n));
                } else {
                    out += block_text(slot_val(f, in.src2));
                }
                const size_t padded = ((out.size() + 8) / 8) * 8;
                const int64_t nh = pool_.alloc_typed(HT_STR, 0, static_cast<uint32_t>(padded), true);
                MemoryPool::Block* nb = pool_.get(nh);
                std::memcpy(nb->data, out.data(), out.size());
                std::memset(nb->data + out.size(), 0, padded - out.size());
                slot_ref(f, in.dst) = nh;
                break;
            }

            case IR_FREE: {
                // `free(h)`: reclamation is the caller's job (memory v2), and
                // this is the only way the language can say so. A dead handle
                // is an error, not a silent no-op -- double frees must show up.
                const int64_t h = slot_val(f, in.src1);
                if (!pool_.get(h))
                    fk(EK_HANDLE, "free on an invalid or already-freed handle");
                pool_.free(h);
                break;
            }
            case IR_ERR_KIND: {
                // `err_kind(e)`: a user code (positive) has no system kind.
                const int64_t code = slot_val(f, in.src1);
                slot_ref(f, in.dst) = (code > 0) ? EK_NONE : err_kind_;
                break;
            }
            case IR_NOP: break;
            default:
                fk(EK_INTERNAL, "unknown opcode 0x" + [&]{
                    std::ostringstream s; s << std::hex << static_cast<int>(in.opcode); return s.str();
                }());
        }
        if (advance) ++frames_back().pc;
    }
    return frames_empty() ? StepOutcome::DONE : StepOutcome::CONTINUE;
}

// ---------------------------------------------------------------------------
// 3.3 runtime service stub: one IR instruction (plus any CALL frames) against
// the register/frame arrays owned by the translated code. Error-code protocol:
// no C++ exception may cross the machine-code boundary.
// ---------------------------------------------------------------------------
int32_t Interpreter::service_step(uint32_t func_index, uint32_t pc,
                                  int64_t* slots, int64_t* frame,
                                  uint32_t frame_count) {
    // DIAGNOSTIC: count service calls by pc (JMS_SVC_STATS=1).
    if (std::getenv("JMS_SVC_STATS")) {
        static std::vector<uint64_t> pc_counts(4096, 0);
        if (pc < pc_counts.size()) pc_counts[pc]++;
        struct DumpAtExit {
            ~DumpAtExit() {
                std::fprintf(stderr, "[SVC_STATS]");
                for (size_t i = 0; i < pc_counts.size(); ++i)
                    if (pc_counts[i]) std::fprintf(stderr, " pc%zu=%llu", i,
                        (unsigned long long)pc_counts[i]);
                std::fprintf(stderr, "\n");
            }
        };
        static DumpAtExit dumper;
    }
    last_error_.clear();
    result_.steps = 0;              // per-service-call budget, not cumulative
    try {
        if (func_index >= m_.functions.size())
            fk(EK_RANGE, "service: function index out of range");
        const LoadedFunction& fn = m_.functions[func_index];
        if (pc >= fn.insts.size())
            fk(EK_RANGE, "service: pc out of range");

        // The service Interpreter is long-lived: the logic stack and any
        // dispatch-slot state must survive across service calls (6.1).
        frames_clear();
        Frame f;
        f.func_index = func_index;
        f.pc = pc;
        std::copy(slots, slots + SLOT_COUNT, f.regs);
        spill_init(f, frame_count, 0);
        for (uint32_t i = 0; i < frame_count; ++i)
            spill_ref(f, i) = frame[i];
        f.has_ret = false;
        frames_push(std::move(f));

        // A CALL/DISPATCH pushes a frame; keep stepping until control returns
        // to the translated function (or the entry frame finishes).
        const size_t depth = frames_size();
        uint32_t guard = 0;
        do {
            if (step_once() == StepOutcome::DONE) break;
            if (++guard > 10000000u)
                fk(EK_STEP, "service: step limit exceeded inside a call");
        } while (frames_size() > depth ||
                 (!frames_empty() && frames_back().pc == pc));

        if (!frames_empty()) {
            const Frame& out = frames_back();
            std::copy(out.regs, out.regs + SLOT_COUNT, slots);
            const size_t n = std::min<size_t>(frame_count, spill_size(out));
            for (size_t i = 0; i < n; ++i) frame[i] = spill_ref(
                const_cast<Frame&>(out), i);
        }
        service_steps_total_ += result_.steps;
        return 0;
    } catch (const JmsError& e) {
        // Mirror the template path's origin annotation (run(): `at $Core::x:N`).
        // Without it, an error raised inside a native service call loses the
        // package name -- e.g. double-free reported only as a bare message.
        const std::string where = origin_text(func_index, pc);
        last_error_ = where.empty() ? e.what()
                                    : std::string(e.what()) + "\n  at " + where;
        service_steps_total_ += result_.steps;
        return 1;
    } catch (const std::exception& e) {
        last_error_ = e.what();
        service_steps_total_ += result_.steps;
        return 2;
    }
}

// ---------------------------------------------------------------------------
// 3.3 runtime service stub host. The service Interpreter is created ONCE per
// execution so the logic stack (6.1) and dispatch-slot state survive across
// the many call sites a translated function may contain.
// ---------------------------------------------------------------------------
namespace {
struct ServiceHost {
    Interpreter* interp = nullptr;
    int64_t*     frame  = nullptr;
    uint32_t     frame_count = 0;
    std::string  dispatch_error;
    static int32_t step(void* self, uint32_t fi, uint32_t pc, int64_t* slots) {
        auto* h = static_cast<ServiceHost*>(self);
        h->dispatch_error.clear();
        return h->interp->service_step(fi, pc, slots, h->frame, h->frame_count);
    }
    // Cold path for inline IR_DISPATCH: extension chain, default impl, or a
    // missing tag. Returns the impl function index or -1 with exact error text.
    static int32_t dispatch(void* self, uint32_t owner, uint32_t di) {
        auto* h = static_cast<ServiceHost*>(self);
        h->dispatch_error.clear();
        try {
            return static_cast<int32_t>(h->interp->change().dispatch(owner, di));
        } catch (const JmsError& e) {
            h->dispatch_error = e.what();
            return -1;
        } catch (const std::exception& e) {
            h->dispatch_error = e.what();
            return -1;
        }
    }
    static const char* error(void* self) {
        auto* h = static_cast<ServiceHost*>(self);
        return !h->dispatch_error.empty() ? h->dispatch_error.c_str()
                                          : h->interp->last_error();
    }
};
} // namespace

// ---------------------------------------------------------------------------
// JER facade
// ---------------------------------------------------------------------------
bool JER::init(const std::string& path) {
    msrt_ = std::make_unique<LoadedMsrt>(load_msrt(path));
    return setup();
}

bool JER::init_from_bytes(std::vector<uint8_t> bytes, const std::string& name) {
    msrt_ = std::make_unique<LoadedMsrt>(load_msrt_bytes(std::move(bytes), name));
    return setup();
}

bool JER::setup() {
    // 10.2: load bridges, prepare libffi call plans and resolve symbol
    // addresses at load time. Nothing is written back into the image (INV-2).
    ffi_ = std::make_unique<FfiRuntime>(msrt_->abis, msrt_->ffi_syms,
                                        msrt_->ffi_fields, msrt_->ffi_structs,
                                        msrt_->ffi_callbacks, os_exe_dir());

    // 10.4: register the reverse invoker BEFORE execution and materialise
    // every statically declared thunk once, at load time.
    ffi_->set_jms_invoker([this](uint32_t fn, const int64_t* a, uint32_t n) {
        return invoke_function(fn, a, n);
    });
    ffi_->prepare_static_closures();

    // 3.1 component registry. Components live on JER and are shared by the
    // template stub; the logic stack stays per-invocation (6.1).
    comps_ = std::make_unique<JerComponents>();
    comps_->pools = std::make_unique<MemoryPool>();
    comps_->change = std::make_unique<ChangeTable>(
        msrt_->changes, msrt_->functions.size(), msrt_->runtime_slots);
    // Load-time slots exist so `run_change()` always finds something: without
    // an implementation it must land on the root's own fallback, not on 0.
    for (const auto& cs : msrt_->change_sets) {
        if (!cs.at_load) continue;
        if (cs.kind == 2) comps_->change->register_ext(cs.owner, cs.di, cs.impl);
        else              comps_->change->set(cs.owner, cs.di, cs.impl);
    }
    comps_->abi_registry = ffi_.get();

    // v2 super-binding: size the shared stack area from the largest
    // IR_STACK_AREA hint emitted by the compiler. Extra slack absorbs a coarse
    // out-of-range index without touching a neighbouring page.
    {
        uint64_t need = 0;
        for (const auto& f : msrt_->functions)
            for (const auto& in : f.insts)
                if (in.opcode == IR_STACK_AREA && in.imm > 0)
                    need = std::max<uint64_t>(need, static_cast<uint64_t>(in.imm));
        const size_t slots = static_cast<size_t>(need / sizeof(int64_t)) + 64;
        comps_->stack_area.assign(slots, 0);
    }

    // 3.7: every function starts UNRESOLVED; translate() upgrades it.
    states_.clear();
    for (size_t i = 0; i < msrt_->functions.size(); ++i) states_.emplace_back();
    {
        const std::string root = ump_root();
        cache_ = root.empty() ? nullptr
                              : std::make_unique<UmpCache>(root, platform_);
    }

    // Labelled classes are handed to their library once, after every component
    // is ready and before any user code runs.
    if (msrt_->meta_init != 0xFFFFFFFF)
        invoke_function(msrt_->meta_init, nullptr, 0);
    return true;
}

// Where translated code is cached. Defaults to the executable's directory
// (`<exe>/ump/`), which keeps a copied bundle self-contained; JMS_UMP_DIR
// redirects it, and JMS_NO_UMP=1 turns caching off entirely.
std::string JER::ump_root() {
    if (const char* off = std::getenv("JMS_NO_UMP")) {
        if (off && *off && *off != '0') return std::string();
    }
    if (const char* dir = std::getenv("JMS_UMP_DIR")) {
        if (dir && *dir) return dir;
    }
    return os_exe_dir();
}

void JER::set_env(const std::string& sym, int64_t value) { env_[sym] = value; }

bool JER::is_library() const {
    return msrt_ && std::memcmp(msrt_->header.magic, "MDLL", 4) == 0;
}

namespace {

// One condition from the hook table: "ifdef:SYM" or "if:SYM>=7".
bool eval_hook_cond(const std::string& spec,
                    const std::map<std::string, int64_t>& env,
                    std::string* why) {
    if (spec.rfind("ifdef:", 0) == 0) {
        const std::string sym = spec.substr(6);
        auto it = env.find(sym);
        if (it == env.end()) { *why = sym + " undefined"; return false; }
        *why = sym + " defined";
        return true;
    }
    if (spec.rfind("if:", 0) != 0) {
        *why = "malformed condition '" + spec + "'";
        return false;
    }
    const std::string rest = spec.substr(3);
    const size_t p = rest.find_first_of("<>!=");
    if (p == std::string::npos) {
        *why = "malformed condition '" + spec + "'";
        return false;
    }
    std::string op(1, rest[p]);
    if (p + 1 < rest.size() && rest[p + 1] == '=') op += '=';
    const std::string sym = rest.substr(0, p);
    const int64_t value = std::strtoll(rest.c_str() + p + op.size(), nullptr, 10);
    auto it = env.find(sym);
    if (it == env.end()) { *why = sym + " undefined"; return false; }
    const int64_t lhs = it->second;
    bool ok = false;
    if (op == ">=") ok = lhs >= value;
    else if (op == ">") ok = lhs > value;
    else if (op == "<=") ok = lhs <= value;
    else if (op == "<") ok = lhs < value;
    else if (op == "==") ok = lhs == value;
    else if (op == "!=") ok = lhs != value;
    *why = sym + "=" + std::to_string(lhs) + " " + op + " " +
           std::to_string(value);
    return ok;
}

} // namespace

void JER::set_platform(const PlatformDesc& p) {
    platform_ = p;
    platform_overridden_ = true;
    if (cache_) {
        const std::string root = ump_root();
        cache_ = root.empty() ? nullptr
                              : std::make_unique<UmpCache>(root, platform_);
    }
    states_.clear();
    if (msrt_)
        for (size_t i = 0; i < msrt_->functions.size(); ++i) states_.emplace_back();
}

void JER::shutdown() {
    states_.clear();
    comps_.reset();
    ffi_.reset();
    msrt_.reset();
    cache_.reset();
}
LoadedMsrt* JER::load(const std::string& path) {
    return init(path) ? msrt_.get() : nullptr;
}

std::vector<uint8_t> JER::native_code_of(uint32_t func_index) {
    if (func_index >= states_.size()) return {};
    // Entry=false keeps the emitted code comparable for every function: the
    // entry prologue differs (it sets up the context), which would make a
    // listing of `main` look unlike the same code called inline.
    NativeFunction* nf = translate(func_index, true);
    if (!nf) return {};
    return nf->code;
}

NativeFunction* JER::translate(uint32_t func_index, bool is_entry) {
    // The UMP cache is optional (JMS_NO_UMP=1); it must never gate the
    // deterministic translation itself.
    if (!msrt_ || func_index >= states_.size()) return nullptr;
    FunctionState& st = states_[func_index];
    if (st.track == ExecutionTrack::TRACK_TRANSLATED && st.translated_code)
        return st.translated_code.get();

    Translator tr(platform_);
    auto nf = tr.translate(*msrt_, func_index, is_entry);
    // Deterministic size of the emitted code. Wall-clock on a shared machine
    // swings 2-10x, so "did this optimisation shrink the code?" can only be
    // answered by counting bytes; the numbers never move with load.
    if (nf) code_bytes_[func_index] = static_cast<uint32_t>(nf->code.size());
    if (!nf) {
        // 3.7: unresolvable IR stays on the template stub. pending_count is
        // the number of opcodes outside the emitted subset, NOT a counter.
        uint32_t pending = 0;
        for (const auto& in : msrt_->functions[func_index].insts)
            if (!tr.supports_opcode(in.opcode)) ++pending;
        st.track = ExecutionTrack::TRACK_UNRESOLVED;
        st.pending_count = pending;
        return nullptr;
    }

    // 3.6: cache the translation result. A cached image that differs from a
    // fresh deterministic translation is an INV-1 violation, not a cache hit.
    // Only the C++ ENTRY has the ABI prologue; an inline CALL target emits a
    // different (but equally deterministic) prologue. The 2.0 cache keys only
    // by function index, so neither case is cached when CALL is in play.
    const bool cacheable = cache_ && is_entry && nf->call_patches.empty();
    if (cacheable) {
        const std::string cp = cache_->path_for(msrt_->header.content_hash, func_index);
        auto cached = cache_->load(cp, msrt_->header.content_hash);
        if (cached) {
            if (cached->code != nf->code)
                fk(EK_INTERNAL, "INV-1 violated: cached translation differs from "
                               "the deterministic translation");
        } else {
            cache_->save(cp, *nf, msrt_->header.content_hash);
        }
    }

    st.translated_code = std::move(nf);
    st.track = ExecutionTrack::TRACK_TRANSLATED;
    st.pending_count = 0;
    return st.translated_code.get();
}

int64_t JER::alloc_handle(uint8_t level, uint32_t size) {
    return comps_->pools->alloc(level, size);
}
void* JER::alloc(uint8_t level, uint32_t size) {
    // 3.1 signature, 7.3 semantics: an opaque handle encoded as a pointer.
    // It must never be dereferenced, and the ABI never retains it.
    const uint64_t h = static_cast<uint64_t>(alloc_handle(level, size));
    return reinterpret_cast<void*>(static_cast<uintptr_t>(h));
}
void JER::free(void* ptr) {
    free_block(static_cast<int64_t>(reinterpret_cast<uintptr_t>(ptr)));
}
void JER::free_block(int64_t handle) { comps_->pools->free(handle); }
bool JER::demote_block(int64_t handle) {
    if (!comps_) return false;
    return comps_->pools->demote(handle);
}
bool JER::load_block(int64_t handle) {
    if (!comps_) return false;
    return comps_->pools->load(handle);
}
uint32_t JER::dispatch(uint32_t owner, uint32_t di) {
    return comps_->change->dispatch(owner, di);
}
void* JER::dispatch(FunctionObject* func, uint64_t tag) {
    const uint32_t owner = func ? func->index : 0;
    const uint32_t impl = dispatch(owner, static_cast<uint32_t>(tag));
    return reinterpret_cast<void*>(static_cast<uintptr_t>(impl));
}
size_t JER::translated_count() const {
    return static_cast<size_t>(std::count_if(
        states_.begin(), states_.end(), [](const FunctionState& s) {
            return s.track == ExecutionTrack::TRACK_TRANSLATED;
        }));
}
size_t JER::unresolved_count() const {
    return states_.size() - translated_count();
}

int64_t JER::invoke_function(uint32_t func_index,
                             const int64_t* args, uint32_t argc) {
    // A fresh template-stub context for a foreign callback: shared pool /
    // dispatch slots, but its own frame and logic stack (re-entrant).
    Interpreter nested(*msrt_, *ffi_, *comps_);
    return nested.run_function(func_index, args, argc);
}

namespace {
std::string hex32(uint32_t v) {
    char buf[9];
    std::snprintf(buf, sizeof(buf), "%08X", v);
    return std::string(buf);
}
} // namespace

void JER::attach_classes(std::vector<ClassDesc> classes) {
    for (const auto& c : classes) {
        std::string why;
        if (!class_layout_ok(c, &why))
            fk(EK_INTERNAL, "class '" + c.name + "' has an inconsistent layout: " + why);
    }
    if (msrt_ && msrt_->has_class_layout && !classes.empty()) {
        const uint32_t got = class_layout_hash(classes);
        if (got != msrt_->class_layout_hash)
            fk(EK_INTERNAL, 
                "class files do not match this image: layout 0x" +
                hex32(got) + " but the image was built with 0x" +
                hex32(msrt_->class_layout_hash) +
                " (stale classes/ folder, or a .cls was edited)");
    }
    if (msrt_) msrt_->classes = std::move(classes);
}

const std::vector<ClassDesc>& JER::classes() const {
    static const std::vector<ClassDesc> empty;
    return msrt_ ? msrt_->classes : empty;
}

bool JER::has_class_layout() const {
    return msrt_ && msrt_->has_class_layout;
}

void JER::verify_image_immutable() const {
    if (!msrt_) return;
    // INV-2 / 2.8 testable condition: re-hash the in-memory image and compare
    // it against the hash sealed in the header. Any runtime write is detected.
    if (hash_msrt(msrt_->image_bytes, msrt_->image_size) != msrt_->header.content_hash)
        fk(EK_INTERNAL, "INV-2 violated: the .msrt image was modified at runtime");
}

// The facts a `#ifdef(...)` hook may test about the machine it is running on.
// One table, one place: a new platform costs one `#elif` here, and the OS /
// architecture / word size / endianness names stay consistent everywhere.
void seed_host_env(std::map<std::string, int64_t>& env) {
#if defined(_WIN32)
    env["___windows___"] = 10;
#elif defined(__APPLE__)
    env["___macos___"] = 13;
#elif defined(__linux__)
    env["___linux___"] = 6;
#elif defined(__FreeBSD__)
    env["___freebsd___"] = 13;
#endif
#if defined(__x86_64__) || defined(_M_X64)
    env["___x64___"] = 1;
#elif defined(__aarch64__) || defined(_M_ARM64)
    env["___arm64___"] = 1;
#elif defined(__riscv)
    env["___riscv___"] = 1;
#endif
    // Word size and byte order are part of the ABI the image is written for;
    // a program that branches on them must be able to ask.
    env["___pointer_bits___"] = static_cast<int64_t>(sizeof(void*) * 8);
    env["___little_endian___"] =
        ([]() -> int64_t { const uint16_t v = 1; return *reinterpret_cast<const uint8_t*>(&v) == 1 ? 1 : 0; })();
    env["___jms___"] = 1;
}

RunResult JER::execute(RunOptions opt) {
    if (!msrt_ || !ffi_ || !comps_) fk(EK_FFI, "JER not initialized");
    verify_image_immutable();
    // E6: an image built with `--platform=` is bound to that platform; running
    // it on a different host platform is refused unless explicitly overridden.
    if (msrt_->has_platform_fp && !platform_overridden_ &&
        msrt_->platform_fp != platform_.platform_fp) {
        std::ostringstream fpstr;
        fpstr << std::hex;
        for (uint8_t b : msrt_->platform_fp) fpstr << static_cast<int>(b);
        fk(EK_INTERNAL,
           "image was built for platform fp 0x" + fpstr.str() +
           ", current host is " + std::string(platform_.name) +
           " (rebuild or pass --platform= to override)");
    }
    // Entry declared UTF-8 support (`~> [..., "UTF-8", ...]`): configure the
    // host console so all entry output is emitted as UTF-8 bytes. On POSIX the
    // byte stream is already UTF-8; on Windows the console code page must be
    // switched explicitly (redirected stdout is unaffected).
    if (msrt_->header.flags & FLAG_ENV_UTF8) {
#ifdef _WIN32
        SetConsoleOutputCP(CP_UTF8);
        SetConsoleCP(CP_UTF8);
#endif
    }
    ffi_->set_jms_invoker([this](uint32_t fn, const int64_t* a, uint32_t n) {
        return invoke_function(fn, a, n);
    });

    // @edit/@add apply before anything runs; their conditions are a RUNTIME
    // decision (`#` in the source), evaluated against the environment this
    // process actually found.
    hooks_decision_.clear();
    if (!msrt_->hooks.empty()) {
        if (env_.empty()) seed_host_env(env_);
        for (const auto& hk : msrt_->hooks) {
            bool applied = true;
            std::string detail;
            if (!hk.cond.empty()) {
                size_t start = 0;
                for (;;) {
                    const size_t comma = hk.cond.find(',', start);
                    const std::string one = hk.cond.substr(
                        start, comma == std::string::npos ? std::string::npos
                                                          : comma - start);
                    std::string why;
                    applied = eval_hook_cond(one, env_, &why) && applied;
                    detail += (detail.empty() ? "" : " && ") + why;
                    if (comma == std::string::npos) break;
                    start = comma + 1;
                }
            } else {
                detail = "unconditional";
            }
            hooks_decision_.push_back(
                std::string(hk.is_edit ? "@edit " : "@add  ") + hk.object +
                (hk.member.empty() ? "" : "::" + hk.member) + ": " +
                (applied ? "applied" : "skipped") + " (" + detail + ")");
        }
    }

    uint32_t entry = msrt_->header.entry_index;
    if (!opt.entry.empty()) {
        // `@entry` selection by name: the image may carry several entries and
        // the header only records the default one.
        bool found = false;
        for (uint32_t i = 0; i < msrt_->functions.size(); ++i)
            if (msrt_->functions[i].name == opt.entry) { entry = i; found = true; break; }
        if (!found) fk(EK_INTERNAL, "no @entry named '" + opt.entry + "'");
    }
    std::vector<const NativeFunction*> program;
    if (opt.engine != Engine::TEMPLATE) {
        // 3.3 inline CALL: every function goes into ONE code page. A missing
        // translation makes the whole program fall back to the template stub.
        bool complete = true;
        for (uint32_t i = 0; i < msrt_->functions.size(); ++i) {
            NativeFunction* f = translate(i, i == entry);
            if (!f) complete = false;
            program.push_back(f);
        }
        if (!complete) program.clear();
    }
    if (opt.engine == Engine::NATIVE && program.empty())
        fk(EK_INTERNAL, "a function is TRACK_UNRESOLVED: deterministic "
                       "translation is not available (" +
                       std::string(Translator::subset_name(platform_)) + ")");

    RunResult r;
    if (!program.empty()) {
        // One contiguous frame area, sliced into 64 layers of `stride`
        // slots; r12 moves one layer per inline CALL and back on return.
        uint32_t stride = 8;
        for (const auto& f : msrt_->functions)
            stride = std::max(stride, std::max<uint32_t>(f.spill_count, 1u) * 8u);
        stride = (stride + 7u) & ~7u;
        // The register file is inline in the context (see NativeContext); the
        // service stub receives a pointer to it from the emitted `lea`.
        auto frame = std::make_unique<int64_t[]>(static_cast<size_t>(stride / 8) * 64);
        RunOptions service_opt;
        service_opt.max_steps = opt.max_steps;
        // The service stub answers argc()/argv(i) too, so it needs the same
        // argument vector as the interpreter.
        service_opt.args = opt.args;
        Interpreter service(*msrt_, *ffi_, *comps_, service_opt);
        ServiceHost host{&service, frame.get(), stride / 8};

        // 3.3 inline IR_DISPATCH: live slot-page view + one code-address slot
        // per function, filled by execute_program with the linked code page's
        // absolute entry addresses. JMS_NO_INLINE_DISPATCH=1 disables it.
        JmsDispatchDesc ddesc{};
        std::vector<const void*> code_addrs;
        if (!std::getenv("JMS_NO_INLINE_DISPATCH")) {
            comps_->change->fill_dispatch_desc(ddesc);
            code_addrs.assign(msrt_->functions.size(), nullptr);
            ddesc.code_addrs = code_addrs.data();
            ddesc.code_count = static_cast<uint32_t>(code_addrs.size());
        }
        NativeContext ctx;
        ctx.slots = ctx.regs;
        ctx.max_steps = static_cast<uint32_t>(
            std::min<uint64_t>(opt.max_steps, UINT32_MAX));
        ctx.service_self = &host;
        ctx.service_step = &ServiceHost::step;
        ctx.service_dispatch = &ServiceHost::dispatch;
        ctx.last_error = &ServiceHost::error;
        ctx.load_desc.dispatch = ddesc.flat ? &ddesc : nullptr;
        // Inline heap descriptor: real pool block-array address + offsets,
        // computed once here from the C++ object. The emitted code reads
        // these, so no C++ layout constant is baked into the emitter. Always
        // publish it: JMS_NO_INLINE_LOAD only disables inline LOAD in the
        // emitters, while inline STORE still reads the same descriptor.
        {
            const auto bv = service.pool().block_view();
            ctx.load_desc.blocks_base = bv.base;
            ctx.load_desc.blocks_size = bv.count;
            ctx.load_desc.block_stride = bv.stride;
            ctx.load_desc.off_data = static_cast<uint16_t>(bv.off_data);
            ctx.load_desc.off_alive = static_cast<uint16_t>(bv.off_alive);
            ctx.load_desc.off_state = static_cast<uint16_t>(bv.off_state);
            ctx.load_desc.off_size = static_cast<uint16_t>(bv.off_size);
            ctx.load_desc.enabled = 1;
        }
        // 3.3: highest legal r12 for the inline-CALL depth check. r12 starts
        // at frame_base and advances by `stride` per CALL; layer 63 is the
        // last one that fits, so entering layer 64 is an error.
        ctx.load_desc.frame_limit =
            reinterpret_cast<const uint8_t*>(frame.get()) +
            static_cast<size_t>(stride) * (MAX_FRAME_DEPTH - 1);
        ctx.load_desc.stack_base = comps_->stack_area.empty()
            ? nullptr : comps_->stack_area.data();
        r.value = Executor::execute_program(program, entry, &ctx,
                                            frame.get(), stride, platform_);
        r.steps = ctx.steps + service.steps_consumed();
        r.engine_used = "native";
        r.native_hash = program[entry] ? program[entry]->hash : 0;
    } else {
        // 3.7 TRACK_UNRESOLVED template stub (also the correctness oracle).
        Interpreter interpreter(*msrt_, *ffi_, *comps_, opt);
        r = (entry == msrt_->header.entry_index) ? interpreter.run()
                                                 : interpreter.run_entry(entry);
        r.engine_used = "template";
    }
    verify_image_immutable();
    r.hooks = hooks_decision_;
    return r;
}

} // namespace jms
