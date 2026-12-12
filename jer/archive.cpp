// Zip (.irp) support on top of the vendored i2wC library.
//
// This is the ONLY translation unit that sees i2wC: the header is large and
// pulls in its own std headers, so including it anywhere else would slow the
// build for no reason and leak its macros into the compiler.
#include "common/archive.h"

#include "i2wC.h"

#include <cstring>

namespace jms {

namespace {

constexpr iw_uint kFlagsDeflate = 6;      // miniz: level 6 = deflate

void set_err(std::string* err, const std::string& m) {
    if (err) *err = m;
}

} // namespace

bool archive_write(const std::string& path, const std::vector<ArchiveEntry>& entries,
                   std::string* err, int level) {
    iw_zip_archive z;
    std::memset(&z, 0, sizeof(z));
    if (!iw_zip_writer_init_file(&z, path.c_str(), 0)) {
        set_err(err, "cannot open for writing: " + path);
        return false;
    }
    const iw_uint lvl = static_cast<iw_uint>(level & 0x0F);
    for (const auto& e : entries) {
        // A zero-length file is legal (an empty class has no body), and
        // add_mem handles buf == nullptr only with size 0, so pass a real
        // pointer either way.
        static const uint8_t empty = 0;
        const void* p = e.data.empty() ? static_cast<const void*>(&empty)
                                      : static_cast<const void*>(e.data.data());
        if (!iw_zip_writer_add_mem(&z, e.name.c_str(), p, e.data.size(), lvl)) {
            set_err(err, "cannot add '" + e.name + "' to " + path);
            iw_zip_writer_end(&z);
            return false;
        }
    }
    if (!iw_zip_writer_finalize_archive(&z)) {
        set_err(err, "cannot finalize " + path + " (disk full?)");
        iw_zip_writer_end(&z);
        return false;
    }
    iw_zip_writer_end(&z);
    return true;
}

bool archive_read_mem(const uint8_t* data, size_t n,
                      std::vector<ArchiveEntry>& out, std::string* err) {
    iw_zip_archive z;
    std::memset(&z, 0, sizeof(z));
    if (!iw_zip_reader_init_mem(&z, data, n, 0)) {
        set_err(err, "not a readable archive (bad zip header)");
        return false;
    }
    const iw_uint count = iw_zip_reader_get_num_files(&z);
    if (count > 4096) {
        set_err(err, "implausible archive (too many entries)");
        iw_zip_reader_end(&z);
        return false;
    }
    for (iw_uint i = 0; i < count; ++i) {
        iw_zip_archive_file_stat st;
        if (!iw_zip_reader_file_stat(&z, i, &st)) {
            set_err(err, "cannot stat entry " + std::to_string(i));
            iw_zip_reader_end(&z);
            return false;
        }
        ArchiveEntry e;
        e.name = st.m_filename;
        if (st.m_uncomp_size > (64u << 20)) {
            set_err(err, "entry '" + e.name + "' is implausibly large");
            iw_zip_reader_end(&z);
            return false;
        }
        e.data.resize(static_cast<size_t>(st.m_uncomp_size));
        if (!e.data.empty() &&
            !iw_zip_reader_extract_to_mem(&z, i, e.data.data(), e.data.size(), 0)) {
            set_err(err, "cannot extract '" + e.name + "'");
            iw_zip_reader_end(&z);
            return false;
        }
        out.push_back(std::move(e));
    }
    iw_zip_reader_end(&z);
    return true;
}

bool archive_read(const std::string& path, std::vector<ArchiveEntry>& out,
                  std::string* err) {
    iw_zip_archive z;
    std::memset(&z, 0, sizeof(z));
    if (!iw_zip_reader_init_file(&z, path.c_str(), 0)) {
        set_err(err, "cannot open archive: " + path);
        return false;
    }
    const iw_uint count = iw_zip_reader_get_num_files(&z);
    if (count > 4096) {
        set_err(err, "implausible archive (too many entries)");
        iw_zip_reader_end(&z);
        return false;
    }
    for (iw_uint i = 0; i < count; ++i) {
        iw_zip_archive_file_stat st;
        if (!iw_zip_reader_file_stat(&z, i, &st)) {
            set_err(err, "cannot stat entry " + std::to_string(i));
            iw_zip_reader_end(&z);
            return false;
        }
        ArchiveEntry e;
        e.name = st.m_filename;
        if (st.m_uncomp_size > (64u << 20)) {
            set_err(err, "entry '" + e.name + "' is implausibly large");
            iw_zip_reader_end(&z);
            return false;
        }
        e.data.resize(static_cast<size_t>(st.m_uncomp_size));
        if (!e.data.empty() &&
            !iw_zip_reader_extract_to_mem(&z, i, e.data.data(), e.data.size(), 0)) {
            set_err(err, "cannot extract '" + e.name + "'");
            iw_zip_reader_end(&z);
            return false;
        }
        out.push_back(std::move(e));
    }
    iw_zip_reader_end(&z);
    return true;
}

} // namespace jms
