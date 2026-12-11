#include "jer/filesys.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace fs = std::filesystem;

namespace jms {

void FileSystem::probe() {
    // Explicit override for tests and for hosts that know their disk is
    // virtual (JMS_FS=virtual|real). Unknown values are ignored.
    if (const char* forced = std::getenv("JMS_FS")) {
        const std::string v(forced);
        if (v == "virtual") { kind_ = VIRTUAL; return; }
        if (v == "real")    { probe_dir_.clear(); kind_ = REAL; return; }
    }
    std::error_code ec;
    // A virtual disk (or a host with no write permission) typically fails one
    // of these three steps; each failure demotes to the in-process backend.
    probe_dir_ = (fs::temp_directory_path(ec) / "jms_fs").string();
    if (ec) { ++probe_failures_; kind_ = VIRTUAL; return; }

    fs::create_directories(probe_dir_, ec);
    if (ec) { ++probe_failures_; kind_ = VIRTUAL; return; }

    const std::string p = (fs::path(probe_dir_) / "probe.txt").string();
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        if (!o) { ++probe_failures_; kind_ = VIRTUAL; return; }
        o << "jms";
        if (!o.good()) { ++probe_failures_; kind_ = VIRTUAL; return; }
    }
    {
        std::ifstream i(p, std::ios::binary);
        std::string got;
        if (!i || !std::getline(i, got) || got != "jms") {
            ++probe_failures_; kind_ = VIRTUAL; return;
        }
    }
    std::remove(p.c_str());
    if (ec) { ++probe_failures_; kind_ = VIRTUAL; return; }
    kind_ = REAL;
}

FileSystem::Kind FileSystem::kind() {
    std::lock_guard<std::mutex> g(mu_);
    if (kind_ == UNPROBED) probe();
    return kind_;
}

bool FileSystem::write(const std::string& path, const std::string& data) {
    std::lock_guard<std::mutex> g(mu_);
    if (kind_ == UNPROBED) probe();
    if (kind_ == VIRTUAL) { mem_[path] = data; return true; }
    std::ofstream o(path, std::ios::binary | std::ios::trunc);
    if (!o) return false;
    o.write(data.data(), static_cast<std::streamsize>(data.size()));
    return o.good();
}

bool FileSystem::read(const std::string& path, std::string& out) {
    std::lock_guard<std::mutex> g(mu_);
    if (kind_ == UNPROBED) probe();
    if (kind_ == VIRTUAL) {
        auto it = mem_.find(path);
        if (it == mem_.end()) return false;
        out = it->second;
        return true;
    }
    std::ifstream i(path, std::ios::binary);
    if (!i) return false;
    out.assign(std::istreambuf_iterator<char>(i), std::istreambuf_iterator<char>());
    return true;
}

bool FileSystem::exists(const std::string& path) {
    std::lock_guard<std::mutex> g(mu_);
    if (kind_ == UNPROBED) probe();
    if (kind_ == VIRTUAL) return mem_.count(path) != 0;
    std::error_code ec;
    return fs::exists(path, ec) && !ec;
}

bool FileSystem::remove(const std::string& path) {
    std::lock_guard<std::mutex> g(mu_);
    if (kind_ == UNPROBED) probe();
    if (kind_ == VIRTUAL) return mem_.erase(path) != 0;
    std::error_code ec;
    return fs::remove(path, ec) && !ec;
}

} // namespace jms
