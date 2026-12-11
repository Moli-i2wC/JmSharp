#pragma once
// File layer for the runtime. Two backends, chosen ONCE at first use:
//
//   REAL    -- the host filesystem (std::filesystem / std::fstream).
//   VIRTUAL -- an in-process map, used when the disk is virtual (no driver),
//              when the host denies writes, or when anything in the probe
//              fails. Data is NOT persisted; it only lives as long as the
//              process, which is the honest behaviour for "there is no disk".
//
// Callers never choose: `FileSystem` probes once and then keeps answering.
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

namespace jms {

class FileSystem {
public:
    enum Kind : uint8_t { UNPROBED = 0, REAL = 1, VIRTUAL = 2 };

    Kind kind();                       // probes on first call
    bool write(const std::string& path, const std::string& data);
    bool read(const std::string& path, std::string& out);
    bool exists(const std::string& path);
    bool remove(const std::string& path);
    // Diagnostics: how many probe attempts failed before falling back.
    int  probe_failures() const { return probe_failures_; }

private:
    void probe();
    std::mutex   mu_;
    Kind         kind_ = UNPROBED;
    int          probe_failures_ = 0;
    std::unordered_map<std::string, std::string> mem_;   // VIRTUAL backend
    std::string  probe_dir_;            // REAL backend scratch directory
};

} // namespace jms
