#pragma once
// Minimal x86-64 disassembler for JER-emitted code.
//
// Scope is deliberately narrow: it decodes exactly what Translator emits, not
// the whole ISA. That is the point -- when a hand-written encoding is wrong,
// the only reliable way to find out is to look at the bytes. Reasoning about
// the encoder in the abstract already cost one failed attempt at the indirect
// jump (template 50183 vs native 53191, root cause never located).
//
// Anything outside the emitted set prints as `db 0xNN` so an unexpected byte
// is visible instead of silently desynchronising the walk.
#include <cstdint>
#include <string>
#include <vector>

namespace jms {

// Intel-syntax listing, one instruction per line:
//   "0012  4D 8B 75 00        mov r14, [r13+0]"
std::string disasm_x64(const std::vector<uint8_t>& code, size_t base = 0);

} // namespace jms
