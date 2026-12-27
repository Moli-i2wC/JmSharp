#pragma once
// ---------------------------------------------------------------------------
// LSP Layer -- JLSF v1 (JmSharp Language Short File)
//
// The compiler/runtime layers (jdk / jer) speak .jms -> .msrt. The LSP Layer
// is a separate, read-only analysis layer that turns a .jms source into a
// compact binary "short file" (.jlsf). The editor proxy listens on
// 127.0.0.1:26561 and answers standard LSP requests purely by querying that
// short file: no compiler invocation on completion/hover, no giant JSON index
// on disk. Transport is a local cross-platform named pipe (Pipe Layer / JMP1),
// never a TCP port; the user's Steam++ proxy listens on 127.0.0.1:50224.
//
// Layout (little-endian, frozen by magic + version + CRC32):
//
//   header (24 bytes)
//     0  char[4]  "JLSF"
//     4  u16      version (1)
//     6  u16      flags (0)
//     8  u32      body_size
//    12  u32      body_crc32   (IEEE CRC32 over the body)
//    16  u32      source_fnv1a (FNV-1a over the source text)
//    20  u32      record_count (symbols + diagnostics + occurrences + scopes + tokens)
//
//   body
//     u16 path_len;   path_len UTF-8 bytes (source path)
//     u16 str_count;  str_count * (u16 len + UTF-8 bytes)   interned string table
//     u16 sym_count;  symbols
//     u16 diag_count; diagnostics
//     u16 occ_count;  occurrences (definitions / references / calls)
//     u16 scope_count; scopes
//     u16 tok_count;  semantic tokens (delta encoded)
//
// Positions are 1-based (line, col); end_col is exclusive. All multi-byte
// integers are little-endian, matching .msrt.
// ---------------------------------------------------------------------------
#include <cstdint>
#include <string>
#include <vector>

namespace jms {
namespace lsp {

enum class SymKind : uint8_t {
    Function    = 1,
    Class       = 2,
    Field       = 3,
    Param       = 4,
    Var         = 5,
    ChangeRoot  = 6,
    ChangeImpl  = 7,
    Keyword     = 8,
    Builtin     = 9,
};

const char* sym_kind_name(SymKind k);
const char* sem_token_name(uint8_t type);

struct Symbol {
    SymKind  kind = SymKind::Var;
    uint16_t name = 0;      // index into strings
    uint16_t detail = 0;    // hover / signature text
    uint16_t parent = 0xFFFF; // enclosing symbol index, or 0xFFFF
    uint32_t line = 1, col = 1, end_line = 1, end_col = 1;
};

struct Diagnostic {
    uint8_t  severity = 1;  // 1 = error, 2 = warning, 3 = info
    uint16_t code = 0;      // string index ("E0103" etc.)
    uint16_t message = 0;
    uint32_t line = 1, col = 1, end_col = 2;
};

struct Occurrence {
    uint16_t name = 0;      // string index
    uint16_t symbol = 0xFFFF; // resolved symbol index, or 0xFFFF
    uint32_t line = 1, col = 1, end_col = 2;
    uint8_t  kind = 2;      // 1 = definition, 2 = reference, 3 = call
};

struct Scope {
    uint16_t name = 0;
    uint32_t start_line = 1, start_col = 1, end_line = 1, end_col = 1;
};

// Semantic token types: 1 keyword, 2 number, 3 string, 4 function, 5 type,
// 6 variable, 7 operator, 8 annotation (@ / $), 9 comment.
struct SemToken {
    uint32_t line_delta = 0;
    uint16_t col = 1, length = 1;
    uint8_t  type = 6, mods = 0;
};

struct ShortFile {
    std::string source_path;
    uint32_t source_hash = 0;
    uint32_t record_count = 0;
    std::vector<std::string> strings;
    std::vector<Symbol>      symbols;
    std::vector<Diagnostic>  diagnostics;
    std::vector<Occurrence>  occurrences;
    std::vector<Scope>       scopes;
    std::vector<SemToken>    tokens;

    // Intern a string and return its index. Returns 0xFFFF when the 16-bit
    // string table is full (callers must guard against overflow).
    uint16_t intern(const std::string& s);
    uint16_t find(const std::string& s) const;
    std::string str(uint16_t idx) const {
        return idx < strings.size() ? strings[idx] : std::string();
    }
    void compute_record_count();
};

uint32_t fnv1a(const std::string& s);
uint32_t crc32(const uint8_t* p, size_t n);
std::string json_escape(const std::string& s);

std::vector<uint8_t> serialize_short(const ShortFile& sf);
bool parse_short(const std::vector<uint8_t>& bytes, ShortFile& out,
                 std::string* error = nullptr);

// Query helpers (line/col are 1-based). Return LSP-shaped JSON strings so the
// CLI and the TCP proxy share one implementation.
std::string query_short_json(const ShortFile& sf, const std::string& kind,
                             uint32_t line = 1, uint32_t col = 1);
std::string short_file_stats_json(const ShortFile& sf, size_t byte_size);

} // namespace lsp
} // namespace jms
