#pragma once
// ---------------------------------------------------------------------------
// LSP Layer: .jms source -> JLSF short file.
//
// Reuses the real front end (lex_jms / parse_jms / compile_jms) for diagnostics
// and authoritative declarations, then performs a linear token pass to record
// exact definition ranges, occurrences, scopes and semantic tokens.
// ---------------------------------------------------------------------------
#include "lsp/lsp_short.h"

#include <string>

namespace jms {
namespace lsp {

struct AnalyzeOptions {
    bool compile_diagnostics = true;  // run compile_jms for real E-code diagnostics
};

// Returns false only on an internal failure; front-end errors become
// diagnostics inside `out` (so the editor still gets a valid short file).
bool analyze_jms_source(const std::string& source,
                        const std::string& path,
                        ShortFile& out,
                        AnalyzeOptions opts = {},
                        std::string* error = nullptr);

// Convenience: read a .jms file and write a .jlsf file.
bool build_short_file(const std::string& source_path,
                      const std::string& out_path,
                      AnalyzeOptions opts = {},
                      std::string* error = nullptr);

} // namespace lsp
} // namespace jms
