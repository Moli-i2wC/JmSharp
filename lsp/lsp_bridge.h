#pragma once
// ---------------------------------------------------------------------------
// LSP bridge over the JMS Pipe Layer (no TCP proxy).
//
// Editors talk standard LSP (Content-Length framed JSON-RPC) inside JMP1 pipe
// frames. The bridge turns each opened/changed document into a JLSF short file
// via the LSP Layer and answers requests purely from that short file. A custom
// method `jms/shortFile.binary` returns the raw JLSF short file itself as a
// pipe::kJlsf frame.
// ---------------------------------------------------------------------------
#include <cstdint>
#include <string>

namespace jms {
namespace lsp {

struct BridgeConfig {
    std::string name = "lsp";                // matches pipe::default_name()
    bool        once = false;                // exit after one client disconnects
    bool        compile_diagnostics = true;
};

// Serve LSP over a named pipe. Returns 0 on clean exit, 1 on error.
int run_lsp_bridge(const BridgeConfig& cfg = {}, std::string* error = nullptr);

// Bridge stdin/stdout <-> named pipe using JMP1 frames (tool / editor adapter).
int run_lsp_pipe_client(const std::string& name, std::string* error = nullptr);

} // namespace lsp
} // namespace jms
