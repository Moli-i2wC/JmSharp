#include "lsp/lsp_short.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace jms {
namespace lsp {
namespace {

constexpr char kMagic[4] = {'J', 'L', 'S', 'F'};
constexpr uint16_t kVersion = 1;
constexpr size_t kHeaderSize = 24;

inline void put_u16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}
inline void put_u32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i)
        b.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}
inline bool get_u16(const std::vector<uint8_t>& b, size_t& p, uint16_t& v) {
    if (p + 2 > b.size()) return false;
    v = static_cast<uint16_t>(b[p] | (uint16_t(b[p + 1]) << 8));
    p += 2;
    return true;
}
inline bool get_u32(const std::vector<uint8_t>& b, size_t& p, uint32_t& v) {
    if (p + 4 > b.size()) return false;
    v = static_cast<uint32_t>(b[p]) |
        (static_cast<uint32_t>(b[p + 1]) << 8) |
        (static_cast<uint32_t>(b[p + 2]) << 16) |
        (static_cast<uint32_t>(b[p + 3]) << 24);
    p += 4;
    return true;
}
inline bool get_bytes(const std::vector<uint8_t>& b, size_t& p, size_t n,
                      std::string& out) {
    if (p + n > b.size()) return false;
    out.assign(reinterpret_cast<const char*>(b.data() + p), n);
    p += n;
    return true;
}

std::string range_json(uint32_t line, uint32_t col,
                       uint32_t end_line, uint32_t end_col) {
    // LSP ranges are 0-based; JLSF positions are 1-based.
    std::ostringstream o;
    o << "{\"start\":{\"line\":" << (line ? line - 1 : 0)
      << ",\"character\":" << (col ? col - 1 : 0)
      << "},\"end\":{\"line\":" << (end_line ? end_line - 1 : 0)
      << ",\"character\":" << (end_col ? end_col - 1 : 0) << "}}";
    return o.str();
}

std::string location_json(const ShortFile& sf, uint32_t line, uint32_t col,
                          uint32_t end_line, uint32_t end_col) {
    return "{\"uri\":\"" + json_escape(sf.source_path) + "\",\"range\":" +
           range_json(line, col, end_line, end_col) + "}";
}

const Occurrence* find_occ(const ShortFile& sf, uint32_t line, uint32_t col) {
    const Occurrence* best = nullptr;
    for (const auto& o : sf.occurrences) {
        if (o.line != line || col < o.col || col >= o.end_col) continue;
        if (!best || o.kind == 1) best = &o;
        if (o.kind == 1) break;
    }
    return best;
}

} // namespace

uint32_t fnv1a(const std::string& s) {
    uint32_t h = 2166136261u;
    for (unsigned char c : s) {
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

uint32_t crc32(const uint8_t* p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int k = 0; k < 8; ++k)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[7];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    return out;
}

const char* sym_kind_name(SymKind k) {
    switch (k) {
        case SymKind::Function:   return "Function";
        case SymKind::Class:      return "Class";
        case SymKind::Field:      return "Field";
        case SymKind::Param:      return "Variable";
        case SymKind::Var:        return "Variable";
        case SymKind::ChangeRoot: return "Class";
        case SymKind::ChangeImpl: return "Function";
        case SymKind::Keyword:    return "Keyword";
        case SymKind::Builtin:    return "Function";
    }
    return "Variable";
}

const char* sem_token_name(uint8_t t) {
    switch (t) {
        case 1: return "keyword";
        case 2: return "number";
        case 3: return "string";
        case 4: return "function";
        case 5: return "type";
        case 6: return "variable";
        case 7: return "operator";
        case 8: return "annotation";
        case 9: return "comment";
    }
    return "variable";
}

uint16_t ShortFile::find(const std::string& s) const {
    for (size_t i = 0; i < strings.size(); ++i)
        if (strings[i] == s) return static_cast<uint16_t>(i);
    return 0xFFFF;
}

uint16_t ShortFile::intern(const std::string& s) {
    const uint16_t found = find(s);
    if (found != 0xFFFF) return found;
    if (strings.size() >= 0xFFFF) return 0xFFFF;
    strings.push_back(s);
    return static_cast<uint16_t>(strings.size() - 1);
}

void ShortFile::compute_record_count() {
    record_count = static_cast<uint32_t>(symbols.size() + diagnostics.size() +
                    occurrences.size() + scopes.size() + tokens.size());
}

std::vector<uint8_t> serialize_short(const ShortFile& sf) {
    ShortFile copy = sf;
    copy.compute_record_count();
    std::vector<uint8_t> body;
    const std::string path = sf.source_path.size() > 0xFFFF
                                 ? sf.source_path.substr(0, 0xFFFF)
                                 : sf.source_path;
    put_u16(body, static_cast<uint16_t>(path.size()));
    body.insert(body.end(), path.begin(), path.end());

    const uint16_t sc = static_cast<uint16_t>(
        std::min<size_t>(copy.strings.size(), 0xFFFF));
    put_u16(body, sc);
    for (uint16_t i = 0; i < sc; ++i) {
        const std::string& s = copy.strings[i];
        const std::string trunc = s.size() > 0xFFFF ? s.substr(0, 0xFFFF) : s;
        put_u16(body, static_cast<uint16_t>(trunc.size()));
        body.insert(body.end(), trunc.begin(), trunc.end());
    }

    const uint16_t nsym = static_cast<uint16_t>(
        std::min<size_t>(copy.symbols.size(), 0xFFFF));
    put_u16(body, nsym);
    for (uint16_t i = 0; i < nsym; ++i) {
        const auto& s = copy.symbols[i];
        body.push_back(static_cast<uint8_t>(s.kind));
        put_u16(body, s.name); put_u16(body, s.detail); put_u16(body, s.parent);
        put_u32(body, s.line); put_u32(body, s.col);
        put_u32(body, s.end_line); put_u32(body, s.end_col);
    }

    const uint16_t ndiag = static_cast<uint16_t>(
        std::min<size_t>(copy.diagnostics.size(), 0xFFFF));
    put_u16(body, ndiag);
    for (uint16_t i = 0; i < ndiag; ++i) {
        const auto& d = copy.diagnostics[i];
        body.push_back(d.severity);
        put_u16(body, d.code); put_u16(body, d.message);
        put_u32(body, d.line); put_u32(body, d.col); put_u32(body, d.end_col);
    }

    const uint16_t nocc = static_cast<uint16_t>(
        std::min<size_t>(copy.occurrences.size(), 0xFFFF));
    put_u16(body, nocc);
    for (uint16_t i = 0; i < nocc; ++i) {
        const auto& o = copy.occurrences[i];
        put_u16(body, o.name); put_u16(body, o.symbol);
        put_u32(body, o.line); put_u32(body, o.col); put_u32(body, o.end_col);
        body.push_back(o.kind);
    }

    const uint16_t nscope = static_cast<uint16_t>(
        std::min<size_t>(copy.scopes.size(), 0xFFFF));
    put_u16(body, nscope);
    for (uint16_t i = 0; i < nscope; ++i) {
        const auto& s = copy.scopes[i];
        put_u16(body, s.name);
        put_u32(body, s.start_line); put_u32(body, s.start_col);
        put_u32(body, s.end_line); put_u32(body, s.end_col);
    }

    const uint16_t ntok = static_cast<uint16_t>(
        std::min<size_t>(copy.tokens.size(), 0xFFFF));
    put_u16(body, ntok);
    for (uint16_t i = 0; i < ntok; ++i) {
        const auto& t = copy.tokens[i];
        put_u32(body, t.line_delta);
        put_u16(body, t.col); put_u16(body, t.length);
        body.push_back(t.type); body.push_back(t.mods);
    }

    std::vector<uint8_t> out;
    out.reserve(kHeaderSize + body.size());
    out.insert(out.end(), kMagic, kMagic + 4);
    put_u16(out, kVersion);
    put_u16(out, 0);
    put_u32(out, static_cast<uint32_t>(body.size()));
    put_u32(out, crc32(body.data(), body.size()));
    put_u32(out, copy.source_hash);
    put_u32(out, copy.record_count);
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

bool parse_short(const std::vector<uint8_t>& bytes, ShortFile& out,
                 std::string* error) {
    auto fail = [&](const char* msg) {
        if (error) *error = msg;
        return false;
    };
    if (bytes.size() < kHeaderSize) return fail("short file truncated header");
    if (std::memcmp(bytes.data(), kMagic, 4) != 0)
        return fail("bad JLSF magic");
    size_t p = 4;
    uint16_t ver = 0, flags = 0;
    uint32_t body_size = 0, want_crc = 0, src_hash = 0, recs = 0;
    if (!get_u16(bytes, p, ver) || !get_u16(bytes, p, flags) ||
        !get_u32(bytes, p, body_size) || !get_u32(bytes, p, want_crc) ||
        !get_u32(bytes, p, src_hash) || !get_u32(bytes, p, recs))
        return fail("bad JLSF header");
    if (ver != kVersion) return fail("unsupported JLSF version");
    if (flags != 0) return fail("unsupported JLSF flags");
    if (body_size != bytes.size() - kHeaderSize)
        return fail("JLSF body size mismatch");
    if (crc32(bytes.data() + kHeaderSize, body_size) != want_crc)
        return fail("JLSF CRC32 mismatch");

    ShortFile sf;
    sf.source_hash = src_hash;
    sf.record_count = recs;
    size_t bp = kHeaderSize;
    uint16_t path_len = 0;
    if (!get_u16(bytes, bp, path_len) ||
        !get_bytes(bytes, bp, path_len, sf.source_path))
        return fail("bad JLSF path");

    uint16_t sc = 0;
    if (!get_u16(bytes, bp, sc)) return fail("bad JLSF string table");
    sf.strings.reserve(sc);
    for (uint16_t i = 0; i < sc; ++i) {
        uint16_t len = 0;
        std::string s;
        if (!get_u16(bytes, bp, len) || !get_bytes(bytes, bp, len, s))
            return fail("bad JLSF string entry");
        sf.strings.push_back(std::move(s));
    }
    auto valid_str = [&](uint16_t idx) { return idx == 0xFFFF || idx < sf.strings.size(); };

    uint16_t nsym = 0;
    if (!get_u16(bytes, bp, nsym)) return fail("bad JLSF symbol section");
    sf.symbols.reserve(nsym);
    for (uint16_t i = 0; i < nsym; ++i) {
        Symbol s;
        if (bp >= bytes.size()) return fail("truncated symbol");
        s.kind = static_cast<SymKind>(bytes[bp++]);
        if (!get_u16(bytes, bp, s.name) || !get_u16(bytes, bp, s.detail) ||
            !get_u16(bytes, bp, s.parent) || !get_u32(bytes, bp, s.line) ||
            !get_u32(bytes, bp, s.col) || !get_u32(bytes, bp, s.end_line) ||
            !get_u32(bytes, bp, s.end_col))
            return fail("truncated symbol fields");
        if (!valid_str(s.name) || !valid_str(s.detail))
            return fail("invalid symbol string index");
        sf.symbols.push_back(s);
    }

    uint16_t ndiag = 0;
    if (!get_u16(bytes, bp, ndiag)) return fail("bad JLSF diagnostic section");
    sf.diagnostics.reserve(ndiag);
    for (uint16_t i = 0; i < ndiag; ++i) {
        Diagnostic d;
        if (bp >= bytes.size()) return fail("truncated diagnostic");
        d.severity = bytes[bp++];
        if (!get_u16(bytes, bp, d.code) || !get_u16(bytes, bp, d.message) ||
            !get_u32(bytes, bp, d.line) || !get_u32(bytes, bp, d.col) ||
            !get_u32(bytes, bp, d.end_col))
            return fail("truncated diagnostic fields");
        if (!valid_str(d.code) || !valid_str(d.message))
            return fail("invalid diagnostic string index");
        sf.diagnostics.push_back(d);
    }

    uint16_t nocc = 0;
    if (!get_u16(bytes, bp, nocc)) return fail("bad JLSF occurrence section");
    sf.occurrences.reserve(nocc);
    for (uint16_t i = 0; i < nocc; ++i) {
        Occurrence o;
        if (!get_u16(bytes, bp, o.name) || !get_u16(bytes, bp, o.symbol) ||
            !get_u32(bytes, bp, o.line) || !get_u32(bytes, bp, o.col) ||
            !get_u32(bytes, bp, o.end_col))
            return fail("truncated occurrence");
        if (bp >= bytes.size()) return fail("truncated occurrence kind");
        o.kind = bytes[bp++];
        if (!valid_str(o.name) || (o.symbol != 0xFFFF && o.symbol >= sf.symbols.size()))
            return fail("invalid occurrence index");
        sf.occurrences.push_back(o);
    }

    uint16_t nscope = 0;
    if (!get_u16(bytes, bp, nscope)) return fail("bad JLSF scope section");
    sf.scopes.reserve(nscope);
    for (uint16_t i = 0; i < nscope; ++i) {
        Scope s;
        if (!get_u16(bytes, bp, s.name) || !get_u32(bytes, bp, s.start_line) ||
            !get_u32(bytes, bp, s.start_col) || !get_u32(bytes, bp, s.end_line) ||
            !get_u32(bytes, bp, s.end_col))
            return fail("truncated scope");
        if (!valid_str(s.name)) return fail("invalid scope string index");
        sf.scopes.push_back(s);
    }

    uint16_t ntok = 0;
    if (!get_u16(bytes, bp, ntok)) return fail("bad JLSF token section");
    sf.tokens.reserve(ntok);
    for (uint16_t i = 0; i < ntok; ++i) {
        SemToken t;
        if (!get_u32(bytes, bp, t.line_delta) || !get_u16(bytes, bp, t.col) ||
            !get_u16(bytes, bp, t.length) || bp + 2 > bytes.size())
            return fail("truncated semantic token");
        t.type = bytes[bp++];
        t.mods = bytes[bp++];
        sf.tokens.push_back(t);
    }
    if (bp != bytes.size()) return fail("trailing bytes in JLSF body");

    out = std::move(sf);
    return true;
}

std::string query_short_json(const ShortFile& sf, const std::string& kind,
                             uint32_t line, uint32_t col) {
    if (kind == "diagnostics") {
        std::string o = "[";
        for (size_t i = 0; i < sf.diagnostics.size(); ++i) {
            const auto& d = sf.diagnostics[i];
            if (i) o += ",";
            o += "{\"code\":\"" + json_escape(sf.str(d.code)) +
                 "\",\"severity\":" + std::to_string(d.severity) +
                 ",\"message\":\"" + json_escape(sf.str(d.message)) +
                 "\",\"range\":" + range_json(d.line, d.col, d.line, d.end_col) + "}";
        }
        return o + "]";
    }
    if (kind == "documentSymbol") {
        std::string o = "[";
        bool first = true;
        for (size_t i = 0; i < sf.symbols.size(); ++i) {
            const auto& s = sf.symbols[i];
            const auto k = static_cast<uint8_t>(s.kind);
            if (k > 7) continue; // keywords / builtins are not document symbols
            if (!first) o += ",";
            first = false;
            o += "{\"name\":\"" + json_escape(sf.str(s.name)) +
                 "\",\"kind\":\"" + sym_kind_name(s.kind) +
                 "\",\"detail\":\"" + json_escape(sf.str(s.detail)) +
                 "\",\"range\":" + range_json(s.line, s.col, s.end_line, s.end_col) +
                 ",\"selectionRange\":" + range_json(s.line, s.col, s.line, s.end_col) + "}";
        }
        return o + "]";
    }
    if (kind == "semanticTokens") {
        // LSP semanticTokens/full uses a flat integer array:
        // [deltaLine, deltaStart, length, tokenType, tokenModifiers, ...]
        std::string o = "[";
        for (size_t i = 0; i < sf.tokens.size(); ++i) {
            const auto& t = sf.tokens[i];
            if (i) o += ",";
            o += std::to_string(t.line_delta) + "," +
                 std::to_string(t.col ? t.col - 1 : 0) + "," +
                 std::to_string(t.length) + "," +
                 std::to_string(t.type) + "," +
                 std::to_string(t.mods);
        }
        return o + "]";
    }
    if (kind == "completion") {
        std::string o = "[";
        bool first = true;
        std::unordered_set<std::string> seen;
        for (const auto& s : sf.symbols) {
            const std::string name = sf.str(s.name);
            if (name.empty() || !seen.insert(name).second) continue;
            if (!first) o += ",";
            first = false;
            o += "{\"label\":\"" + json_escape(name) +
                 "\",\"kind\":\"" + sym_kind_name(s.kind) +
                 "\",\"detail\":\"" + json_escape(sf.str(s.detail)) + "\"}";
        }
        return o + "]";
    }

    const Occurrence* occ = find_occ(sf, line, col);
    if (kind == "definition") {
        if (!occ || occ->symbol == 0xFFFF) return "[]";
        const auto& s = sf.symbols[occ->symbol];
        return "[" + location_json(sf, s.line, s.col, s.line, s.end_col) + "]";
    }
    if (kind == "references") {
        std::string o = "[";
        bool first = true;
        if (occ) {
            const uint16_t target = occ->symbol;
            const std::string name = sf.str(occ->name);
            for (const auto& c : sf.occurrences) {
                if (target != 0xFFFF ? c.symbol != target : c.name != occ->name)
                    continue;
                if (target == 0xFFFF && name.empty()) continue;
                if (!first) o += ",";
                first = false;
                o += location_json(sf, c.line, c.col, c.line, c.end_col);
            }
        }
        return o + "]";
    }
    if (kind == "hover") {
        if (!occ || occ->symbol == 0xFFFF) return "null";
        const auto& s = sf.symbols[occ->symbol];
        std::string detail = sf.str(s.detail);
        if (detail.empty()) detail = sf.str(s.name);
        return "{\"contents\":{\"kind\":\"markdown\",\"value\":\"```jms\\n" +
               json_escape(detail) + "\\n```\"}}";
    }
    return "null";
}

std::string short_file_stats_json(const ShortFile& sf, size_t byte_size) {
    std::ostringstream o;
    o << "{\"magic\":\"JLSF\",\"version\":1,\"bytes\":" << byte_size
      << ",\"source_hash\":\""
      << std::hex << sf.source_hash << std::dec << "\""
      << ",\"strings\":" << sf.strings.size()
      << ",\"symbols\":" << sf.symbols.size()
      << ",\"diagnostics\":" << sf.diagnostics.size()
      << ",\"occurrences\":" << sf.occurrences.size()
      << ",\"scopes\":" << sf.scopes.size()
      << ",\"tokens\":" << sf.tokens.size()
      << ",\"records\":" << sf.record_count << "}";
    return o.str();
}

} // namespace lsp
} // namespace jms
