#pragma once
// Bundle layout (multi-file output).
//
//   <dir>/<base>.ir              the IR image (one file, self-sufficient)
//   <dir>/classes/<Name>.cls     one complete type description per class
//
// `.irp` is that directory zipped. See docs/BUNDLE.md and the `-build`,
// `-run`, `-pack` commands.
#include <cstdint>
#include <string>
#include <vector>

#include "common/archive.h"
#include "common/jms_core.h"

namespace jms {

struct BundleInfo {
    std::string              dir;          // folder that holds the bundle
    std::string              base;         // module name inside it
    std::string              ir_path;      // <dir>/<base>.ir
    std::vector<std::string> class_paths;  // <dir>/classes/*.cls
};

// Writes the IR image and every class description. `dir` is created if needed.
// The IR file's bytes are identical to what `build_image` produces, so a bundle
// and a single-file `.msrt` of the same module are the same program.
BundleInfo write_bundle(const Program& p, const std::string& dir,
                        const std::string& base);

// Reads a bundle directory: finds its `.ir` and parses `classes/*.cls`.
bool read_bundle_dir(const std::string& dir, std::vector<uint8_t>& ir_bytes,
                     std::vector<ClassDesc>& classes, std::string* err = nullptr);

// Parses every `*.cls` in a directory (used for a bundle AND for a bare .ir
// that happens to sit next to a classes/ folder).
bool read_classes_dir(const std::string& dir, std::vector<ClassDesc>& classes,
                      std::string* err = nullptr);

// Same, for the entries of a `.irp` (paths are '/'-separated, no leading dir).
bool read_bundle_entries(const std::vector<ArchiveEntry>& entries,
                         std::vector<uint8_t>& ir_bytes,
                         std::vector<ClassDesc>& classes, std::string* err = nullptr);

// Every file under `dir`, as archive entries with '/'-separated relative names.
std::vector<ArchiveEntry> collect_bundle_entries(const std::string& dir,
                                                 std::string* err = nullptr);

// "main" for "out/main.ir", "out" for the directory "out".
std::string bundle_base_of(const std::string& path);

} // namespace jms
