#include "jdk/assembler.h"
#include "jdk/jms_lang.h"
#include "jdk/bundle.h"
#include "jer/disasm.h"
#include "jer/runtime.h"
#include "jer/backend_registry.h"
#include "lsp/lsp_layer.h"
#include "lsp/lsp_short.h"
#include "lsp/lsp_bridge.h"
#include "common/archive.h"
#include "common/classfile.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <thread>
#include <vector>
#include <deque>
#include <set>
#include <unordered_map>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>

using namespace jms;
namespace fs = std::filesystem;

// Remote CI selects the backend via JMS_PLATFORM without rewriting every
// test command. Use the CRT-safe form on MSVC to keep /W4 warning-free.
static std::string env_platform_name() {
#ifdef _MSC_VER
    char* buf = nullptr;
    size_t n = 0;
    if (_dupenv_s(&buf, &n, "JMS_PLATFORM") == 0 && buf) {
        std::string s(buf);
        std::free(buf);
        return s;
    }
    return std::string();
#else
    const char* p = std::getenv("JMS_PLATFORM");
    return p ? std::string(p) : std::string();
#endif
}

namespace {

std::string read_text(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (in) {
        return std::string((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    }
    // Fallback for hosts where iostreams cannot reach a file (virtual disks,
    // minimal C++ runtimes with a broken locale/iostream layer): plain C
    // stdio is the most portable reader available.
    if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
        std::string out;
        char buf[8192];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
            out.append(buf, n);
        bool bad = std::ferror(f) != 0;
        std::fclose(f);
        if (!bad) return out;
    }
    throw JmsError("cannot open: " + path);
}

int usage(bool ok) {
    std::ostream& os = ok ? std::cout : std::cerr;
    os << "JMS minimal runtime (interpreting execution framework)\n"
       << "usage:\n"
       << "  jms -build <in.jms|.msa> <out>          bundle: <out>/<name>.ir + classes/*.cls\n"
       << "                                          (an out ending in .msrt/.ir is one file)\n"
       << "  jms -run   <dir|.irp|.ir|.msrt> [...]   run a bundle, a packed bundle, or an image\n"
       << "  jms -pack  <folder> <out.irp> [--level=N]  zip a bundle (both paths required)\n"
       << "  jms build <input.jms|.msa> <out.msrt> compile .jms source or assemble .msa\n"
       << "  jms dump  <file.msrt>                  inspect a .msrt image\n"
       << "  jms build <input.jms> <out.msrt> [--features=list] [--no-gc ...]\n"
       << "  jms run   <file.msrt> [--trace] [--engine=auto|native|template]\n"
       << "            [--max-steps=N]\n"
       << "            [--platform=win64|sysv|arm64|riscv]\n"
       << "  jms native <file.msrt>                 show 3.7 tracks and code hashes\n"
       << "  jms stress <file.msrt> [--threads=N] [--iters=M]\n"
       << "                                         concurrent engines, one per thread\n"
       << "  jms bench <file.msrt> [--engine=native|template] [--iters=N] [--warmup=M]\n"
       << "            [--json]                     in-process timing (no startup cost)\n"
       << "  jms backends                           list ABI v1 JER backend plugins\n"
       << "  jms lsp-gen <in.jms> <out.jlsf> [--no-diag]\n"
       << "                                         LSP Layer: emit JLSF v1 short file\n"
       << "  jms lsp-query <in.jlsf> <kind> [line] [col]\n"
       << "                                         query definition/references/hover/\n"
       << "                                         completion/documentSymbol/diagnostics\n"
       << "  jms lsp-bridge [--pipe=jms-lsp] [--once]\n"
       << "                                         LSP JSON-RPC bridge over JMS Pipe Layer\n"
       << "  jms lsp-bridge --client [--pipe=jms-lsp]\n"
       << "                                         bridge stdio <-> named pipe (JMP1 frames)\n"
       << "  jms selftest                           built-in end-to-end smoke test\n";
    return ok ? 0 : 1;
}

// `all` / `none` set the baseline; `-name` subtracts and `+name` adds on top of
// a comma list. Anything unknown is an error, never a silent no-op: a typo like
// `--no-fss` must not leave the feature on.
static bool parse_feature_list(const std::string& spec, uint32_t& mask, bool* explicit_) {
    if (explicit_) *explicit_ = true;
    size_t i = 0;
    while (i <= spec.size()) {
        size_t comma = spec.find(',', i);
        std::string tok = spec.substr(i, comma == std::string::npos ? std::string::npos
                                                                   : comma - i);
        while (!tok.empty() && tok.front() == ' ') tok.erase(tok.begin());
        while (!tok.empty() && tok.back() == ' ') tok.pop_back();
        if (!tok.empty()) {
            if (tok == "all")       mask = FEAT_ALL;
            else if (tok == "none") mask = 0;
            else if (tok[0] == '-') {
                const uint32_t b = feature_bit(tok.substr(1));
                if (!b) return false;
                mask &= ~b;
            } else {
                const uint32_t b = feature_bit(tok[0] == '+' ? tok.substr(1) : tok);
                if (!b) return false;
                if (tok[0] == '+') mask |= b;
                else               mask = b;   // a bare name selects only itself
            }
        }
        if (comma == std::string::npos) break;
        i = comma + 1;
    }
    return true;
}

// A single-file target is an IR image; anything else is a bundle directory.
static bool is_single_file_target(const std::string& out) {
    const std::string ext = fs::path(out).extension().string();
    return ext == ".msrt" || ext == ".ir" || ext == ".mdll";
}

int cmd_build(int argc, char** argv) {
    if (argc < 3) return usage(false);
    // Stage 2: .jms goes through the real front end; .msa stays the low-level
    // IR assembly path. Both produce the identical .msrt v2 image.
    const std::string input = argv[2];
    const std::string ext = fs::path(input).extension().string();
    // `--lib` makes this image a MDLL: a library that must export something and
    // has no runnable entry.
    bool as_lib = false;
    std::string platform_name;
    uint32_t requires_jms = 0;
    std::string out;
    CompileOptions copts;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (i > 2 && !a.empty() && a[0] != '-' && out.empty()) {
            out = a;                      // the first bare word after the input
            continue;
        }
        if (a == "--lib") as_lib = true;
        else if (a.rfind("--platform=", 0) == 0) {
            platform_name = a.substr(11);
            if (!platform_name_known(platform_name)) {
                std::cerr << "unknown platform: " << platform_name
                          << " (win64, sysv, arm64, riscv)\n";
                return 1;
            }
        }
        else if (a.rfind("--requires-jms=", 0) == 0)
            requires_jms = static_cast<uint32_t>(std::stoul(a.substr(15)));
        else if (a.rfind("--features=", 0) == 0) {
            if (!parse_feature_list(a.substr(11), copts.features, &copts.features_explicit)) {
                std::cerr << "error: unknown --features list '" << a.substr(11)
                          << "' (use all, none, or gc,fs,...; '-name' subtracts)\n";
                return 1;
            }
        } else if (a.rfind("--no-", 0) == 0) {
            const uint32_t bit = feature_bit(a.substr(5));
            if (!bit) {
                std::cerr << "error: unknown feature '" << a.substr(5) << "'"
                             " (gc, try, cit, gen, fs, ffi)\n";
                return 1;
            }
            copts.features &= ~bit;
            copts.features_explicit = true;
        } else if (a.rfind("--", 0) == 0 && a != "--") {
            std::cerr << "error: unknown build option '" << a << "'\n";
            return 1;
        }
    }
    // Both paths are explicit, for the same reason `-pack` is: a build system
    // always knows where the artifact goes, and a guessed output location is a
    // failure it cannot recover from.
    if (out.empty()) {
        std::cerr << "error: -build needs two paths: "
                     "jms -build <input.jms|.msa> <out | out.msrt>\n";
        return 1;
    }
    JEnv env;
    std::string cls;
    Program p = (ext == ".jms")
                    ? compile_jms(read_text(input), input, &env, &cls, as_lib, &copts)
                    : assemble(read_text(input));
    {
        std::string verr;
        if (!validate_program(p, &verr)) {
            std::cerr << "error: " << verr << "\n";
            return 1;
        }
    }
    if (requires_jms) p.module.requires_jms = requires_jms;
    if (!platform_name.empty()) {
        const PlatformDesc pd = platform_by_name(platform_name);
        p.has_platform_fp = true;
        p.platform_fp = pd.platform_fp;
        p.module.platform = pd.name;
    }
    if (as_lib) {
        // The compiler already ran in library mode: no entry was required and
        // none was marked, so there is nothing to strip here.
        p.is_library = true;
        size_t exports = 0;
        for (const auto& g : p.sigs) if (g.flags & SigDecl::kExported) ++exports;
        if (exports == 0) {
            std::cerr << "error: a library must export at least one symbol\n";
            return 1;
        }
    }
    // Multi-file by default: one IR file plus one `.cls` per class. A
    // `.msrt`/`.ir` target keeps the single-file form (same bytes).
    const std::string base = fs::path(input).stem().string();
    std::string written;
    size_t class_files = 0;
    if (is_single_file_target(out)) {
        write_msrt(p, out);
        written = out;
    } else {
        BundleInfo bi = write_bundle(p, out, base);
        written = bi.ir_path;
        class_files = bi.class_paths.size();
    }
    size_t insts = 0;
    for (const auto& f : p.functions) insts += f.insts.size();

    std::cout << "wrote " << written << ": funcs=" << p.functions.size()
              << " insts=" << insts
              << " placeholders=" << p.placeholders.size()
              << " changes=" << p.changes.size()
              << " ffi_syms=" << p.ffi_syms.size()
              << " ffi_fields=" << p.ffi_fields.size()
              << " ffi_structs=" << p.ffi_structs.size()
              << " ffi_callbacks=" << p.ffi_callbacks.size()
              << " mono=" << p.template_instances.size()
              << " hooks=" << p.hooks.size()
              << " features=" << (feature_list(p.module.features).empty()
                                      ? "-" : feature_list(p.module.features))
              // `classes` = descriptions the program has; `class_files` = files
              // actually written (0 when the output is a single .msrt).
              << " classes=" << p.classes.size()
              << " class_files=" << class_files;
    if (!p.template_instances.empty()) {
        // The instantiations this module already carries. A linker can hand
        // these bodies over and monomorphise only the unseen bindings.
        std::cout << "\n  mono:";
        for (const auto& ti : p.template_instances)
            std::cout << " " << ti.name << "(" << ti.binding << ")";
        std::cout << "\n";
    }
    std::cout << "\n";
    if (!cls.empty() || env.explicit_spec)
        std::cout << "  class=" << (cls.empty() ? "-" : cls)
                  << " env=[io=" << (env.allow_io ? 1 : 0)
                  << ",enc=" << env.encoding
                  << ",conv=" << (env.converter.empty() ? "-" : env.converter)
                  << "]";
    std::cout << "\n";
    return 0;
}

// `jms link a.msrt b.msrt -o app.msrt`: concatenate modules, relocate function
// indices, and resolve every `$import` against the combined symbol table.
// Merge modules and write one image. Returns 0 on success; `err` explains a
// failure. `jms link` and the loader's auto-link both go through here.
int link_program(const std::vector<std::string>& inputs, Program* out_prog,
                 std::string* err) {
    std::vector<LoadedMsrt> mods;
    for (const auto& in : inputs) mods.push_back(load_msrt(in));

    Program merged;
    // Global symbol table: every exported name -> (module ordinal, new index).
    struct SymInfo { size_t module; uint32_t index; std::string sig; };
    std::unordered_map<std::string, SymInfo> symbols;

    auto sig_text = [](const SigDecl& g) {
        std::string t = type_code_name(g.ret);
        t += "(";
        for (size_t i = 0; i < g.params.size(); ++i) {
            if (i) t += ",";
            t += type_code_name(g.params[i]);
        }
        return t + ")";
    };
    std::vector<uint32_t> base(mods.size(), 0);

    uint32_t next = 0;
    for (size_t mi = 0; mi < mods.size(); ++mi) {
        base[mi] = next;
        for (const auto& g : mods[mi].sigs) {
            if (!(g.flags & SigDecl::kExported)) continue;
            if (g.flags & SigDecl::kHoles) continue;
            // An entry point is a program's start, not a library symbol: two
            // modules may both be self-running, and only the first is linked
            // in as the program.
            if (g.flags & SigDecl::kEntry) continue;
            auto ins = symbols.emplace(g.name,
                                       SymInfo{mi, next + g.index, sig_text(g)});
            if (!ins.second) {
                // Two modules exporting the same name is only acceptable when
                // they mean the same thing -- the usual case being both sides
                // $include-ing one shared .msh. Same signature: keep the first
                // (COMDAT-style folding). Different signature: real conflict.
                if (ins.first->second.sig != sig_text(g)) {
                    if (err) *err = "symbol '" + g.name + "' is defined twice "
                                    "(with different signatures: " +
                                    ins.first->second.sig + " vs " +
                                    sig_text(g) + ")";
                    return 1;
                }
            }
        }
        next += static_cast<uint32_t>(mods[mi].functions.size());
    }

    // Relocate: local CALLs shift by the module base, imported ones are still
    // virtual (>= kVirtualBase) and get resolved below.
    constexpr int64_t kVirtualBase = 0x1000000;
    for (size_t mi = 0; mi < mods.size(); ++mi) {
        const LoadedMsrt& m = mods[mi];
        std::unordered_map<int64_t, int64_t> resolve;   // virtual -> real
        for (const auto& im : m.imports) {
            auto it = symbols.find(im.name);
            if (it == symbols.end()) {
                if (err) *err = "unresolved symbol '" + im.name + "' needed by " +
                                (m.module.name.empty() ? inputs[mi] : m.module.name);
                return 1;
            }
            // The one static check a linker can make: the signature the caller
            // compiled against must be the one the library exports.
            if (!im.sig.empty() && im.sig != it->second.sig) {
                if (err) *err = "signature mismatch for '" + im.name + "': need " +
                                im.sig + ", found " + it->second.sig;
                return 1;
            }
            resolve[static_cast<int64_t>(im.virtual_index)] =
                static_cast<int64_t>(it->second.index);
        }
        // The data section is per-module and referenced by offset, so the
        // concatenated section needs every STR_LIT rebased.
        while (merged.data.size() % 8 != 0) merged.data.push_back(0);
        const size_t data_base = merged.data.size();
        merged.data.insert(merged.data.end(), m.data.begin(), m.data.end());

        for (const auto& lf : m.functions) {
            Function f;
            f.name = lf.name;
            f.insts = lf.insts;
            f.scopes = lf.scopes;
            f.reg_count = lf.reg_count;
            f.spill_count = lf.spill_count;
            for (auto& in : f.insts) {
                if (in.opcode == IR_STR_LIT) {
                    in.imm += static_cast<int64_t>(data_base);
                    continue;
                }
                if (in.opcode != IR_CALL && in.opcode != IR_DISPATCH) continue;
                if (in.imm >= kVirtualBase) {
                    auto r = resolve.find(in.imm);
                    if (r == resolve.end()) {
                        if (err) *err = "call to unresolved import in '" + f.name + "'";
                        return 1;
                    }
                    in.imm = r->second;
                } else if (in.imm >= 0) {
                    in.imm += base[mi];
                }
            }
            merged.functions.push_back(std::move(f));
        }
        for (const auto& g : m.sigs) {
            if (g.flags & SigDecl::kHoles) continue;      // holes are not linked
            SigDecl g2 = g;
            g2.index = base[mi] + g.index;
            if (g.flags & SigDecl::kEntry) g2.flags &= ~SigDecl::kEntry;
            merged.sigs.push_back(std::move(g2));
        }
        for (const auto& l : m.logic) merged.logic.push_back(l);
        for (const auto& h : m.hooks) merged.hooks.push_back(h);
        for (const auto& a : m.abis) merged.abis.push_back(a);
        for (const auto& c : m.changes) {
            ChangeSpec c2 = c;
            if (c2.owner_func < m.functions.size()) c2.owner_func += base[mi];
            if (c2.impl_func < m.functions.size())  c2.impl_func += base[mi];
            merged.changes.push_back(c2);
        }
        for (const auto& f : m.ffi_syms) merged.ffi_syms.push_back(f);
        for (const auto& f : m.ffi_fields) merged.ffi_fields.push_back(f);
        for (const auto& f : m.ffi_structs) merged.ffi_structs.push_back(f);
        for (const auto& f : m.ffi_callbacks) merged.ffi_callbacks.push_back(f);
    }

    // A linked program keeps the FIRST module's entry: that is the program; the
    // others are libraries it pulled in.
    merged.entry_index = base[0] + mods[0].header.entry_index;
    for (auto& g : merged.sigs)
        if (g.index == merged.entry_index) g.flags |= SigDecl::kEntry;
    merged.module.name = "linked";
    merged.module.requires_jms = MSRT_VERSION;
    for (const auto& m : mods)
        if (m.header.flags & FLAG_ENV_UTF8) merged.env_utf8 = true;
    if (!mods.empty() && mods[0].has_platform_fp) {
        merged.has_platform_fp = true;
        merged.platform_fp = mods[0].platform_fp;
    }

    *out_prog = std::move(merged);
    return 0;
}

int cmd_link(int argc, char** argv) {
    std::vector<std::string> inputs;
    std::string out;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "-o" && i + 1 < argc) out = argv[++i];
        else if (!a.empty() && a[0] == '-') {
            std::cerr << "unknown link option: " << a << "\n";
            return 1;
        } else inputs.push_back(a);
    }
    if (inputs.size() < 2 || out.empty()) {
        std::cerr << "usage: jms link <in.msrt>... -o <out.msrt>\n";
        return 1;
    }
    std::string err;
    Program linked;
    if (link_program(inputs, &linked, &err) != 0) {
        std::cerr << "link: " << err << "\n";
        return 1;
    }
    write_msrt(linked, out);
    std::cout << "linked " << inputs.size() << " module(s) -> " << out << "\n";
    return 0;
}

// `jms disasm <image> [func_index]` -- native listing.
//
// This exists because a hand-written encoder cannot be debugged by reasoning:
// the indirect-jump attempt produced wrong results and the cause was invisible.
// With a listing, an encoding error shows up as the wrong mnemonic instead of
// a wrong answer.
int cmd_disasm(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "usage: jms disasm <image> [func_index]\n";
        return 1;
    }
    JER jer;
    jer.init(argv[2]);
    const LoadedMsrt& m = jer.image();
    const bool all = (argc < 4);
    const uint32_t only = all ? 0 : static_cast<uint32_t>(std::stoul(argv[3]));
    for (uint32_t i = 0; i < m.functions.size(); ++i) {
        if (!all && i != only) continue;
        const std::vector<uint8_t> code = jer.native_code_of(i);
        std::cout << ";; function " << i << "  (" << m.functions[i].insts.size()
                  << " IR insts, " << code.size() << " bytes)\n";
        if (code.empty()) {
            std::cout << ";; not translated (outside the native subset)\n\n";
            continue;
        }
        std::cout << disasm_x64(code);
        std::cout << "\n";
    }
    return 0;
}

int cmd_dump(int argc, char** argv) {
    if (argc < 3) return usage(false);
    // A dump of a bundle also covers its class descriptions, since that is the
    // only place they live.
    const std::string target = argv[2];
    std::error_code ec;
    const bool is_dir = fs::is_directory(target, ec);
    if (is_dir || fs::path(target).extension() == ".irp") {
        std::vector<uint8_t> bytes;
        std::vector<ClassDesc> classes;
        std::string err;
        const bool ok = is_dir ? read_bundle_dir(target, bytes, classes, &err)
                               : [&] {
                                     std::vector<ArchiveEntry> entries;
                                     if (!archive_read(target, entries, &err)) return false;
                                     return read_bundle_entries(entries, bytes, classes, &err);
                                 }();
        if (!ok) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        LoadedMsrt m = load_msrt_bytes(std::move(bytes), target);
        m.classes = std::move(classes);
        std::cout << dump_msrt(m);
        return 0;
    }
    std::cout << dump_msrt(load_msrt(target));
    return 0;
}

// Minimal JSON string escaping for the bench reporter (paths on Windows carry
// backslashes, which would otherwise produce invalid JSON).
static std::string json_escape(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '\\' || c == '"') o += '\\';
        o += c;
    }
    return o;
}

// ---------------------------------------------------------------------------
// In-process benchmark. `run` starts a fresh process every time (~50 ms of
// load/startup that swamps small programs), so 11.4 comparisons need a loop
// that loads ONCE and re-executes the same image. This is that loop.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Multicore conformance: N threads, each with its OWN JER instance, run the
// same image concurrently. This is the guarantee that matters -- the register
// file, the frames and the pool all live per instance, and nothing in the
// runtime pins a thread or assumes a single core. Pinning is a measurement
// technique used by the benchmark script only; it is never part of the engine.
// ---------------------------------------------------------------------------
int cmd_stress(int argc, char** argv) {
    if (argc < 3) return usage(false);
    int threads = 4, iters = 20;
    for (int i = 3; i < argc; ++i) {
        const std::string a(argv[i]);
        if (a.rfind("--threads=", 0) == 0) threads = std::atoi(a.c_str() + 10);
        else if (a.rfind("--iters=", 0) == 0) iters = std::atoi(a.c_str() + 8);
    }
    if (threads < 1) threads = 1;
    if (iters < 1) iters = 1;

    // Reference value from the interpreter, single threaded.
    JER ref;
    ref.init(argv[2]);
    RunOptions topt;
    topt.engine = Engine::TEMPLATE;
    const int64_t expect = ref.execute(topt).value;

    std::atomic<int> failures{0};
    std::atomic<int> done{0};
    std::vector<std::thread> pool;
    pool.reserve(static_cast<size_t>(threads));
    for (int t = 0; t < threads; ++t) {
        pool.emplace_back([&, t]() {
            JER jer;                       // one engine per thread
            jer.init(argv[2]);
            RunOptions opt;                // AUTO: native where translatable
            for (int i = 0; i < iters; ++i) {
                const RunResult r = jer.execute(opt);
                if (r.value != expect) {
                    ++failures;
                    std::cerr << "thread " << t << " iter " << i
                              << ": " << r.value << " != " << expect << "\n";
                    break;
                }
            }
            ++done;
        });
    }
    for (auto& th : pool) th.join();
    std::cout << "threads=" << threads << " iters=" << iters
              << " expect=" << expect
              << " ok=" << (done.load() - failures.load()) << "/" << threads
              << " failures=" << failures.load() << "\n";
    return failures.load() == 0 ? 0 : 1;
}

int cmd_bench(int argc, char** argv) {
    if (argc < 3) return usage(false);
    RunOptions opt;
    std::string platform_name;
    int iters = 50, warmup = 5;
    bool json = false, phases = false;
    for (int i = 3; i < argc; ++i) {
        const std::string a(argv[i]);
        if (a == "--json") { json = true; continue; }
        if (a == "--phases") { phases = true; continue; }
        if (a.rfind("--iters=", 0) == 0) { iters = std::atoi(a.c_str() + 8); continue; }
        if (a.rfind("--warmup=", 0) == 0) { warmup = std::atoi(a.c_str() + 9); continue; }
        if (a.rfind("--platform=", 0) == 0) {
            platform_name = a.substr(11);
            if (!platform_name_known(platform_name)) {
                std::cerr << "unknown platform: " << platform_name
                          << " (win64, sysv, arm64, riscv)\n";
                return 1;
            }
            continue;
        }
        if (a.rfind("--max-steps=", 0) == 0) {
            const long long n = std::atoll(a.c_str() + 12);
            if (n <= 0) { std::cerr << "--max-steps must be > 0\n"; return 1; }
            opt.max_steps = static_cast<uint64_t>(n);
            continue;
        }
        if (a.rfind("--engine=", 0) == 0) {
            const std::string e = a.substr(9);
            if (e == "native")        opt.engine = Engine::NATIVE;
            else if (e == "template") opt.engine = Engine::TEMPLATE;
            else if (e == "auto")     opt.engine = Engine::AUTO;
            else { std::cerr << "unknown engine: " << e << "\n"; return 1; }
            continue;
        }
        std::cerr << "unknown bench option: " << a << "\n";
        return 1;
    }
    if (iters < 1) { std::cerr << "--iters must be >= 1\n"; return 1; }
    if (warmup < 0) warmup = 0;

    JER jer;
    jer.init(argv[2]);
    if (!platform_name.empty()) jer.set_platform(platform_by_name(platform_name));

    for (int i = 0; i < warmup; ++i) (void)jer.execute(opt);   // translate + warm caches

    std::vector<double> us;
    us.reserve(static_cast<size_t>(iters));
    int64_t value = 0;
    uint64_t steps = 0;
    std::string engine_used;
    const size_t pool_before = jer.pools().live_count();
    for (int i = 0; i < iters; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        const RunResult r = jer.execute(opt);
        const auto t1 = std::chrono::steady_clock::now();
        us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
        // Re-executing must be observationally identical; anything else means
        // runtime state leaked between iterations.
        if (i == 0) { value = r.value; steps = r.steps; engine_used = r.engine_used; }
        else if (r.value != value)
            throw JmsError("bench: iteration " + std::to_string(i) +
                           " returned " + std::to_string(r.value) +
                           ", expected " + std::to_string(value));
    }
    const size_t pool_after = jer.pools().live_count();

    std::vector<double> sorted = us;
    std::sort(sorted.begin(), sorted.end());
    auto pct = [&](double q) {
        size_t k = static_cast<size_t>(q * static_cast<double>(sorted.size() - 1));
        return sorted[k];
    };
    const double p50 = pct(0.50), p95 = pct(0.95);
    const double total_ms = [&] {
        double sum = 0; for (double v : us) sum += v; return sum / 1000.0;
    }();
    const double ns_per_step = steps ? (p50 * 1000.0 / static_cast<double>(steps)) : 0.0;

    if (json) {
        std::cout << "{\"image\":\"" << json_escape(argv[2])
                  << "\",\"engine\":\"" << json_escape(engine_used)
                  << "\",\"iters\":" << iters
                  << ",\"warmup\":" << warmup
                  << ",\"result\":" << value
                  << ",\"steps\":" << steps
                  << ",\"total_ms\":" << total_ms
                  << ",\"min_us\":" << sorted.front()
                  << ",\"p50_us\":" << p50
                  << ",\"p95_us\":" << p95
                  << ",\"ns_per_step\":" << ns_per_step
                  << ",\"pool_growth\":" << (pool_after - pool_before)
                  // Deterministic: emitted code size. Load-independent, so it
                  // is the metric an optimisation is judged by; p50 is only a
                  // sanity check on a quiet machine.
                  << ",\"code_bytes\":" << jer.native_code_bytes();
        if (phases) {
            // Per-iteration timings in execution order: index 0 is the FIRST
            // execute() of this JER (cold: translation + one-time service
            // setup), later indices are warm. Lets a harness measure cold
            // vs warm in a single process without stubbing anything.
            std::cout << ",\"phases_us\":[";
            for (size_t i = 0; i < us.size(); ++i) {
                if (i) std::cout << ',';
                std::cout << us[i];
            }
            std::cout << ']';
        }
        std::cout << "}\n";
        return 0;
    }
    std::cout << "image        " << argv[2] << "\n"
              << "engine       " << engine_used << "\n"
              << "result       " << value << "\n"
              << "iters        " << iters << " (warmup " << warmup << ")\n"
              << "steps/iter   " << steps << "\n"
              << "total        " << total_ms << " ms\n"
              << "min          " << sorted.front() << " us\n"
              << "p50          " << p50 << " us\n"
              << "p95          " << p95 << " us\n"
              << "ns/step      " << ns_per_step << "\n"
              << "pool growth  " << (pool_after - pool_before) << " blocks\n";
    return 0;
}

namespace {

// Autolink is on by default; JMS_NO_AUTOLINK=1 turns it off so a test can see
// the raw "unresolved import" behaviour of an image.
bool env_autolink() {
    const char* v = std::getenv("JMS_NO_AUTOLINK");
    return !(v && *v && *v != '0');
}

// Deletes a temp file when it goes out of scope, so a failed run does not leave
// autolink images behind.
struct TempImage {
    std::string path;
    ~TempImage() {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    }
};

// A program that `$import`s modules is linked in memory before it runs: the
// user does not have to call `jms link` first. Search order is the image's own
// directory, then the executable's, then <exe>/lib.
bool autolink(const std::string& in, std::vector<uint8_t>* out_image,
              std::string* err) {
    namespace fs = std::filesystem;
    LoadedMsrt probe;
    try {
        probe = load_msrt(in);
    } catch (const std::exception& e) {
        if (err) *err = e.what();
        return false;
    }
    if (probe.imports.empty() || probe.module.deps.empty()) return false;

    std::vector<fs::path> dirs;
    dirs.push_back(fs::path(in).parent_path());
    const fs::path exe = fs::absolute(fs::path("jms.exe")).parent_path();
    dirs.push_back(exe);
    dirs.push_back(exe / "lib");

    // Dependencies are transitive: a library may import another library. Walk
    // the graph breadth-first, keeping the program first (it owns the entry)
    // and using `seen` to break cycles.
    std::vector<std::string> inputs{in};
    std::set<std::string> seen{probe.module.name};
    std::deque<std::string> pending(probe.module.deps.begin(),
                                    probe.module.deps.end());
    while (!pending.empty()) {
        const std::string dep = pending.front();
        pending.pop_front();
        if (dep.empty() || !seen.insert(dep).second) continue;
        bool found = false;
        for (const auto& d : dirs) {
            for (const char* ext : {".mdll", ".msrt"}) {
                const fs::path cand = d / (dep + ext);
                std::error_code ec;
                if (fs::exists(cand, ec)) {
                    inputs.push_back(cand.string());
                    found = true;
                    break;
                }
            }
            if (found) break;
        }
        if (!found) {
            if (err) *err = "cannot find module '" + dep + "' (searched the "
                            "image directory, the executable directory and lib/)";
            return false;
        }
        // A library's own dependencies join the queue.
        try {
            const LoadedMsrt sub = load_msrt(inputs.back());
            for (const auto& d : sub.module.deps) pending.push_back(d);
        } catch (const std::exception& e) {
            if (err) *err = std::string("cannot read module '") + dep + "': " + e.what();
            return false;
        }
    }
    if (inputs.size() < 2) return false;

    Program linked;
    if (link_program(inputs, &linked, err) != 0) return false;
    *out_image = build_image(linked);
    return true;
}

} // namespace

// Loads any build target into a JER:
//   <dir>            bundle directory  (<dir>/<name>.ir + classes/*.cls)
//   <file>.irp       zipped bundle, read straight into memory
//   <file>.ir/.msrt  an IR image; sibling `classes/` are attached if present
// Returns false with `err` set when the target cannot be read.
static bool load_program(JER& jer, const std::string& target, std::string* err) {
    std::error_code ec;
    if (fs::is_directory(target, ec)) {
        std::vector<uint8_t> bytes;
        std::vector<ClassDesc> classes;
        if (!read_bundle_dir(target, bytes, classes, err)) return false;
        jer.init_from_bytes(std::move(bytes), target);
        if (!classes.empty()) jer.attach_classes(std::move(classes));
        return true;
    }
    if (fs::path(target).extension() == ".irp") {
        std::vector<ArchiveEntry> entries;
        if (!archive_read(target, entries, err)) return false;
        std::vector<uint8_t> bytes;
        std::vector<ClassDesc> classes;
        if (!read_bundle_entries(entries, bytes, classes, err)) return false;
        jer.init_from_bytes(std::move(bytes), target);
        if (!classes.empty()) jer.attach_classes(std::move(classes));
        return true;
    }
    jer.init(target);
    const fs::path cd = fs::path(target).parent_path() / "classes";
    if (fs::is_directory(cd, ec)) {
        std::vector<ClassDesc> classes;
        std::string e2;
        if (!read_classes_dir(cd.string(), classes, &e2)) {
            if (err) *err = e2;
            return false;
        }
        if (!classes.empty()) jer.attach_classes(std::move(classes));
    }
    return true;
}

// `-pack <folder> <outfile> [--level=N]`
//
// This command is PROGRAM-facing, not user-facing: a build system always knows
// both paths, so both are required. Guessing a default archive name would let a
// script silently write next to the sources, which is exactly the kind of
// surprise a build tool cannot recover from.
int cmd_pack(int argc, char** argv) {
    if (argc < 4) {
        std::cerr << "error: -pack needs two paths: jms -pack <folder> <out.irp>\n";
        return 1;
    }
    const std::string dir = argv[2];
    const std::string out = argv[3];
    int level = 6;
    for (int i = 4; i < argc; ++i) {
        const std::string a(argv[i]);
        if (a.rfind("--level=", 0) == 0) {
            level = std::atoi(a.c_str() + 8);
            if (level < 1 || level > 10) {
                std::cerr << "error: --level must be 1..10\n";
                return 1;
            }
        } else {
            std::cerr << "error: unknown pack option '" << a << "'\n";
            return 1;
        }
    }
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        std::cerr << "error: '" << dir << "' is not a directory (pack the folder "
                     "-build wrote)\n";
        return 1;
    }
    if (fs::is_directory(out, ec)) {
        std::cerr << "error: output '" << out << "' is a directory, not a file\n";
        return 1;
    }
    std::string err;
    std::vector<ArchiveEntry> entries = collect_bundle_entries(dir, &err);
    if (entries.empty()) {
        std::cerr << "error: " << (err.empty() ? "nothing to pack in " + dir : err)
                  << "\n";
        return 1;
    }
    // A folder without an `.ir` is not a bundle: `-run` could never open it, so
    // refuse here instead of shipping a package that fails at the other end.
    bool has_ir = false;
    for (const auto& e : entries)
        if (fs::path(e.name).extension() == ".ir") has_ir = true;
    // Packing into the folder being packed is a natural build-system move
    // (incremental output), so the output file itself must not become an entry
    // -- otherwise the next pack would carry the previous package inside it.
    // Compared by canonical path: `equivalent` needs both sides to exist and
    // fails on the first pack, when the archive does not exist yet.
    {
        std::error_code ec2;
        const std::string out_norm =
            fs::weakly_canonical(fs::path(out), ec2).generic_string();
        if (!ec2) {
            entries.erase(
                std::remove_if(entries.begin(), entries.end(),
                               [&](const ArchiveEntry& e) {
                                   std::error_code ec3;
                                   const std::string p = fs::weakly_canonical(
                                       fs::path(dir) / e.name, ec3).generic_string();
                                   return !ec3 && p == out_norm;
                               }),
                entries.end());
        }
    }
    if (!has_ir) {
        std::cerr << "error: '" << dir
                  << "' has no .ir file (not a bundle; see -build)\n";
        return 1;
    }
    const fs::path parent = fs::path(out).parent_path();
    if (!parent.empty()) {
        fs::create_directories(parent, ec);     // a build system may not have yet
        if (ec) {
            std::cerr << "error: cannot create '" << parent.string()
                      << "': " << ec.message() << "\n";
            return 1;
        }
    }
    if (!archive_write(out, entries, &err, level)) {
        std::cerr << "error: " << err << "\n";
        return 1;
    }
    size_t bytes = 0;                       // what actually went in
    for (const auto& e : entries) bytes += e.data.size();
    std::cout << "packed " << out << ": entries=" << entries.size()
              << " raw=" << bytes << " bytes\n";
    return 0;
}

int cmd_run(int argc, char** argv) {
    if (argc < 3) return usage(false);
    RunOptions opt;
    bool exit_with_result = false;
    std::vector<std::pair<std::string, int64_t>> defs_;
    std::string platform_name;
    for (int i = 3; i < argc; ++i) {
        const std::string a(argv[i]);
        if (a == "--trace") opt.trace = true;
        else if (a.rfind("--platform=", 0) == 0) {
            platform_name = a.substr(11);
            if (!platform_name_known(platform_name)) {
                std::cerr << "unknown platform: " << platform_name
                          << " (win64, sysv, arm64, riscv)\n";
                return 1;
            }
        }
        else if (a.rfind("--engine=", 0) == 0) {
            const std::string e = a.substr(9);
            if (e == "native")        opt.engine = Engine::NATIVE;
            else if (e == "template") opt.engine = Engine::TEMPLATE;
            else if (e == "auto")     opt.engine = Engine::AUTO;
            else { std::cerr << "unknown engine: " << e << "\n"; return 1; }
        }
        else if (a.rfind("--entry=", 0) == 0) opt.entry = a.substr(8);
        else if (a.rfind("--max-steps=", 0) == 0) {
            // The default budget exists to catch runaway loops, not to cap
            // honest work: a long batch job may legitimately need more.
            const long long n = std::atoll(a.c_str() + 12);
            if (n <= 0) { std::cerr << "--max-steps must be > 0\n"; return 1; }
            opt.max_steps = static_cast<uint64_t>(n);
        }
        else if (a == "--hooks") opt.show_hooks = true;
        else if (a.rfind("--define=", 0) == 0) {
            // `--define=___windows___=7`: pretend a runtime symbol has a value.
            const std::string kv = a.substr(9);
            const size_t eq = kv.find('=');
            if (eq == std::string::npos) {
                std::cerr << "bad --define: " << kv << "\n";
                return 1;
            }
            defs_.emplace_back(kv.substr(0, eq), std::stoll(kv.substr(eq + 1)));
        }
        else if (a == "--exit-with-result") exit_with_result = true;
        else if (a == "--") {
            // Everything after `--` is the program's argument vector.
            for (int k = i + 1; k < argc; ++k) opt.args.push_back(argv[k]);
            break;
        }
    }

    if (platform_name.empty()) {
        // Remote CI selects the backend without changing every test command.
        const std::string env_platform = env_platform_name();
        if (!env_platform.empty()) platform_name = env_platform;
    }
    const std::string image = argv[2];
    std::vector<uint8_t> linked_image;
    bool use_linked = false;
    const bool bundle_target = fs::is_directory(image) ||
                               fs::path(image).extension() == ".irp";
    if (env_autolink() && !bundle_target) {
        std::string err;
        if (autolink(image, &linked_image, &err)) use_linked = true;
        else if (!err.empty()) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
    }
    JER jer;
    // No temp file: the linked image lives in memory and is loaded from there.
    if (use_linked) {
        jer.init_from_bytes(std::move(linked_image), image);
    } else {
        std::string lerr;
        if (!load_program(jer, image, &lerr)) {
            std::cerr << "error: " << lerr << "\n";
            return 1;
        }
    }
    if (jer.is_library()) {
        // A .mdll is a library, not a program: it has no entry to run. Link it
        // into a program (`jms link`) instead.
        std::cerr << "error: " << image
                  << " is a library (MDLL); link it into a program with `jms link`\n";
        return 1;
    }
    if (!platform_name.empty()) jer.set_platform(platform_by_name(platform_name));
    for (const auto& d : defs_) jer.set_env(d.first, d.second);
    RunResult r = jer.execute(opt);
    if (opt.trace) std::cout << r.trace_log;
    if (opt.show_hooks)
        for (const auto& h : r.hooks) std::cout << "hook: " << h << "\n";
    std::cout << "result = " << r.value << "\n";
    std::cout << "steps = " << r.steps << "\n";
    std::cout << "engine = " << r.engine_used << "\n";
    if (r.native_hash)
        std::cout << "code_hash = 0x" << std::hex << r.native_hash << std::dec << "\n";
    // `--exit-with-result` turns main's value into the process exit code, so a
    // shell or the speed tool can read it without parsing stdout.
    if (exit_with_result)
        return static_cast<int>(r.value & 0xFF);
    return 0;
}

// Whitepaper 3.7 / INV-1: expose every function's execution track and the
// deterministic machine-code hash without executing anything. The same
// output from two different host compilers is the INV-1 conformance check.
int cmd_native(int argc, char** argv) {
    if (argc < 3) return usage(false);
    std::string platform_name;
    // `--entry-index=N` makes `native` emit the exact execution program:
    // only that function gets the C++ ABI prologue; inline CALL targets get
    // the callee prologue. Without it, legacy behavior (all entry prologues)
    // is kept for INV-1 hash comparison.
    int entry_index = -1;
    for (int a = 3; a < argc; ++a) {
        const std::string arg = argv[a];
        if (arg.rfind("--platform=", 0) == 0) {
            platform_name = arg.substr(11);
            if (!platform_name_known(platform_name)) {
                std::cerr << "unknown platform: " << platform_name
                          << " (win64, sysv, arm64, riscv)\n";
                return 1;
            }
        } else if (arg.rfind("--entry-index=", 0) == 0) {
            entry_index = std::atoi(arg.c_str() + 14);
        }
    }
    if (platform_name.empty()) {
        const std::string env_platform = env_platform_name();
        if (!env_platform.empty()) platform_name = env_platform;
    }
    JER jer;
    jer.init(argv[2]);
    if (!platform_name.empty()) jer.set_platform(platform_by_name(platform_name));
    const auto& prog = jer.program();
    size_t inline_calls = 0;
    for (uint32_t i = 0; i < prog.functions.size(); ++i) {
        NativeFunction* nf = jer.translate(i, entry_index < 0 ||
                                           static_cast<int>(i) == entry_index);
        const FunctionState& st = jer.states()[i];
        std::cout << "func[" << i << "] " << prog.functions[i].name
                  << "  track=" << (nf ? "TRANSLATED" : "UNRESOLVED")
                  << "  pending=" << st.pending_count;
        if (nf) {
            inline_calls += nf->call_patches.size();
            // JMS_DUMP_CODE=<index> emits the raw machine code as hex, so the
            // instruction stream can be checked with objdump:
            //   jms native x.msrt | tail -1 | sed 's/^code=//' | xxd -r -p > c.bin
            //   objdump -D -b binary -m i386:x86-64 c.bin
            if (const char* want = std::getenv("JMS_DUMP_CODE")) {
                if (static_cast<uint32_t>(std::atoi(want)) == i) {
                    static const char* hexd = "0123456789abcdef";
                    std::cout << "\ncode=";
                    for (uint8_t byte : nf->code) {
                        std::cout << hexd[byte >> 4] << hexd[byte & 0xF];
                    }
                    std::cout << "\n";
                }
            }
            std::cout << "  code_size=" << nf->code.size()
                      << "  code_hash=0x" << std::hex << nf->hash << std::dec
                      << "  calls=" << nf->call_patches.size();
        }
        std::cout << "\n";
    }
    std::cout << "platform=" << jer.platform().name
              << "  budget=" << static_cast<int>(jer.platform().slot_budget)
              << "  fp=" << fingerprint_hex(jer.platform())
              << "  translated=" << jer.translated_count()
              << "  unresolved=" << jer.unresolved_count()
              << "  static_thunks=" << jer.abi_registry().static_closure_count()
              << "  inline_calls=" << inline_calls << "\n";
    return 0;
}

int cmd_selftest() {
    // Whitepaper protocols that have no dedicated IR opcode are asserted at
    // the C++ level: 4.6 dispatch slots and 5.1 six-level pool.
    if (!backend_selftest_all()) {
        std::cerr << "selftest failed: JER backend plugin ABI/encoder check\n";
        return 1;
    }
    if (!spec_protocol_selftest()) {
        std::cerr << "selftest failed: 4.6 / 5.1 protocol check\n";
        return 1;
    }
    // The bridge is now libffi-driven: verify a real ffi_prep_cif + ffi_call
    // for both an integer and a floating-point signature before anything else.
    if (!FfiRuntime::libffi_selftest()) {
        std::cerr << "selftest failed: libffi call plan / ffi_call check\n";
        return 1;
    }

    const char* source = R"(
.func main
entry
  MOV_IMM r0, 10
  MOV_IMM r1, 32
  ADD r2, r0, r1
  RET r2
.end
)";

    fs::path tmp = fs::temp_directory_path() / "jms_selftest.msrt";
    Program p = assemble(source);
    write_msrt(p, tmp.string());

    JER jer;
    jer.init(tmp.string());
    RunResult r = jer.execute();
    if (r.value != 42) {
        std::cerr << "selftest failed: expected 42, got " << r.value << "\n";
        return 1;
    }

    // INV-2 guard: deliberately mutate the in-memory image and confirm the
    // runtime detects a write before it could affect execution. Restored
    // immediately, so the on-disk image is untouched.
    {
        const size_t off = jer.program().image_size - 1;
        const uint8_t last = debug_flip_image_byte(jer.program(), off);
        bool detected = false;
        try { jer.verify_image_immutable(); }
        catch (const JmsError&) { detected = true; }
        debug_restore_image_byte(jer.program(), off, last);
        if (!detected) {
            std::cerr << "selftest failed: INV-2 runtime guard did not fire\n";
            return 1;
        }
    }

    // The content hash must reject externally modified images.
    std::ifstream in(tmp.string(), std::ios::binary);
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
    in.close();
    if (bytes.size() < 50) { std::cerr << "selftest: image too small\n"; return 1; }
    bytes.back() ^= 0xFF;
    // Write the corrupted bytes to a SEPARATE file: the original is still
    // OS-mapped read-only by this JER instance, so overwriting it would be a
    // poor test (and may be blocked by the mapping).
    fs::path tmp_bad = fs::temp_directory_path() / "jms_selftest_bad.msrt";
    {
        std::ofstream out(tmp_bad.string(), std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    bool rejected = false;
    try { (void)load_msrt(tmp_bad.string()); }
    catch (const JmsError&) { rejected = true; }
    std::error_code ec;
    fs::remove(tmp_bad, ec);
    fs::remove(tmp, ec);

    if (!rejected) {
        std::cerr << "selftest failed: corrupted image was accepted\n";
        return 1;
    }
    std::cout << "selftest OK: 4.6 slots + 5.1 pool + INV-2 image guard + "
                 "JER backend ABI v1, libffi " << FfiRuntime::libffi_version()
              << " + assemble -> serialize -> load -> interpret\n";
    return 0;
}

// Frozen-ABI introspection: proves JER core and every backend plugin were
// compiled against the same ABI and IR protocol versions.
int cmd_backends() {
    const PlatformDesc host = current_platform();
    const JmsBackendVTable* active = backend_for_platform(host);
    std::cout << "ir_protocol=" << JMS_IR_PROTOCOL_VERSION
              << "  backend_abi=" << JMS_BACKEND_ABI_VERSION
              << "  ir_layout=" << std::hex << JMS_IR_LAYOUT_TAG << std::dec
              << "  image_layout=" << std::hex << JMS_IMAGE_LAYOUT_TAG << std::dec
              << "  ctx_layout=" << std::hex << JMS_CONTEXT_LAYOUT_TAG << std::dec
              << "  host=" << host.name
              << "  active=" << (active ? active->info()->platform_id : "none")
              << "  plugins=" << registered_backends().size() << "\n";
    for (const JmsBackendInfo* i : registered_backends()) {
        std::string fp;
        char buf[3];
        for (uint8_t b : i->platform_fp) {
            std::snprintf(buf, sizeof(buf), "%02X", b);
            fp += buf;
        }
        std::cout << "  " << i->platform_id << "  " << i->name
                  << "  abi=" << i->abi_version
                  << "  ir=" << i->ir_protocol_version
                  << "  rev=" << i->revision
                  << "  fp=" << fp
                  << "  flags=0x" << std::hex << i->flags << std::dec
                  << "  subset=\"" << i->subset_name << "\"\n";
    }
    return backend_selftest_all() ? 0 : 1;
}

// ---------------------------------------------------------------------------
// LSP Layer commands: generate / query JLSF short files, run the LSP proxy.
// ---------------------------------------------------------------------------
int cmd_lsp_gen(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "usage: jms lsp-gen <in.jms> [-o <out.jlsf>] [--no-diag]\n";
        return 1;
    }
    std::string in = argv[2], out;
    lsp::AnalyzeOptions opts;
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "-o" && i + 1 < argc) out = argv[++i];
        else if (a.rfind("--out=", 0) == 0) out = a.substr(6);
        else if (a == "--no-diag") opts.compile_diagnostics = false;
        else if (a.empty() || a[0] != '-') out = a;
        else {
            std::cerr << "unknown lsp-gen option: " << a << "\n";
            return 1;
        }
    }
    if (out.empty()) {
        const auto dot = in.rfind('.');
        out = (dot == std::string::npos ? in : in.substr(0, dot)) + ".jlsf";
    }
    const std::string source = read_text(in);
    lsp::ShortFile sf;
    std::string err;
    if (!lsp::analyze_jms_source(source, in, sf, opts, &err)) {
        std::cerr << "lsp-gen failed: " << err << "\n";
        return 1;
    }
    const auto bytes = lsp::serialize_short(sf);
    std::ofstream f(out, std::ios::binary);
    if (!f) {
        std::cerr << "cannot write: " << out << "\n";
        return 1;
    }
    f.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
    if (!f.good()) {
        std::cerr << "write failed: " << out << "\n";
        return 1;
    }
    std::cout << out << "  " << lsp::short_file_stats_json(sf, bytes.size()) << "\n";
    return 0;
}

int cmd_lsp_query(int argc, char** argv) {
    if (argc < 4) {
        std::cerr << "usage: jms lsp-query <in.jlsf> <kind> [line] [col]\n";
        return 1;
    }
    std::ifstream f(argv[2], std::ios::binary);
    if (!f) {
        std::cerr << "cannot open: " << argv[2] << "\n";
        return 1;
    }
    const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)),
                                     std::istreambuf_iterator<char>());
    lsp::ShortFile sf;
    std::string err;
    if (!lsp::parse_short(bytes, sf, &err)) {
        std::cerr << "lsp-query failed: " << err << "\n";
        return 1;
    }
    const uint32_t line = argc > 4 ? static_cast<uint32_t>(std::strtoul(argv[4], nullptr, 10)) : 1;
    const uint32_t col  = argc > 5 ? static_cast<uint32_t>(std::strtoul(argv[5], nullptr, 10)) : 1;
    std::cout << lsp::query_short_json(sf, argv[3], line, col) << "\n";
    return 0;
}

int cmd_lsp_bridge(int argc, char** argv) {
    lsp::BridgeConfig cfg;
    bool client = false;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a.rfind("--pipe=", 0) == 0) cfg.name = a.substr(7);
        else if (a.rfind("--name=", 0) == 0) cfg.name = a.substr(7);
        else if (a == "--client") client = true;
        else if (a == "--once") cfg.once = true;
        else if (a == "--no-diag") cfg.compile_diagnostics = false;
        else {
            std::cerr << "unknown lsp-bridge option: " << a << "\n";
            return 1;
        }
    }
    std::string err;
    const int rc = client ? lsp::run_lsp_pipe_client(cfg.name, &err)
                          : lsp::run_lsp_bridge(cfg, &err);
    if (rc != 0) {
        std::cerr << "lsp-bridge failed: " << err << "\n";
        return 1;
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc < 2) return usage(true);
        std::string cmd = argv[1];
        // The documented spelling is `-build` / `-run` / `-pack`; the bare word
        // form stays valid so existing scripts do not break.
        if (!cmd.empty() && cmd[0] == '-' && cmd.size() > 1) cmd.erase(cmd.begin());
        if (cmd == "build")    return cmd_build(argc, argv);
        if (cmd == "dump")     return cmd_dump(argc, argv);
        if (cmd == "disasm")   return cmd_disasm(argc, argv);
        if (cmd == "link")     return cmd_link(argc, argv);
        if (cmd == "run")      return cmd_run(argc, argv);
        if (cmd == "pack")     return cmd_pack(argc, argv);
        if (cmd == "native")   return cmd_native(argc, argv);
        if (cmd == "bench")    return cmd_bench(argc, argv);
        if (cmd == "stress")   return cmd_stress(argc, argv);
        if (cmd == "backends")  return cmd_backends();
        if (cmd == "lsp-gen")   return cmd_lsp_gen(argc, argv);
        if (cmd == "lsp-query") return cmd_lsp_query(argc, argv);
        if (cmd == "lsp-bridge" || cmd == "lsp-proxy")
            return cmd_lsp_bridge(argc, argv);
        if (cmd == "selftest")  return cmd_selftest();
        std::cerr << "unknown command: " << cmd << "\n";
        return usage(false);
    } catch (const std::exception& e) {
        // Front-end diagnostics already carry "file:line:col: error[EXXXX]:";
        // runtime/loader messages do not, so only those get the prefix.
        const std::string msg = e.what();
        const bool coded = msg.find(": error[") != std::string::npos;
        std::cerr << (coded ? "" : "error: ") << msg << "\n";
        return 1;
    }
}
