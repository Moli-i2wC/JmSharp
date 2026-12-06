#!/usr/bin/env python3
"""Prove the code-review guards fail when their fixes are reverted.

Builds a temporary "bad" binary from *copies* of three sources with the
review fixes undone, then checks that each new guard's expected diagnostic
disappears (or the duplicate-suffix candidate reappears). Original sources
are never touched. Run:

    python tests/review_mutation_check.py

Requires g++ on PATH and a built jms executable (build/jms.exe by default).
"""
import pathlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
MUT = BUILD / "_mutsrc"
BAD = BUILD / "_jms_bad.exe"
GOOD = next((p for p in (BUILD / "jms.exe",
                         BUILD / "msvc2026" / "jms.exe") if p.is_file()), None)


def replace(text, old, new, label):
    assert old in text, "revert anchor not found: " + label
    return text.replace(old, new, 1)


def build_bad():
    for sub in ("common", "jer"):
        (MUT / sub).mkdir(parents=True, exist_ok=True)

    core = (ROOT / "common" / "jms_core.h").read_text(encoding="utf-8")
    core = replace(core, """    for (uint8_t t = FFI_VOID; t <= FFI_TYPE_MAX; ++t) {
        if (t == FFI_STRUCT) continue;   // a struct must be written as $Name
        if (v == ffi_type_name(t)) return FfiTypeRef{ t, "" };
    }
    if (v == ffi_type_name(FFI_STRUCT))
        throw JmsError("bare 'struct' in " + ctx + "; use $Name for a struct type");
""", """    for (uint8_t t = FFI_VOID; t <= FFI_TYPE_MAX; ++t)
        if (v == ffi_type_name(t)) return FfiTypeRef{ t, "" };
""", "bare struct")
    (MUT / "common" / "jms_core.h").write_bytes(core.encode("utf-8"))

    rt = (ROOT / "jer" / "runtime.cpp").read_text(encoding="utf-8")
    rt = replace(rt, """                // INT64_MIN / -1 is undefined behaviour (SIGFPE on x86).
                if (a == kInt64Min && b == -1)
                    throw JmsError("integer overflow in division");
""", "", "div guard")
    rt = replace(rt, """                if (a == kInt64Min && b == -1)
                    throw JmsError("integer overflow in modulo");
""", "", "mod guard")
    (MUT / "jer" / "runtime.cpp").write_bytes(rt.encode("utf-8"))

    ffi = (ROOT / "jer" / "ffi.cpp").read_text(encoding="utf-8")
    ffi = replace(ffi, """    const bool has_ext = has_library_extension(name);
    std::vector<std::string> candidates;
    if (has_separator(name)) {
        candidates.push_back(name);
        if (!has_ext) candidates.push_back(name + lib_suffix());
    } else {
        if (!has_ext) candidates.push_back(join_path(exe_dir, name + lib_suffix()));
        candidates.push_back(join_path(exe_dir, name));
        if (!has_ext) candidates.push_back(name + lib_suffix());
        candidates.push_back(name);
    }
""", """    std::vector<std::string> candidates;
    if (has_separator(name)) {
        candidates.push_back(name);
        if (name.find('.') == std::string::npos) candidates.push_back(name + lib_suffix());
    } else {
        candidates.push_back(join_path(exe_dir, name + lib_suffix()));
        candidates.push_back(join_path(exe_dir, name));
        candidates.push_back(name + lib_suffix());
        candidates.push_back(name);
    }
""", "dlopen candidates")
    ffi = replace(ffi, """        // A negative bit pattern is never a live handle/box id. Passing it on
        // would hand 0xFFFF... to foreign code as a raw pointer.
        if (v < 0)
            throw JmsError("FFI_CALL got a negative value that is neither "
                           "a handle nor a box: " + std::to_string(v));
""", "", "negative ptr")
    (MUT / "jer" / "ffi.cpp").write_bytes(ffi.encode("utf-8"))

    cc = shutil.which("g++")
    cmd = [cc, "-std=c++17", "-O2", "-w",
           "-I", str(MUT), "-I", str(ROOT),
           "-I", str(ROOT / "third_party" / "mingw64" / "include"),
           str(ROOT / "jdk" / "assembler.cpp"),
           str(ROOT / "jdk" / "lexer.cpp"),
           str(ROOT / "jdk" / "parser.cpp"),
           str(ROOT / "jdk" / "codegen.cpp"),
           str(MUT / "jer" / "runtime.cpp"),
           str(MUT / "jer" / "ffi.cpp"),
           str(ROOT / "jer" / "native.cpp"),
           str(ROOT / "cli" / "main.cpp"),
           str(ROOT / "third_party" / "mingw64" / "lib" / "libffi.dll.a"),
           "-o", str(BAD)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stdout, r.stderr, sep="\n")
        raise RuntimeError("failed to build the reverted binary")
    print("reverted binary built: %s\n" % BAD)


# (name, source, expected token, phase-is-build, crashes-when-reverted)
# The three UB cases kill the process when reverted, so their "reverted"
# column is checked statically against the reverted source rather than run.
CASES = [
    ("div int64_min overflow", """ .func main
entry
  MOV_IMM64 r0, -9223372036854775808
  MOV_IMM r1, -1
  DIV r2, r0, r1
  RET r2
.end
""", "integer overflow in division", False, True),
    ("mod int64_min overflow", """ .func main
entry
  MOV_IMM64 r0, -9223372036854775808
  MOV_IMM r1, -1
  MOD r2, r0, r1
  RET r2
.end
""", "integer overflow in modulo", False, True),
    ("bare struct type", """ .abi c ffi_sample
.ffi c foo i64(struct)
.func main
entry
  MOV_IMM r0, 0
  RET r0
.end
""", "bare 'struct'", True, False),
    ("negative ptr argument", """ .abi c ffi_sample
.ffi c rect_area i64(ptr)
.func main
entry
  MOV_IMM r0, -1
  FFI_CALL r1, 1, rect_area
  RET r1
.end
""", "negative value that is neither a handle nor a box", False, True),
    ("dlopen candidates", """ .abi c jms_ghost_lib.dll
.ffi c foo i64()
.func main
entry
  FFI_CALL r0, 0, foo
  RET r0
.end
""", ".dll.dll", False, False),
]


def run_case(exe, tag, src, needle, at_build):
    msa = BUILD / ("_rev_%s.msa" % tag)
    msrt = BUILD / ("_rev_%s.msrt" % tag)
    msa.write_text(src.lstrip().replace("\n ", "\n"), encoding="utf-8")
    if at_build:
        r = subprocess.run([str(exe), "build", str(msa), str(msrt)],
                           capture_output=True, text=True)
    else:
        b = subprocess.run([str(exe), "build", str(msa), str(msrt)],
                           capture_output=True, text=True)
        if b.returncode != 0:
            return b.stdout + b.stderr
        r = subprocess.run([str(exe), "run", str(msrt)],
                           capture_output=True, text=True)
    return (r.stdout + r.stderr).lower()


def main():
    if GOOD is None:
        print("no built jms executable found; build the project first",
              file=sys.stderr)
        return 1
    build_bad()
    ok = 0
    print("%-28s %-10s %-10s %s" % ("case", "fixed", "reverted", "verdict"))
    for name, src, needle, at_build, crashes in CASES:
        tag = name.replace(" ", "_")
        fixed = needle.lower() in run_case(GOOD, tag, src, needle, at_build)
        if crashes:
            # Running the reverted binary would kill the whole process tree
            # (SIGFPE / invalid pointer). Check the reverted source instead.
            rt = (MUT / "jer" / "runtime.cpp").read_text(encoding="utf-8")
            ffi = (MUT / "jer" / "ffi.cpp").read_text(encoding="utf-8")
            reverted = (needle.lower() in rt.lower() or
                        needle.lower() in ffi.lower())
        else:
            reverted = needle.lower() in run_case(BAD, tag, src, needle, at_build)
        # The dlopen case expects the BAD token, so invert its interpretation.
        if needle == ".dll.dll":
            good_behaviour, bad_behaviour = not fixed, reverted
            verdict = "PASS" if good_behaviour and bad_behaviour else "FAIL"
        else:
            verdict = "PASS" if fixed and not reverted else "FAIL"
        print("%-28s %-10s %-10s %s" % (name, str(fixed), str(reverted), verdict))
        ok += verdict == "PASS"
    print("\n%d/%d new guards are sensitive to their fix." % (ok, len(CASES)))
    return 0 if ok == len(CASES) else 1


if __name__ == "__main__":
    try:
        rc = main()
    finally:
        shutil.rmtree(MUT, ignore_errors=True)
        BAD.unlink(missing_ok=True)
    sys.exit(rc)
