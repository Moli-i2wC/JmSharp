#include "common/classfile.h"

#include <cstring>
#include <algorithm>

namespace jms {

namespace {

constexpr uint32_t kJclsVersion = 1;
constexpr uint32_t kJclsSpLogicVersion = 2;   // adds the sp_logic attribute section
constexpr uint32_t kJclsMethodVersion  = 3;   // adds the method signature section
const char kMagic[4] = {'J', 'C', 'L', 'S'};

void put_u32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}
void put_bytes_padded(std::vector<uint8_t>& b, const std::string& s) {
    b.insert(b.end(), s.begin(), s.end());
    while (b.size() % 4 != 0) b.push_back(0);
}

struct Reader {
    const uint8_t* p;
    size_t         n;
    size_t         at = 0;
    bool fail = false;
    uint32_t u32() {
        if (at + 4 > n) { fail = true; return 0; }
        const uint32_t v = static_cast<uint32_t>(p[at]) |
                           (static_cast<uint32_t>(p[at + 1]) << 8) |
                           (static_cast<uint32_t>(p[at + 2]) << 16) |
                           (static_cast<uint32_t>(p[at + 3]) << 24);
        at += 4;
        return v;
    }
    uint8_t u8() {
        if (at + 1 > n) { fail = true; return 0; }
        return p[at++];
    }
    std::string str(uint32_t len) {
        if (at + len > n || len > (1u << 20)) { fail = true; return {}; }
        std::string s(reinterpret_cast<const char*>(p + at), len);
        at += len;
        while (at % 4 != 0 && at < n) ++at;      // padding after the name
        return s;
    }
};

} // namespace

const char* class_type_code_name(uint8_t code) {
    switch (code) {
        case CT_INT:     return "int";
        case CT_BOOL:    return "bool";
        case CT_FLOAT:   return "f64";
        case CT_FLOAT32: return "f32";
        case CT_FULL:    return "full";
        case CT_MPIT:    return "mpit";
        case CT_STR:     return "str";
        case CT_VOID:    return "void";
        case CT_OBJ:     return "object";
        case CT_TYPE:    return "type";
        default:         return "?";
    }
}

// Same polynomial as the image hash in jms_core.h, so one tool can verify both.
uint32_t class_crc32(const uint8_t* data, size_t n) {
    uint32_t h = 0x811C9DC5u;
    for (size_t i = 0; i < n; ++i) {
        h ^= data[i];
        h *= 16777619u;
    }
    return h;
}

bool class_layout_ok(const ClassDesc& c, std::string* why) {
    auto bad = [&](const std::string& m) {
        if (why) *why = m;
        return false;
    };
    uint32_t expect = 0;             // end of the previous field
    for (size_t i = 0; i < c.fields.size(); ++i) {
        const ClassFieldDesc& f = c.fields[i];
        if (f.size == 0) return bad("field '" + f.name + "' has zero size");
        if (f.offset != expect + f.pad_before)
            return bad("field '" + f.name + "' offset " + std::to_string(f.offset) +
                       " does not match " + std::to_string(expect) + "+" +
                       std::to_string(f.pad_before));
        if (f.offset + f.size < f.offset) return bad("field '" + f.name + "' overflows");
        expect = f.offset + f.size;
    }
    const uint32_t aligned = (expect + c.align - 1) / c.align * c.align;
    if (c.size != aligned)
        return bad("size " + std::to_string(c.size) + " is not align_up(" +
                   std::to_string(expect) + ", " + std::to_string(c.align) + ")");
    if (c.tail_pad != c.size - expect)
        return bad("tail_pad " + std::to_string(c.tail_pad) + " should be " +
                   std::to_string(c.size - expect));
    return true;
}

std::vector<uint8_t> build_class_image(const ClassDesc& c) {
    std::vector<uint8_t> b;
    b.insert(b.end(), kMagic, kMagic + 4);
    put_u32(b, c.methods.empty()
                   ? (c.sp_logics.empty() ? kJclsVersion : kJclsSpLogicVersion)
                   : kJclsMethodVersion);
    put_u32(b, c.flags);
    put_u32(b, c.id);
    put_u32(b, c.size);
    put_u32(b, c.align);
    put_u32(b, static_cast<uint32_t>(c.fields.size()));
    put_u32(b, static_cast<uint32_t>(c.name.size()));
    put_bytes_padded(b, c.name);
    for (const auto& f : c.fields) {
        put_u32(b, f.offset);
        put_u32(b, f.size);
        put_u32(b, f.pad_before);
        b.push_back(f.type);
        b.push_back(0); b.push_back(0); b.push_back(0);
        put_u32(b, static_cast<uint32_t>(f.name.size()));
        put_bytes_padded(b, f.name);
        put_u32(b, static_cast<uint32_t>(f.type_name.size()));
        put_bytes_padded(b, f.type_name);
    }
    put_u32(b, c.tail_pad);
    if (!c.sp_logics.empty() || !c.methods.empty()) {
        put_u32(b, static_cast<uint32_t>(c.sp_logics.size()));
        for (const auto& sl : c.sp_logics) {
            put_u32(b, static_cast<uint32_t>(sl.first.size()));
            put_bytes_padded(b, sl.first);
            put_u32(b, static_cast<uint32_t>(sl.second.size()));
            put_bytes_padded(b, sl.second);
        }
    }
    if (!c.methods.empty()) {
        put_u32(b, static_cast<uint32_t>(c.methods.size()));
        for (const auto& m : c.methods) {
            put_u32(b, static_cast<uint32_t>(m.first.size()));
            put_bytes_padded(b, m.first);
            put_u32(b, static_cast<uint32_t>(m.second.size()));
            put_bytes_padded(b, m.second);
        }
    }
    put_u32(b, class_crc32(b.data(), b.size()));
    return b;
}

bool parse_class_image(const uint8_t* data, size_t n, ClassDesc& out,
                       std::string* err) {
    auto fail = [&](const std::string& m) {
        if (err) *err = m;
        return false;
    };
    if (!data || n < 4 + 4 * 8) return fail("class file is too small");
    if (std::memcmp(data, kMagic, 4) != 0) return fail("bad magic, expected JCLS");
    Reader r{data, n};
    r.at = 4;
    const uint32_t version = r.u32();
    if (version != kJclsVersion && version != kJclsSpLogicVersion &&
        version != kJclsMethodVersion)
        return fail("unsupported JCLS version " + std::to_string(version));
    ClassDesc c;
    c.flags = static_cast<uint16_t>(r.u32());
    c.id    = r.u32();
    c.size  = r.u32();
    c.align = r.u32();
    const uint32_t fc = r.u32();
    const uint32_t nl = r.u32();
    if (r.fail) return fail("truncated header");
    if (fc > 4096) return fail("implausible field count");
    if (c.align == 0 || (c.align & (c.align - 1)) != 0)
        return fail("align must be a power of two");
    c.name = r.str(nl);
    if (r.fail) return fail("truncated class name");
    for (uint32_t i = 0; i < fc; ++i) {
        ClassFieldDesc f;
        f.offset     = r.u32();
        f.size       = r.u32();
        f.pad_before = r.u32();
        f.type       = r.u8();
        (void)r.u8(); (void)r.u8(); (void)r.u8();
        const uint32_t fl = r.u32();
        if (r.fail) return fail("truncated field record");
        f.name = r.str(fl);
        if (r.fail) return fail("truncated field name");
        const uint32_t tl = r.u32();
        f.type_name = r.str(tl);
        if (r.fail) return fail("truncated field type name");
        c.fields.push_back(std::move(f));
    }
    c.tail_pad = r.u32();
    if (version >= kJclsSpLogicVersion) {
        const uint32_t sc = r.u32();
        if (r.fail || sc > 4096) return fail("truncated sp_logic section");
        for (uint32_t i = 0; i < sc; ++i) {
            const uint32_t ol = r.u32();
            std::string owner = r.str(ol);
            const uint32_t al = r.u32();
            std::string args = r.str(al);
            if (r.fail) return fail("truncated sp_logic entry");
            c.sp_logics.emplace_back(std::move(owner), std::move(args));
        }
    }
    if (version >= kJclsMethodVersion) {
        const uint32_t mc = r.u32();
        if (r.fail || mc > 4096) return fail("truncated method section");
        for (uint32_t i = 0; i < mc; ++i) {
            const uint32_t nl = r.u32();
            std::string name = r.str(nl);
            const uint32_t sl = r.u32();
            std::string sig = r.str(sl);
            if (r.fail) return fail("truncated method entry");
            c.methods.emplace_back(std::move(name), std::move(sig));
        }
    }
    const uint32_t want = r.u32();
    if (r.fail) return fail("truncated tail");
    if (r.at != n) return fail("trailing bytes after the CRC");
    const uint32_t got = class_crc32(data, n - 4);
    if (got != want) return fail("CRC mismatch (file is corrupt)");
    out = std::move(c);
    return true;
}

uint32_t class_layout_hash(const std::vector<ClassDesc>& classes) {
    // Sort by name so the hash is stable regardless of emission order, then
    // fold in every byte of the layout.
    std::vector<const ClassDesc*> sorted;
    sorted.reserve(classes.size());
    for (const auto& c : classes) sorted.push_back(&c);
    std::sort(sorted.begin(), sorted.end(),
              [](const ClassDesc* a, const ClassDesc* b) { return a->name < b->name; });
    std::vector<uint8_t> buf;
    auto push = [&](const std::string& s) {
        buf.insert(buf.end(), s.begin(), s.end());
        buf.push_back(0);
    };
    for (const ClassDesc* c : sorted) {
        push(c->name);
        for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((c->size >> (i * 8)) & 0xFF));
        buf.push_back(static_cast<uint8_t>(c->flags & 0xFF));
        buf.push_back(static_cast<uint8_t>(c->align & 0xFF));
        buf.push_back(static_cast<uint8_t>(c->fields.size() & 0xFF));
        for (const auto& f : c->fields) {
            push(f.name);
            push(f.type_name);
            buf.push_back(f.type);
            for (int i = 0; i < 4; ++i) {
                buf.push_back(static_cast<uint8_t>((f.offset >> (i * 8)) & 0xFF));
                buf.push_back(static_cast<uint8_t>((f.size >> (i * 8)) & 0xFF));
                buf.push_back(static_cast<uint8_t>((f.pad_before >> (i * 8)) & 0xFF));
            }
        }
        for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((c->tail_pad >> (i * 8)) & 0xFF));
        for (int i = 0; i < 4; ++i)
            buf.push_back(static_cast<uint8_t>((c->sp_logics.size() >> (i * 8)) & 0xFF));
        for (const auto& sl : c->sp_logics) {
            push(sl.first);
            push(sl.second);
        }
        for (int i = 0; i < 4; ++i)
            buf.push_back(static_cast<uint8_t>((c->methods.size() >> (i * 8)) & 0xFF));
        for (const auto& m : c->methods) {
            push(m.first);
            push(m.second);
        }
    }
    return class_crc32(buf.data(), buf.size());
}

std::string class_file_name(const ClassDesc& c) {
    std::string safe;
    for (char ch : c.name) {
        const unsigned char u = static_cast<unsigned char>(ch);
        const bool ok = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') ||
                        (u >= '0' && u <= '9') || u == '_' || u == '-' || u == '.';
        safe += ok ? ch : '_';
    }
    if (safe.empty()) safe = "class";
    return safe + ".cls";
}

} // namespace jms
