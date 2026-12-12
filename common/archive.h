#pragma once
// Archive (.irp) support.
//
// A bundle is a directory: `<name>.ir` plus `classes/*.cls`. `.irp` is that
// directory as ONE zip file, so a program can be shipped as a single artifact
// without turning the IR back into a monolithic image.
//
// The compressor is the vendored i2wC library (third_party/i2wC), used through
// a deliberately tiny surface: write a list of named byte buffers, read them
// back. Nothing else about the archive format leaks into JMS.
#include <cstdint>
#include <string>
#include <vector>

namespace jms {

struct ArchiveEntry {
    std::string          name;   // path inside the archive, '/' separated
    std::vector<uint8_t> data;
};

// A zip whose entries are deflated at `level` (1..10, 6 is the default).
bool archive_write(const std::string& path, const std::vector<ArchiveEntry>& entries,
                   std::string* err = nullptr, int level = 6);

// Reads every entry into memory. The caller decides what to do with them; a
// `.irp` is small by design (IR + type descriptions, not data).
bool archive_read(const std::string& path, std::vector<ArchiveEntry>& out,
                  std::string* err = nullptr);
bool archive_read_mem(const uint8_t* data, size_t n,
                      std::vector<ArchiveEntry>& out, std::string* err = nullptr);

} // namespace jms
