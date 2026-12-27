#pragma once
#include "common/jms_core.h"

namespace jms {

// Parse the minimal IR assembly text into an in-memory Program.
// Throws JmsError on syntax / reference errors.
Program assemble(const std::string& source);
// E1: shared image invariant check for BOTH frontends (.msa assemble and
// .jms compile). Returns false with a diagnostic when the Program is invalid.
bool validate_program(const Program& p, std::string* err = nullptr);

// Serialize a Program into a .msrt v2 file (Appendix B layout).
void write_msrt(const Program& program, const std::string& path);
// Serialise into memory so the loader can run an image without touching the
// filesystem (used by the run-time autolinker).
std::vector<uint8_t> build_image(const Program& program);

} // namespace jms
