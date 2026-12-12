#pragma once
// ---------------------------------------------------------------------------
// Diagnostics: position, error code, and a one-line source snippet.
//
// Every front-end error goes through diag_throw(), so the CLI always prints
//
//   <file>:<line>:<col>: error[E0103]: duplicate variable 'x' in this scope
//     int x = 1; int x = 2;
//                     ^
//
// The code catalogue lives here (ec::*) and is mirrored in docs/ERRORS.md;
// tests/check_error_codes.py keeps the two in sync.
// ---------------------------------------------------------------------------
#include "common/jms_core.h"

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace jms {

struct DiagPos {
    size_t line = 1;
    size_t col  = 1;
};

// Stable codes. Ranges: E00xx lexical/syntax, E01xx declarations and scopes,
// E02xx types and operators, E03xx calls and the C=8 budget, E04xx control
// flow, E05xx directives and dispatch, E06xx builtins, E07xx internal.
namespace ec {
inline constexpr const char* kLex      = "E0001";   // malformed literal / token
inline constexpr const char* kSyntax   = "E0002";   // parse error
inline constexpr const char* kDecl     = "E0101";   // duplicate / malformed declaration
inline constexpr const char* kEntry    = "E0102";   // missing or duplicate entry point
inline constexpr const char* kScope    = "E0103";   // duplicate name in one scope
inline constexpr const char* kUndecl   = "E0104";   // name not visible here
inline constexpr const char* kType     = "E0201";   // type mismatch
inline constexpr const char* kOper     = "E0202";   // operator not defined for operands
inline constexpr const char* kCall     = "E0301";   // unknown function
inline constexpr const char* kArgs     = "E0302";   // wrong argument count
inline constexpr const char* kBudget   = "E0303";   // C = 8 register budget
inline constexpr const char* kReturn   = "E0401";   // return rules / reachability
inline constexpr const char* kControl  = "E0402";   // break / continue outside loop
inline constexpr const char* kDir      = "E0501";   // # directive / FFI declaration
inline constexpr const char* kDispatch = "E0502";   // @root / @change dispatch
inline constexpr const char* kConvert  = "E0601";   // to_int / to_f64 / ...
inline constexpr const char* kBuiltin  = "E0602";   // alloc and other builtins
inline constexpr const char* kFeature  = "E0700";   // feature disabled in this build
inline constexpr const char* kInternal = "E0701";   // internal invariant
}  // namespace ec

// The source currently being compiled, so a diagnostic can show the line it
// refers to. Thread-local: concurrent compilations never share it.
struct DiagSource {
    std::string              file = "<source>";
    std::vector<std::string> lines;
};

inline DiagSource& diag_source() {
    static thread_local DiagSource s;
    return s;
}

inline std::vector<std::string> diag_split_lines(const std::string& text) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (true) {
        const size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) {
            out.push_back(text.substr(pos));
            break;
        }
        out.push_back(text.substr(pos, eol - pos));
        pos = eol + 1;
        if (pos == text.size()) { out.emplace_back(); break; }
    }
    return out;
}

inline void diag_set_source(std::string file, const std::string& text) {
    diag_source().file  = std::move(file);
    diag_source().lines = diag_split_lines(text);
}

// Format one diagnostic. The snippet expands tabs to 4 columns so the caret
// lines up with what the terminal shows.
inline std::string diag_format(DiagPos p, const char* code,
                               const std::string& msg) {
    std::string out = diag_source().file + ":" + std::to_string(p.line) + ":" +
                      std::to_string(p.col) + ": error[" + code + "]: " + msg;
    const auto& lines = diag_source().lines;
    if (p.line == 0 || p.line > lines.size()) return out;
    const std::string& raw = lines[p.line - 1];
    std::string show;
    size_t caret = 0;
    for (size_t i = 0; i < raw.size(); ++i) {
        const char c = raw[i];
        if (c == '\r') break;                       // CRLF source
        if (c == '\t') {
            show += "    ";
            if (i + 1 < p.col) caret += 4;
        } else {
            show += c;
            if (i + 1 < p.col) ++caret;
        }
    }
    out += "\n  " + show + "\n  " + std::string(caret, ' ') + "^";
    return out;
}

[[noreturn]] inline void diag_throw(DiagPos p, const char* code,
                                    const std::string& msg) {
    throw JmsError(diag_format(p, code, msg));
}

}  // namespace jms
