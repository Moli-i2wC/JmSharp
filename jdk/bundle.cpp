#include "jdk/bundle.h"

#include "common/classfile.h"
#include "jdk/jms_lang.h"

#include <algorithm>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

namespace jms {

namespace {

bool write_file(const fs::path& p, const std::vector<uint8_t>& bytes,
                std::string* err) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) {
        if (err) *err = "cannot open for writing: " + p.string();
        return false;
    }
    if (!bytes.empty())
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    if (!out) {
        if (err) *err = "write failed: " + p.string();
        return false;
    }
    return true;
}

bool read_file(const fs::path& p, std::vector<uint8_t>& out, std::string* err) {
    std::ifstream in(p, std::ios::binary);
    if (!in) {
        if (err) *err = "cannot open: " + p.string();
        return false;
    }
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

// Class files are matched by NAME, so the folder is self-describing: an engine
// that only knows "Point" can find classes/Point.cls without an index.
std::string entry_name_for(const ClassDesc& c) {
    return "classes/" + class_file_name(c);
}

} // namespace

std::string bundle_base_of(const std::string& path) {
    const fs::path p(path);
    std::error_code ec;
    if (fs::is_directory(p, ec)) {
        const std::string n = p.filename().string();
        return n.empty() ? "main" : n;
    }
    return p.stem().string();
}

BundleInfo write_bundle(const Program& p, const std::string& dir,
                        const std::string& base) {
    BundleInfo info;
    info.dir = dir;
    info.base = base.empty() ? "main" : base;

    std::error_code ec;
    fs::create_directories(fs::path(dir) / "classes", ec);
    if (ec) throw JmsError("cannot create bundle directory '" + dir + "': " + ec.message());

    info.ir_path = (fs::path(dir) / (info.base + ".ir")).string();
    std::string err;
    if (!write_file(info.ir_path, build_image(p), &err))
        throw JmsError(err);

    for (const auto& c : p.classes) {
        const fs::path cp = fs::path(dir) / entry_name_for(c);
        std::string e2;
        if (!write_file(cp, build_class_image(c), &e2))
            throw JmsError(e2);
        info.class_paths.push_back(cp.string());
    }
    return info;
}

bool read_bundle_dir(const std::string& dir, std::vector<uint8_t>& ir_bytes,
                     std::vector<ClassDesc>& classes, std::string* err) {
    std::error_code ec;
    const fs::path d(dir);
    if (!fs::is_directory(d, ec)) {
        if (err) *err = "not a bundle directory: " + dir;
        return false;
    }
    // Prefer `<dir>/<base>.ir`; otherwise take the single .ir the folder holds,
    // and refuse an ambiguous folder instead of guessing.
    const std::string base = bundle_base_of(dir);
    fs::path ir = d / (base + ".ir");
    if (!fs::exists(ir, ec)) {
        std::vector<fs::path> found;
        for (const auto& e : fs::directory_iterator(d, ec))
            if (e.is_regular_file() && e.path().extension() == ".ir")
                found.push_back(e.path());
        if (found.size() == 1) ir = found.front();
        else if (found.empty()) {
            if (err) *err = "no .ir file in " + dir;
            return false;
        } else {
            if (err) *err = "several .ir files in " + dir + " (name the module)";
            return false;
        }
    }
    if (!read_file(ir, ir_bytes, err)) return false;

    return read_classes_dir((d / "classes").string(), classes, err);
}

bool read_classes_dir(const std::string& dir, std::vector<ClassDesc>& classes,
                      std::string* err) {
    std::error_code ec;
    const fs::path cd(dir);
    if (!fs::is_directory(cd, ec)) return true;      // no descriptions: fine
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(cd, ec))
        if (e.is_regular_file() && e.path().extension() == ".cls")
            files.push_back(e.path());
    std::sort(files.begin(), files.end());
    for (const auto& f : files) {
        std::vector<uint8_t> bytes;
        if (!read_file(f, bytes, err)) return false;
        ClassDesc c;
        std::string why;
        if (!parse_class_image(bytes, c, &why)) {
            if (err) *err = f.string() + ": " + why;
            return false;
        }
        classes.push_back(std::move(c));
    }
    return true;
}

bool read_bundle_entries(const std::vector<ArchiveEntry>& entries,
                         std::vector<uint8_t>& ir_bytes,
                         std::vector<ClassDesc>& classes, std::string* err) {
    const ArchiveEntry* ir = nullptr;
    std::vector<const ArchiveEntry*> cls;
    for (const auto& e : entries) {
        const std::string ext = fs::path(e.name).extension().string();
        if (ext == ".ir") {
            if (ir) {
                if (err) *err = "several .ir entries in the archive: " + ir->name +
                                ", " + e.name;
                return false;
            }
            ir = &e;
        } else if (ext == ".cls") {
            cls.push_back(&e);
        }
    }
    if (!ir) {
        if (err) *err = "no .ir entry in the archive";
        return false;
    }
    ir_bytes = ir->data;
    std::sort(cls.begin(), cls.end(),
              [](const ArchiveEntry* a, const ArchiveEntry* b) { return a->name < b->name; });
    for (const ArchiveEntry* e : cls) {
        ClassDesc c;
        std::string why;
        if (!parse_class_image(e->data, c, &why)) {
            if (err) *err = e->name + ": " + why;
            return false;
        }
        classes.push_back(std::move(c));
    }
    return true;
}

std::vector<ArchiveEntry> collect_bundle_entries(const std::string& dir,
                                                 std::string* err) {
    std::vector<ArchiveEntry> out;
    std::error_code ec;
    const fs::path d(dir);
    if (!fs::is_directory(d, ec)) {
        if (err) *err = "not a bundle directory: " + dir;
        return out;
    }
    std::vector<fs::path> files;
    for (const auto& e : fs::recursive_directory_iterator(d, ec))
        if (e.is_regular_file()) files.push_back(e.path());
    std::sort(files.begin(), files.end());
    for (const auto& f : files) {
        ArchiveEntry ent;
        // '/' separated and relative to the bundle root: an archive must not
        // carry the absolute path it happened to be built from.
        ent.name = fs::relative(f, d).generic_string();
        if (!read_file(f, ent.data, err)) return {};
        out.push_back(std::move(ent));
    }
    return out;
}

} // namespace jms
