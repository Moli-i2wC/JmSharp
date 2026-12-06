// Native C ABI sample for the JMS intrusive-pointer FFI and the libffi-driven
// bridge. Built as a shared library by CMake (ffi_sample target) or by the
// test runner. JMS never inserts an object header into any of these objects:
// all JMS metadata lives in the runtime side table (whitepaper 8.4).
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(_WIN32)
#define JMS_FFI_EXPORT extern "C" __declspec(dllexport)
#else
#define JMS_FFI_EXPORT extern "C" __attribute__((visibility("default")))
#endif

// ---------------------------------------------------------------------------
// ABI "c": ordinary native C layout, little-endian scalars.
// ---------------------------------------------------------------------------
struct Rect {
    int32_t w;       // offset 0, width 4
    int32_t h;       // offset 4, width 4
    int64_t area;    // offset 8, width 8
};

struct Vec2 {
    double x;        // offset 0
    double y;        // offset 8
};

// 10.3: explicit-offset layouts. Pair mimics a flattened nested struct;
// Union64 overlaps two members at offset 0.
struct Pair { int64_t a; int64_t b; };
struct Union64 { union { int64_t wide; int32_t narrow; } u; };

namespace {
Rect    g_rect;
int64_t g_live  = 0;
int64_t g_error = 0;
uint8_t g_packed[17];   // packed + big-endian external ABI object
}

JMS_FFI_EXPORT Rect* make_rect(int32_t w, int32_t h) {
    g_rect.w    = w;
    g_rect.h    = h;
    g_rect.area = static_cast<int64_t>(w) * static_cast<int64_t>(h);
    ++g_live;
    return &g_rect;
}
JMS_FFI_EXPORT void* rect_w_ptr(Rect* r) { return &r->w; }
JMS_FFI_EXPORT void* rect_h_ptr(Rect* r) { return &r->h; }
JMS_FFI_EXPORT int64_t rect_area(Rect* r) {
    return static_cast<int64_t>(r->w) * static_cast<int64_t>(r->h);
}
JMS_FFI_EXPORT int64_t rect_area_field(Rect* r) { return r->area; }
JMS_FFI_EXPORT int64_t rect_check_layout(Rect* r) {
    if (!r) return 0;
    if (offsetof(Rect, w) != 0 || offsetof(Rect, h) != 4 ||
        offsetof(Rect, area) != 8 || sizeof(Rect) != 16) return 0;
    return 1;
}

// ---------------------------------------------------------------------------
// libffi scalar marshalling: floating point, wide integer types and arity > 4
// cannot be expressed by an integer-only static thunk.
// ---------------------------------------------------------------------------
JMS_FFI_EXPORT double mul_f64(double a, double b) { return a * b; }
JMS_FFI_EXPORT float  mul_f32(float a, float b)  { return a * b; }
JMS_FFI_EXPORT double mix_scalars(double a, float b, int32_t c, double d) {
    return a * static_cast<double>(b) + static_cast<double>(c) + d;
}
JMS_FFI_EXPORT int64_t sum7(int32_t a, int16_t b, uint8_t c, int8_t d,
                            uint32_t e, int64_t f, uint16_t g) {
    return static_cast<int64_t>(a) + b + c + d + e + f + g;
}
JMS_FFI_EXPORT int64_t sign_extend_i8(int8_t x)  { return static_cast<int64_t>(x); }
JMS_FFI_EXPORT int64_t zero_extend_u16(uint16_t x) { return static_cast<int64_t>(x); }
JMS_FFI_EXPORT uint64_t u64_roundtrip(uint64_t x, uint32_t shift) { return x >> shift; }

// ---------------------------------------------------------------------------
// By-value struct: argument AND return. Windows x64 passes/returns a 16-byte
// struct through a hidden pointer; libffi's ffi_type(FFI_TYPE_STRUCT) handles
// that. JMS holds a box id, the bridge resolves it to a real buffer.
// ---------------------------------------------------------------------------
JMS_FFI_EXPORT Vec2 vec_add(Vec2 a, Vec2 b) {
    Vec2 r;
    r.x = a.x + b.x;
    r.y = a.y + b.y;
    return r;
}
JMS_FFI_EXPORT double vec_dot(Vec2 a, Vec2 b) { return a.x * b.x + a.y * b.y; }
JMS_FFI_EXPORT int64_t vec_is_eq(Vec2 a, double x, double y) {
    return (a.x == x && a.y == y) ? 1 : 0;
}

// ---------------------------------------------------------------------------
// Reverse bridge: foreign C calls back into a JMS function through an
// ffi_closure trampoline produced by libffi.
// ---------------------------------------------------------------------------
JMS_FFI_EXPORT int64_t apply_twice(int64_t (*fn)(int32_t, int32_t),
                                   int32_t a, int32_t b) {
    return fn(a, b) + fn(a + 1, b);
}
JMS_FFI_EXPORT double apply_f64(double (*fn)(double, double),
                                double a, double b) {
    return fn(a, b) + fn(a * 2.0, b);
}

// ---------------------------------------------------------------------------
// ABI "cpack": a packed (align 1) object whose integer fields are big-endian.
// This is a REAL layout/encoding difference that the cpack bridge must own;
// the ABI-neutral kernel only ever sees (base address, width).
// ---------------------------------------------------------------------------
namespace {
void put_be32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v >> 24); p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);  p[3] = static_cast<uint8_t>(v);
}
void put_be64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>(v >> (56 - 8 * i));
}
uint32_t get_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  | static_cast<uint32_t>(p[3]);
}
uint64_t get_be64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
    return v;
}
}

JMS_FFI_EXPORT void* make_packed(int32_t w, int32_t h) {
    g_packed[0] = 0xA5;                                    // tag @0
    put_be32(g_packed + 1, static_cast<uint32_t>(w));      // w   @1, big-endian
    put_be32(g_packed + 5, static_cast<uint32_t>(h));      // h   @5, big-endian
    put_be64(g_packed + 9,
             static_cast<uint64_t>(static_cast<int64_t>(w) * h)); // area @9
    return g_packed;
}
JMS_FFI_EXPORT void* packed_h_ptr(void* p) {
    return static_cast<uint8_t*>(p) + 5;   // MEMBER address, not object base
}
JMS_FFI_EXPORT int64_t packed_read_h_be(void* p) {
    return static_cast<int64_t>(get_be32(static_cast<uint8_t*>(p) + 5));
}
JMS_FFI_EXPORT int64_t packed_read_w_be(void* p) {
    return static_cast<int64_t>(get_be32(static_cast<uint8_t*>(p) + 1));
}
JMS_FFI_EXPORT int64_t packed_read_area_be(void* p) {
    return static_cast<int64_t>(get_be64(static_cast<uint8_t*>(p) + 9));
}
JMS_FFI_EXPORT int64_t packed_check_layout(void* p) {
    if (!p) return 0;
    const uint8_t* b = static_cast<const uint8_t*>(p);
    // No JMS header inserted: tag at 0, w at 1, h at 5, area at 9, size 17.
    if (b[0] != 0xA5) return 0;
    if (sizeof(g_packed) != 17) return 0;
    return 1;
}

// ---------------------------------------------------------------------------
// 10.3 variadic bridge: JMS declares `i64(i64,...)`, the fixed count is the
// first argument and the variadic tail is passed as int64 bit patterns.
// ---------------------------------------------------------------------------
// 10.3: reverse callback returning a struct by value. JMS supplies a thunk;
// the boxed JMS return is copied into libffi's struct return buffer.
typedef Vec2 (*Vec2Callback)(void);
JMS_FFI_EXPORT Vec2 call_vec_cb(Vec2Callback cb) { return cb(); }

JMS_FFI_EXPORT double mix_f64(double a, double b) { return a + b; }
JMS_FFI_EXPORT int64_t f64_bits(double v) {
    int64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

JMS_FFI_EXPORT int64_t pair_sum(Pair p) { return p.a + p.b; }
JMS_FFI_EXPORT int64_t union_wide(Union64 v) { return v.u.wide; }

JMS_FFI_EXPORT int64_t sum_varargs(int64_t count, ...) {
    va_list ap;
    va_start(ap, count);
    int64_t sum = 0;
    for (int64_t i = 0; i < count; ++i) sum += va_arg(ap, int64_t);
    va_end(ap);
    return sum;
}

// ---------------------------------------------------------------------------
// 7.3 handle-only bridge: the foreign side receives an opaque JMS handle ID
// (an integer), never a raw object address. It may retain the ID across JMS
// pool migrations; the runtime rewrites the handle table entry, so the ID
// stays valid. This C code never knows (or needs) the object address.
// ---------------------------------------------------------------------------
static uint64_t g_retained_handle = 0;
JMS_FFI_EXPORT uint64_t handle_retain(uint64_t id) {
    g_retained_handle = id;
    return id;
}
JMS_FFI_EXPORT uint64_t handle_retained() { return g_retained_handle; }

// ---------------------------------------------------------------------------
// Bridge hooks: lifetime (10.4) and exception translation (7.2).
// ---------------------------------------------------------------------------
JMS_FFI_EXPORT void jms_release(void* p) {
    (void)p;
    if (g_live > 0) --g_live;
}
JMS_FFI_EXPORT int64_t jms_live_count() { return g_live; }
JMS_FFI_EXPORT int64_t jms_last_error() { return g_error; }
JMS_FFI_EXPORT void     clear_abi_error() { g_error = 0; }
JMS_FFI_EXPORT int64_t  raise_abi_error(int64_t code) { g_error = code; return code; }
