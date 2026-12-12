#pragma once
// Per-class / per-type description files (".cls").
//
// WHY SEPARATE FILES
// ------------------
// The IR image carries field OFFSETS as immediates, which is what makes object
// access fast. It does not, and should not, carry the *layout description*:
// that is what lets a bundle say "this is what a Point looks like" once, in a
// form a tool or a host can read, diff, or replace.
//
// So a bundle is:
//
//     <bundle>/<name>.ir            the IR image (execution; self-sufficient)
//     <bundle>/classes/Point.cls    one complete type description per class
//
// The IR still runs if the .cls files are absent. They are the *truth about the
// layout*, checked against the image when both are present -- swapping one is
// how a host varies types at run time (ROADMAP 6.22).
//
// FORMAT (JCLS v1, little endian)
// ------------------------------
//   4   magic "JCLS"
//   4   version = 1
//   4   flags            bit0 = template record, bit1 = has padding
//   4   id               stable index inside the bundle (sorted by name)
//   4   size             total bytes INCLUDING trailing padding
//   4   align            alignment of an instance
//   4   field_count
//   4   name_len
//   ..  name             (utf-8, no NUL)
//   ..  pad to 4
//   per field:
//       4 offset         byte offset from the object start
//       4 size           bytes the field occupies
//       4 pad_before     bytes of filler between the previous field and this
//       1 type_code      ClassTypeCode
//       3 reserved
//       4 name_len
//       .. name, pad to 4
//       4 type_name_len   the field's class when type == CT_OBJ, else 0
//       .. type_name, pad to 4
//   4   tail_pad         filler after the last field
//   4   crc32            over everything above
//
// `pad_before`/`tail_pad` are the "variable padding bytes": the layout is
// described as fields *plus* the holes between them, so a consumer can rebuild
// the exact byte image of an instance without guessing.
#include <cstdint>
#include <string>
#include <vector>

#include "common/jms_core.h"

namespace jms {

// Stable on-disk type codes. They are NOT JType's enum values: the wire format
// must not change when the compiler reorders its internal enum.
enum ClassTypeCode : uint8_t {
    CT_INT     = 1,
    CT_BOOL    = 2,
    CT_FLOAT   = 3,     // f64
    CT_FLOAT32 = 4,
    CT_FULL    = 5,
    CT_MPIT    = 6,
    CT_STR     = 7,
    CT_VOID    = 8,
    CT_OBJ     = 9,     // a class instance (the field's own class is in `name`)
    CT_TYPE    = 10,    // a `type` descriptor (no storage)
};

enum ClassFlags : uint16_t {
    CLASS_TEMPLATE_RECORD = 1,   // declared with @templete
    CLASS_HAS_PADDING     = 2,   // pad_before/tail_pad are non-zero somewhere
};

const char* class_type_code_name(uint8_t code);
uint32_t    class_crc32(const uint8_t* data, size_t n);

// True when the description is internally consistent:
//   - offsets strictly increasing, no overlaps;
//   - pad_before matches the gap implied by the previous field;
//   - size == align_up(last offset + last size);
//   - tail_pad fills the remainder.
// A layout that fails this can still be parsed, but must not be trusted.
bool class_layout_ok(const ClassDesc& c, std::string* why = nullptr);

std::vector<uint8_t> build_class_image(const ClassDesc& c);
bool parse_class_image(const uint8_t* data, size_t n, ClassDesc& out,
                       std::string* err = nullptr);
inline bool parse_class_image(const std::vector<uint8_t>& b, ClassDesc& out,
                              std::string* err = nullptr) {
    return parse_class_image(b.data(), b.size(), out, err);
}

// `classes/<Name>.cls` naming. Class names may carry template decoration
// (`Vec`, `Map$K_V`); anything that is not a safe filename character becomes
// '_', and a name that collides after that gets its id appended.
std::string class_file_name(const ClassDesc& c);

// Fingerprint of a COMPLETE layout set (order independent). The image stores
// it, the bundle's .cls files must reproduce it: that is how a swapped or
// stale class file is caught at load time instead of corrupting field reads.
uint32_t class_layout_hash(const std::vector<ClassDesc>& classes);

} // namespace jms
