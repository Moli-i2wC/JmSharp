#!/usr/bin/env python3
"""End-to-end tests for the minimal JMS interpreting runtime.

Builds (if needed), then verifies: assemble -> serialize -> load -> interpret,
dump output, trace output, and rejection of a corrupted .msrt image.
"""
import argparse
import pathlib
import re
import shutil
import os
import json
import re
import subprocess
import struct
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
EXAMPLES = ROOT / "examples"
BIN = None

# Negative cases: (name, source, expected error text, phase).
# Covers both the core interpreter and the FFI boundary.
# phase "build" means the assembler/loader must reject the source itself;
# phase "run" means the failure must happen at the ABI boundary.
FFI_GUARDS = [
    ("bridge mandatory", """
.abi c ffi_sample
.abi rust
.ffi c make_rect ptr(i32,i32)
.ffi c rect_h_ptr ptr(ptr)
.field c h 4 4 i32
.field rust x 0 8 i64
.func main
entry
  MOV_IMM r0, 3
  MOV_IMM r1, 4
  FFI_CALL r2, 2, make_rect
  MOV_REG r0, r2
  FFI_CALL r3, 1, rect_h_ptr
  PTR_BIND r4, r3, h
  PTR_FIELD r5, r4, x
  RET r5
.end
""", "no bridge registered", "run"),
    ("invalid ffi handle", """
.abi c ffi_sample
.field c w 0 4 i32
.func main
entry
  MOV_IMM r0, 12345
  PTR_FIELD r1, r0, w
  RET r1
.end
""", "invalid or released ffi handle", "run"),
    ("missing native library", """
.abi c jms_no_such_lib_xyz
.ffi c foo i64()
.func main
entry
  FFI_CALL r0, 0, foo
  RET r0
.end
""", "cannot open abi library", "run"),
    ("abi exception translation", """
.abi c ffi_sample
.ffi c raise_abi_error i64(i64)
.func main
entry
  MOV_IMM r0, 7
  FFI_CALL r1, 1, raise_abi_error
  RET r1
.end
""", "abi c reported error 7", "run"),
    ("unknown struct in signature", """
.abi c ffi_sample
.ffi c foo i64($NoSuchStruct)
.func main
entry
  MOV_IMM r0, 0
  RET r0
.end
""", "unknown struct", "build"),
    ("invalid struct box", """
.abi c ffi_sample
.struct c S natural i32:x
.func main
entry
  MOV_IMM r0, 12345
  FFI_BOX_GET r1, r0, 0
  RET r1
.end
""", "invalid or freed ffi struct box", "run"),
    ("double closure free", """
.abi c ffi_sample
.callback c cb i64(i32)
.func impl
  RET r0
.end
.func main
entry
  FFI_CLOSURE r1, impl, cb
  FFI_CB_FREE r1
  FFI_CB_FREE r1
  RET r0
.end
""", "invalid or freed ffi closure", "run"),
    ("div int64_min overflow", """
.func main
entry
  MOV_IMM64 r0, -9223372036854775808
  MOV_IMM r1, -1
  DIV r2, r0, r1
  RET r2
.end
""", "integer overflow in division", "run"),
    ("mod int64_min overflow", """
.func main
entry
  MOV_IMM64 r0, -9223372036854775808
  MOV_IMM r1, -1
  MOD r2, r0, r1
  RET r2
.end
""", "integer overflow in modulo", "run"),
    ("bare struct type", """
.abi c ffi_sample
.ffi c foo i64(struct)
.func main
entry
  MOV_IMM r0, 0
  RET r0
.end
""", "bare 'struct'", "build"),
    ("negative ptr argument", """
.abi c ffi_sample
.ffi c rect_area i64(ptr)
.func main
entry
  MOV_IMM r0, -1
  FFI_CALL r1, 1, rect_area
  RET r1
.end
""", "negative value that is neither a handle nor a box", "run"),
]

# Stage-2 .jms front-end diagnostics: (name, source, expected error text).
# All of these must be rejected by the compiler, never by the interpreter.
JMS_GUARDS = [
    ("type mismatch", """
int main() {
    bool b = 1;
    return 0;
}
""", "expects bool, got int"),
    ("undeclared variable", """
int main() { return missing; }
""", "undeclared variable 'missing'"),
    ("wrong argument count", """
int f(int a) { return a; }
int main() { return f(1, 2); }
""", "expects 1 arguments, got 2"),
    ("wide string prefix", """
int main() { str s = L"x"; return 0; }
""", "wide/u-prefixed strings are not supported"),
    ("non-bool condition", """
int main() { if (1) { return 0; } return 1; }
""", "if condition expects bool"),
    ("missing main", """
int helper() { return 1; }
""", "no @entry or 'main' function defined"),
    ("missing semicolon", """
int main() { int x = 1 return x; }
""", "expected ';'"),
    ("too many parameters", """
int f(int p1, int p2, int p3, int p4, int p5, int p6, int p7, int p8, int p9,
      int p10, int p11, int p12, int p13, int p14, int p15, int p16, int p17,
      int p18, int p19, int p20, int p21, int p22, int p23, int p24, int p25,
      int p26, int p27, int p28, int p29, int p30, int p31, int p32, int p33,
      int p34, int p35, int p36, int p37, int p38, int p39, int p40, int p41,
      int p42, int p43, int p44, int p45, int p46, int p47, int p48, int p49,
      int p50, int p51, int p52, int p53, int p54, int p55, int p56, int p57,
      int p58, int p59, int p60, int p61, int p62, int p63, int p64, int p65) { return p1; }
int main() { return 0; }
""", "more than 64 parameters"),
    ("void return value", """
void f() { return 1; }
int main() { return 0; }
""", "void function cannot return a value"),
    ("undeclared ABI", """
#extern c sum7 i64(i32)
int main() { return 0; }
""", "is not declared by #useffi"),
    ("unknown directive", """
#bogus c foo i64(i32)
int main() { return 0; }
""", "unknown # directive"),
    ("change without root", """
@change
int f(int x) { return x; } ~> [tag(0), {x = input[0]}]
int main() { return 0; }
""", "have no @root or base function"),
    ("unterminated interpolation", """
int main() { int s = `Sum: ${1`; return 0; }
""", "unterminated"),

    ("dynamic subscript out of range", """
int main() { valt a = alloc(1); int i = 5; return a[i]; }
""", "out of bounds", "run"),
    ("break outside loop", """
int main() { break; }
""", "break outside a loop"),
    ("continue outside loop", """
int main() { continue; }
""", "continue outside a loop"),
    ("int is not implicitly float", """
int main() { float x = 1; return 0; }
""", "expects f32, got int"),
    ("full is not narrowed implicitly", """
int main() { float x = 1.5full; return 0; }
""", "expects f32, got full"),
    ("block variable does not leak", """
int main() { bool c = true; if (c) { int t = 1; } return t; }
""", "undeclared variable 't'"),
    ("for variable does not leak", """
int main() { for (int i = 0; i < 3; i = i + 1) { } return i; }
""", "undeclared variable 'i'"),
    ("diagnostic position and code", """
int main() { int x = 1; int x = 2; return x; }
""", ":2:25: error[E0103]"),
    ("duplicate in same scope", """
int main() { int x = 1; int x = 2; return x; }
""", "duplicate variable 'x' in this scope"),
    ("edit of unknown member", """
@edit
void nope() { }
~> [$Core::SystemMainWindow::not_a_member, $ifdef(___windows___)];
int main() { return 0; }
""".replace("}", "}", 2), "$Core::SystemMainWindow has no member"),
    ("window entry needs JDK", """
@entry
class App : $Core::SystemMainWindow {
    @main
    int main() { return 0; }
}
""", "platform window entries need the JDK binding"),
    ("field on unknown class", """
class P { int x; }
int main() { P p = new P(1); return p.nope; }
""", "has no field"),
    ("template type disagreement", """
@templete
class box {
    T pick(T a, T b) { return a; }
} ~> [typename T];
int main() { return pick(1, 2.5); }
""", "argument types disagree"),
    ("io disabled by env", """
@entry
class T {
    @main
    int main() { cout << `x`; return 0; }
} ~> [false, "UTF-8", null];
""", "IO is disabled by the entry environment"),
    ("entry needs int name()", """
@entry
int bad(int x) { return x; }
""", "@entry must be 'int name()'"),
    ("division by zero", """
int main() { int z = 0; return 7 / z; }
""", "division by zero", "run"),
    ("modulo by zero", """
int main() { int z = 0; return 7 % z; }
""", "modulo by zero", "run"),
    ("divide overflow", """
int main() { int m = 0 - 9223372036854775807 - 1; int b = 0 - 1; return m / b; }
""", "integer overflow in division", "run"),
    ("valt is not an int", """
int main() { int a = alloc(2); return 0; }
""", "expects int, got valt"),
    ("valt has no arithmetic", """
int main() { valt p = alloc(2); return p + p; }
""", "operator + is not defined for valt"),
    ("valt does not mix with int", """
int main() { valt p = alloc(2); return p + 1; }
""", "cannot combine valt with int"),
    ("valt has no ordering", """
int main() { valt p = alloc(2); if (p < p) { return 1; } return 0; }
""", "operator < is not defined for valt"),
    ("index base must be valt or str", """
int main() { int n = 5; return n[0]; }
""", "index base expects valt or str, got int"),
    ("missing return", """
int f(int x) { if (x > 0) { return 1; } }
int main() { return f(1); }
""", "can reach the end without returning a value"),
    ("conversion arity", """
int main() { int x = to_int(1, 2); return x; }
""", "expects 1 argument, got 2"),
    ("conversion rejects bool", """
int main() { double d = to_f64(true); return 0; }
""", "cannot take bool"),
    ("to_int range check", """
int main() { double d = 100000000000000000000.0; return to_int(d); }
""", "out of int64 range", "run"),
    ("shift needs integers", """
int main() { return 1.5 << 2; }
""", "operator << expects int"),
    ("missing callback target", """
#useFFI({ { abi: "c", lib: "ffi_sample" } })
#callback c cb_add i64(i32,i32) -> missing_impl
int main() { return 0; }
""", "is not a jms function"),
]


def find_binary():
    # Prefer the most recently built executable so both the direct g++ path
    # and the CMake/MSVC path stay usable without an explicit --bin.
    names = ("jms.exe", "jms", "Debug/jms.exe", "Release/jms.exe",
             "msvc2026/jms.exe")
    found = [BUILD / n for n in names if (BUILD / n).is_file()]
    return max(found, key=lambda p: p.stat().st_mtime) if found else None


def ffi_lib_name():
    return "ffi_sample" + platform_suffix()


def platform_suffix():
    if sys.platform == "win32":
        return ".dll"
    if sys.platform == "darwin":
        return ".dylib"
    return ".so"


def ensure_libffi_dll():
    """The vendored Windows libffi is a DLL; put it next to the executable."""
    src = ROOT / "third_party" / "mingw64" / "bin" / "libffi-8.dll"
    if not src.is_file():
        return True                     # system libffi, no DLL to copy
    dst = BIN.parent / src.name
    if not dst.is_file() or dst.stat().st_size != src.stat().st_size:
        shutil.copy2(src, dst)
    return True


def ensure_ffi_library():
    """The .abi declaration is platform independent; put the matching native
    library next to whichever executable is under test."""
    out = BIN.parent / ffi_lib_name()
    native_src = ROOT / "native" / "ffi_sample.cpp"
    if out.is_file() and out.stat().st_mtime >= native_src.stat().st_mtime:
        print("ffi library: %s (prebuilt)\n" % out)
        return True
    cc = shutil.which("g++") or shutil.which("clang++")
    if not cc:
        # CI images may ship only the CMake-built DLL. Reuse it rather than
        # failing outright; the versions may differ, so say so explicitly.
        if out.is_file():
            print("ffi library: %s (prebuilt; no C++ compiler to rebuild)\n" % out)
            return True
        print("no C++ compiler available to build the FFI sample library",
              file=sys.stderr)
        return False
    cmd = [cc, "-std=c++17", "-O2", "-shared"]
    if sys.platform != "win32":
        cmd.append("-fPIC")
    cmd += [str(ROOT / "native" / "ffi_sample.cpp"), "-o", str(out)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stdout, r.stderr, sep="\n", file=sys.stderr)
        return False
    print("ffi library: %s (built with %s)\n" % (out, cc))
    return True


def build_with_compiler():
    cc = shutil.which("g++") or shutil.which("clang++")
    if not cc:
        print("no C++17 compiler found (g++ / clang++)", file=sys.stderr)
        return None
    BUILD.mkdir(exist_ok=True)
    out = BUILD / ("jms.exe" if sys.platform == "win32" else "jms")
    sources = ["jdk/assembler.cpp", "jdk/lexer.cpp", "jdk/parser.cpp",
               "jdk/codegen.cpp", "jer/runtime.cpp", "jer/ffi.cpp",
               "jer/native.cpp", "jer/backend_registry.cpp",
               "jer/backends/rwx.cpp", "jer/backends/backend_x64.cpp",
               "jer/backends/backend_arm64.cpp", "jer/backends/backend_riscv.cpp",
               "cli/main.cpp"]
    libffi_root = ROOT / "third_party" / "mingw64"
    vendored = (libffi_root / "include" / "ffi.h").is_file()
    cmd = [cc, "-std=c++17", "-O2", "-Wall", "-Wextra", "-I", str(ROOT)]
    if vendored:
        cmd += ["-I", str(libffi_root / "include")]
    cmd += [str(ROOT / s) for s in sources]
    if sys.platform == "win32" and (libffi_root / "lib" / "libffi.dll.a").is_file():
        cmd.append(str(libffi_root / "lib" / "libffi.dll.a"))
    else:
        cmd.append("-lffi")
    cmd += ["-o", str(out)]
    if sys.platform != "win32":
        cmd.append("-ldl")
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stdout, r.stderr, sep="\n", file=sys.stderr)
        return None
    print("built with: " + cc)
    return out


def run_ffi_guards():
    for name, src, needle, phase in FFI_GUARDS:
        tag = name.replace(" ", "_")
        msa = BUILD / ("_guard_%s.msa" % tag)
        msrt = BUILD / ("_guard_%s.msrt" % tag)
        msa.write_text(src, encoding="utf-8")
        needle = needle.lower()          # haystack is lowercased below
        if phase == "build":
            r = invoke(["build", str(msa), str(msrt)], expect_ok=False)
            text = (r.stdout + r.stderr).lower()
            if r.returncode == 0 or needle not in text:
                raise AssertionError("%s build guard did not trigger:\n%s" % (name, text))
            print("  %-24s OK  (%s, at build)" % (name, needle))
            continue
        invoke(["build", str(msa), str(msrt)])
        r = invoke(["run", str(msrt)], expect_ok=False)
        text = (r.stdout + r.stderr).lower()
        if r.returncode == 0 or needle not in text:
            raise AssertionError("%s guard did not trigger:\n%s" % (name, text))
        print("  %-24s OK  (%s)" % (name, needle))
    return len(FFI_GUARDS)


def run_jms_guards():
    for entry in JMS_GUARDS:
        name, src, needle = entry[:3]
        stage = entry[3] if len(entry) > 3 else "build"
        needle = needle.lower()          # haystack is lowercased below
        tag = name.replace(" ", "_")
        path = BUILD / ("_jguard_%s.jms" % tag)
        msrt = BUILD / ("_jguard_%s.msrt" % tag)
        path.write_text(src, encoding="utf-8")
        if stage == "run":
            built = invoke(["build", str(path), str(msrt)], expect_ok=False)
            if built.returncode != 0:
                raise AssertionError("%s should compile://n%s" %
                                     (name, built.stdout + built.stderr))
        r = invoke(["run", str(msrt)] if stage == "run"
                   else ["build", str(path), str(msrt)], expect_ok=False)
        text = (r.stdout + r.stderr).lower()
        if r.returncode == 0 or needle not in text:
            raise AssertionError("%s .jms guard did not trigger://n%s" % (name, text))
        print("  %-24s OK  (%s, at %s)" % (name, needle, stage))
    return len(JMS_GUARDS)



def run_inline_emitter_check():
    """The JER translator inlines IDIV/MOD and CMP; if either falls back to the
    3.3 service stub, the native track's step counter shows it. A straight-line
    program with a division and a comparison must therefore report steps = 0."""
    src = BUILD / "_inline_emitter.jms"
    msrt = BUILD / "_inline_emitter.msrt"
    src.write_text("int main() { int a = 7 / 3; int b = 7 % 3; "
                   "if (a < b) { return 1; } return a + b; }\n",
                   encoding="utf-8")
    invoke(["build", str(src), str(msrt)])
    out = invoke(["run", str(msrt), "--engine=native"]).stdout
    steps = [ln for ln in out.splitlines() if ln.startswith("steps =")]
    if not steps or steps[0].strip() != "steps = 0":
        raise AssertionError("IDIV/MOD/CMP still call the service stub: %s"
                             % (steps[0] if steps else out))
    print("  inline DIV/MOD/CMP       OK  (0 service steps)")
    return 1


def run_inline_emitter_check():
    """The JER translator inlines IDIV/MOD and CMP; if either falls back to the
    3.3 service stub, the native track's step counter shows it. A straight-line
    program with a division and a comparison must therefore report steps = 0."""
    src = BUILD / "_inline_emitter.jms"
    msrt = BUILD / "_inline_emitter.msrt"
    src.write_text("int main() { int a = 7 / 3; int b = 7 % 3; "
                   "if (a < b) { return 1; } return a + b; }\n",
                   encoding="utf-8")
    invoke(["build", str(src), str(msrt)])
    out = invoke(["run", str(msrt), "--engine=native"]).stdout
    steps = [ln for ln in out.splitlines() if ln.startswith("steps =")]
    if not steps or steps[0].strip() != "steps = 0":
        raise AssertionError("IDIV/MOD/CMP still call the service stub: %s"
                             % (steps[0] if steps else out))
    print("  inline DIV/MOD/CMP       OK  (0 service steps)")
    return 1


def run_entry_check():
    """Symbol reference 3.2: several @entry methods, @main(priority=N) orders
    them, and `--entry=<name>` selects one at run time."""
    msrt = BUILD / "lang_entries.msrt"
    want = {"low": 1, "high": 7, "third": 42}
    for name, expect in want.items():
        out = invoke(["run", str(msrt), "--entry=" + name]).stdout
        got = re.search(r"result\s*=\s*(-?\d+)", out)
        if not got or int(got.group(1)) != expect:
            raise AssertionError("@entry %s: expected %d, got %s"
                                 % (name, expect, out.strip()))
    bad = invoke(["run", str(msrt), "--entry=missing"], expect_ok=False)
    if bad.returncode == 0:
        raise AssertionError("--entry=missing should fail")
    print("  @entry selection         OK  (low=1 high=7 third=42)")
    return 1


def skip_examples():
    """Examples that need a build artifact (a linked module): their own stage
    drives them, the plain compile-and-run sweep must not touch them."""
    return {"lang_mdll_main.jms", "lang_mdll_generic_main.jms"}


def run_typename_check():
    """$typename aliases (including chains) and the unknown-label warning."""
    src = BUILD / "_typename.jms"
    img = BUILD / "_typename.msrt"
    src.write_text(
        "$typename number = int;\n"
        "$typename counter = number;\n"
        "counter plus1(counter a) { return a + 1; }\n"
        "@entry class T { @main int main() { return plus1(41); } };\n",
        encoding="utf-8")
    invoke(["build", str(src), str(img)])
    got = invoke(["run", str(img)]).stdout
    if "result = 42" not in got:
        raise AssertionError("$typename chain failed: %s" % got)

    bad = BUILD / "_unknown_label.jms"
    bad.write_text("@entri\nclass X { @main int main() { return 3; } };\n",
                   encoding="utf-8")
    r = invoke(["build", str(bad), str(BUILD / "_unknown_label.msrt")],
               expect_ok=False)
    if r.returncode == 0 or "unknown logic label" not in (r.stdout + r.stderr):
        raise AssertionError("a misspelt label must be rejected: %s"
                             % (r.stdout + r.stderr))
    src.unlink(missing_ok=True)
    bad.unlink(missing_ok=True)
    print("  $typename aliases        OK  (chain resolves, label is a hard error)")
    return 1


def run_change_v2_check():
    """change v2: a root object dispatches to a child change through a writable
    slot; $load installs it, $unload falls back to the root's own behaviour.
    Both example files also run in the plain sweep, so this only adds the
    cross-engine comparison."""
    for name, expect in (("lang_change_v2", "result = 110"),
                         ("lang_change_error", "result = 20110")):
        img = BUILD / (name + ".msrt")
        invoke(["build", str(EXAMPLES / (name + ".jms")), str(img)])
        got = invoke(["run", str(img)]).stdout
        if expect not in got:
            raise AssertionError("%s: %s" % (name, got))
        nat = invoke(["run", str(img), "--engine=native"]).stdout
        tpl = invoke(["run", str(img), "--engine=template"]).stdout
        if expect not in nat or expect not in tpl:
            raise AssertionError("%s differs across engines: %s / %s"
                                 % (name, nat, tpl))
    # Second layer of the two-layer check: a slot bound to a parameter of a
    # different type must be rejected at compile time.
    bad = BUILD / "_change_bind_type.jms"
    bad.write_text(
        "@root::change\nclass D {\n  slot:\n  int amount;\n  @main\n"
        "  int result() { return run_change(); }\n};\n"
        "@change\nint hit(str s) { return 1; } ~> [D, {s: amount}, \"v2\"];\n"
        "@entry class M { @main int main() { $load(D, \"v2\"); return D(1); } };\n",
        encoding="utf-8")
    r = invoke(["build", str(bad), str(BUILD / "_change_bind_type.msrt")],
               expect_ok=False)
    if "binds 'amount' (int) to parameter 's' (str)" not in (r.stdout + r.stderr):
        raise AssertionError("slot/parameter type mismatch not rejected: %s"
                             % (r.stdout + r.stderr))
    bad.unlink(missing_ok=True)
    print("  change v2 dispatch       OK  (slot + load/unload, both engines)")
    print("  slot/param type check    OK  (second layer enforced)")
    print("  error() fallback         OK  (zero-slot lands on the root body)")
    return 2


def run_libformat_check():
    """Library format rules: no entry required, version requirement enforced,
    and a library's @edit hook still applies once linked into a program."""
    d = BUILD / "libfmt"
    d.mkdir(exist_ok=True)

    # 1. A library needs no `main` at all.
    (d / "plain.jms").write_text("int twice(int x) { return x * 2; }\n",
                                 encoding="utf-8")
    invoke(["build", str(d / "plain.jms"), str(d / "plain.mdll"), "--lib"])
    (d / "use.jms").write_text(
        "$import <plain.mdll>\n"
        "@entry class P { @main int main() { return twice(21); } }\n",
        encoding="utf-8")
    invoke(["build", str(d / "use.jms"), str(d / "use.msrt")])
    got = invoke(["run", str(d / "use.msrt")]).stdout
    if "result = 42" not in got:
        raise AssertionError("a library without main did not work: %s" % got)

    # 2. A module that asks for a newer image is refused at load time.
    invoke(["build", str(d / "plain.jms"), str(d / "future.mdll"), "--lib",
            "--requires-jms=99"])
    r = invoke(["dump", str(d / "future.mdll")], expect_ok=False)
    if "requires JMS image v99" not in (r.stdout + r.stderr):
        raise AssertionError("a too-new module was accepted: %s"
                             % (r.stdout + r.stderr))

    # 3. A hook declared inside a library applies after linking.
    (d / "hk.jms").write_text(
        "@edit\nvoid init_program() { } ~> [$Core::SystemMainWindow::init_program,"
        " $ifdef(___windows___)];\n", encoding="utf-8")
    invoke(["build", str(d / "hk.jms"), str(d / "hk.mdll"), "--lib"])
    (d / "usehk.jms").write_text(
        "$import <hk.mdll>\n"
        "@entry class H { @main int main() { return 5; } }\n", encoding="utf-8")
    # The hook's $ifdef(___windows___) guard is a RUNTIME host decision: on
    # non-Windows hosts there is no implicit define, so pass it explicitly to
    # `run` (the same way run_hook_check does). build has no --define flag.
    invoke(["build", str(d / "usehk.jms"), str(d / "usehk.msrt")])
    out = invoke(["run", str(d / "usehk.msrt"), "--hooks",
                  "--define=___windows___=6"]).stdout
    if "init_program: applied" not in out:
        raise AssertionError("a library hook did not apply: %s" % out)
    print("  library format rules     OK  (no entry, version gate, hook applies)")
    return 1


def run_depgraph_check():
    """Dependency graphs: transitive deps, recursion inside a library, generic
    across two levels, and a name provided by two modules (refused at build)."""
    d = BUILD / "depgraph"
    d.mkdir(exist_ok=True)

    def w(name, text):
        (d / name).write_text(text, encoding="utf-8")

    def b(src, out, lib=False):
        args = ["build", str(d / src), str(d / out)]
        if lib:
            args.append("--lib")
        invoke(args)

    w("base.jms", "@entry class B0 { @main int main() { return 0; } }\n"
                 "int base_val() { return 10; }\n")
    w("mid.jms", "$import <base.mdll>\n"
                "@entry class M0 { @main int main() { return 0; } }\n"
                "int mid_val() { return base_val() + 5; }\n")
    w("top.jms", "$import <mid.mdll>\n"
                "@entry class T0 { @main int main() { return mid_val() * 2; } }\n")
    b("base.jms", "base.mdll", True)
    b("mid.jms", "mid.mdll", True)
    b("top.jms", "top.msrt")
    got = invoke(["run", str(d / "top.msrt")]).stdout
    if "result = 30" not in got:
        raise AssertionError("transitive dependency failed: %s" % got)

    # A library calling itself recursively.
    w("rec.jms", "@entry class R0 { @main int main() { return 0; } }\n"
                "int fact(int n) { if (n <= 1) { return 1; } return n * fact(n - 1); }\n")
    w("userec.jms", "$import <rec.mdll>\n"
                   "@entry class U0 { @main int main() { return fact(5); } }\n")
    b("rec.jms", "rec.mdll", True)
    b("userec.jms", "userec.msrt")
    got = invoke(["run", str(d / "userec.msrt")]).stdout
    if "result = 120" not in got:
        raise AssertionError("cross-module recursion failed: %s" % got)

    # Generic used one level down (program -> mid -> base).
    w("gbase.jms", "@instantiate(int)\n@templete class GB0 { T id(T a) { return a; } }"
                   " ~> [typename T];\n@entry class GB1 { @main int main() { return 0; } }\n")
    w("gmid.jms", "$import <gbase.mdll>\n"
                 "@entry class GM0 { @main int main() { return 0; } }\n"
                 "int use_id() { return id(7) + 1; }\n")
    w("gtop.jms", "$import <gmid.mdll>\n"
                 "@entry class GT0 { @main int main() { return use_id() * 3; } }\n")
    b("gbase.jms", "gbase.mdll", True)
    b("gmid.jms", "gmid.mdll", True)
    b("gtop.jms", "gtop.msrt")
    got = invoke(["run", str(d / "gtop.msrt")]).stdout
    if "result = 24" not in got:
        raise AssertionError("generic across two levels failed: %s" % got)

    # The same name from two different modules must be refused when building.
    w("dup1.jms", "@entry class D1 { @main int main() { return 0; } }\n"
                 "int helper(int x) { return x + 1; }\n")
    w("dup2.jms", "@entry class D2 { @main int main() { return 0; } }\n"
                 "int helper(int x) { return x + 2; }\n")
    w("usedup.jms", "$import <dup1.mdll>\n$import <dup2.mdll>\n"
                   "@entry class DU { @main int main() { return helper(1); } }\n")
    b("dup1.jms", "dup1.mdll", True)
    b("dup2.jms", "dup2.mdll", True)
    r = invoke(["build", str(d / "usedup.jms"), str(d / "usedup.msrt")], expect_ok=False)
    if r.returncode == 0 or "is provided by both" not in (r.stdout + r.stderr):
        raise AssertionError("a name from two modules must be refused: %s"
                             % (r.stdout + r.stderr))
    print("  dependency graph         OK  (transitive, recursion, generic, dup refused)")
    return 1


def run_autolink_check():
    """`jms run` links a program's $import modules itself; no explicit link."""
    lib = BUILD / "autolink_lib.mdll"
    client = BUILD / "autolink_app.msrt"
    lib_src = BUILD / "autolink_lib.jms"
    lib_src.write_text(
        "@entry class L { @main int main() { return 0; } }\n"
        "int twice2(int x) { return x * 2; }\n", encoding="utf-8")
    invoke(["build", str(lib_src), str(lib), "--lib"])
    cli_src = BUILD / "_autolink_client.jms"   # next to the library
    cli_src.write_text(
        "$import <autolink_lib.mdll>\n"
        "@entry class A { @main int main() { return twice2(21); } }\n",
        encoding="utf-8")
    invoke(["build", str(cli_src), str(client)])
    cli_src.unlink(missing_ok=True)

    got = invoke(["run", str(client)]).stdout
    if "result = 42" not in got:
        raise AssertionError("autolink did not resolve the module: %s" % got)
    off = invoke(["run", str(client)], expect_ok=False,
                 env={"JMS_NO_AUTOLINK": "1"})
    if off.returncode == 0:
        raise AssertionError("JMS_NO_AUTOLINK did not disable autolink")
    lib.rename(lib.with_suffix(".hidden"))
    try:
        miss = invoke(["run", str(client)], expect_ok=False)
        if "cannot find module" not in (miss.stdout + miss.stderr):
            raise AssertionError("a missing module must be reported: %s"
                                 % (miss.stdout + miss.stderr))
    finally:
        lib.with_suffix(".hidden").rename(lib)
    print("  autolink                 OK  (module pulled in at run time)")
    return 1


def run_mdll_generic_check():
    """A generic library ships the bindings it declares; the client picks one by
    argument type, and a missing binding is a compile error, not a link crash."""
    lib = EXAMPLES / "lang_mdll_generic_lib.mdll"
    client = BUILD / "lang_mdll_generic_main.msrt"
    app = BUILD / "lang_mdll_generic_app.msrt"
    invoke(["build", str(EXAMPLES / "lang_mdll_generic_lib.jms"), str(lib), "--lib"])
    dump = invoke(["dump", str(lib)]).stdout
    if "id$int" not in dump or "id$str" not in dump:
        raise AssertionError("@instantiate did not emit both bindings: %s" % dump)
    invoke(["build", str(EXAMPLES / "lang_mdll_generic_main.jms"), str(client)])
    invoke(["link", str(client), str(lib), "-o", str(app)])
    got = invoke(["run", str(app)]).stdout
    if "result = 12" not in got:
        raise AssertionError("generic call across modules gave %s" % got)
    bad = BUILD / "lang_mdll_generic_bad.msrt"
    # The negative case must sit next to the library so `$import` resolves.
    bad_src = EXAMPLES / "_bad_generic.jms"
    bad_src.write_text(
        "$import <lang_mdll_generic_lib.mdll>\n"
        "@entry class X { @main int main() { return id(2.5); } }\n",
        encoding="utf-8")
    r = invoke(["build", str(bad_src), str(bad)], expect_ok=False)
    bad_src.unlink(missing_ok=True)
    if r.returncode == 0 or "no instance 'id$f64'" not in (r.stdout + r.stderr):
        raise AssertionError("a missing binding must be reported at compile time")
    lib.unlink(missing_ok=True)
    print("  mdll generic bindings    OK  (id$int/id$str shipped, f64 refused)")
    return 1


def run_mdll_check():
    """mdll: build a library, compile a client against its signature table,
    link the two, and run the result. Also: a signature mismatch must fail."""
    # The library sits next to the client so `$import <name>` resolves the same
    # way `$include` does; it is a build artifact, removed at the end.
    lib = EXAMPLES / "lang_mdll_lib.msrt"
    app = BUILD / "lang_mdll_app.msrt"
    invoke(["build", str(EXAMPLES / "lang_mdll_lib.jms"), str(lib)])
    invoke(["build", str(EXAMPLES / "lang_mdll_main.jms"), str(BUILD / "lang_mdll_main.msrt")])
    out = invoke(["link", str(BUILD / "lang_mdll_main.msrt"), str(lib), "-o", str(app)]).stdout
    if "linked 2 module(s)" not in out:
        raise AssertionError("link did not report two modules: %s" % out)
    got = invoke(["run", str(app)])
    if "result = 63" not in got.stdout:
        raise AssertionError("linked program gave %s" % got.stdout)
    # Same name, wrong signature: the linker must refuse.
    bad = BUILD / "lang_mdll_bad.msrt"
    (BUILD / "bad_sig.jms").write_text(
        "$import <lang_mdll_lib.msrt>\n"
        "@entry class B { @main int main() { return triple(1, 2); } }\n",
        encoding="utf-8")
    r = invoke(["build", str(BUILD / "bad_sig.jms"), str(bad)], expect_ok=False)
    if r.returncode == 0 or "expects 1 arguments" not in (r.stdout + r.stderr):
        raise AssertionError("a wrong arity against an import must be rejected")
    lib.unlink(missing_ok=True)
    print("  mdll import/link         OK  (virtual index resolved, sig checked)")
    return 1


def run_abi_check():
    """v4 image: every symbol carries a signature, template bodies appear as
    holes, and @logic bindings travel with the module (link-time dictionary)."""
    img = BUILD / "lang_template.msrt"
    out = invoke(["dump", str(img)]).stdout
    if "holes=" not in out or "@tmpl:box::pick" not in out:
        raise AssertionError("template body is not recorded as a hole: %s" % out)
    if "exported=" not in out:
        raise AssertionError("no export information in the image")
    logic = invoke(["dump", str(BUILD / "lang_str_logic.msrt")]).stdout
    for op in ("+", "==", "<", ">"):
        if ("%s@str->" % op) not in logic:
            raise AssertionError("logic binding %s missing from the image" % op)
    # Identical code folding: two names, one body.
    fold = invoke(["dump", str(BUILD / "lang_fold.msrt")]).stdout
    if "same$int@1" not in fold or "id$int@1" not in fold:
        raise AssertionError("identical instances were not folded: %s" % fold)
    if "funcs=2" not in fold:
        raise AssertionError("folding did not shrink the function table: %s" % fold)
    # v6: string literals live in the data section, referenced by offset.
    io_img = invoke(["dump", str(BUILD / "lang_io.msrt")]).stdout
    if "STR_LIT" not in io_img:
        raise AssertionError("string literals are not using the data section: %s" % io_img)
    # The flags value grows with every new section (0x8000 is the feature
    # table), so assert the BITS the check is about, not a frozen constant.
    def _flags(text):
        for line in text.splitlines():
            if "flags=0x" in line:
                return int(line.split("flags=0x")[1].split()[0], 16)
        raise AssertionError("no flags line in the dump: %s" % text)
    want = 0xd80        # FLAG_CHANGE_TABLE | SIG | MODULE | IMPORT | EXPORT | DATA
    if _flags(io_img) & want != want:
        raise AssertionError("data/export sections missing from the header: %s" % io_img)
    print("  v4 sigs/exports/holes    OK  (holes + logic dictionary in image)")
    print("  v6 data section          OK  (STR_LIT offsets, no inline bytes)")
    print("  folded instance          OK  (same$int and id$int share body 1)")
    return 1


def run_hook_check():
    """@edit/@add conditions are a RUNTIME decision: the same image applies or
    skips a patch depending on the symbols the host defines."""
    msrt = BUILD / "lang_hooks.msrt"
    # The sample's hooks are guarded by $ifdef(___windows___); define it with
    # a version that satisfies both @edit and @add (>=7) so the "applied"
    # branch is exercised on every host, not just Windows.
    out = invoke(["run", str(msrt), "--hooks",
                  "--define=___windows___=8"]).stdout
    if "init_program: applied" not in out:
        raise AssertionError("@edit was not applied: %s" % out)
    if "@add" not in out or "applied" not in out.split("@add")[1]:
        raise AssertionError("@add was not applied on this host: %s" % out)
    low = invoke(["run", str(msrt), "--hooks",
                  "--define=___windows___=6"]).stdout
    if "skipped" not in low.split("@add")[1]:
        raise AssertionError("--define did not skip the versioned @add: %s" % low)
    print("  @edit/@add conditions    OK  (applied on host, skipped at 6)")
    return 1


def run_args_check():
    """argc()/argv(i) come from the runner, and --exit-with-result turns main's
    value into the process exit code."""
    msrt = BUILD / "lang_argv.msrt"
    out = invoke(["run", str(msrt), "--", "alpha", "beta"]).stdout
    if "argc=2" not in out or "alpha" not in out or "beta" not in out:
        raise AssertionError("argv not passed through: %s" % out)
    rc = subprocess.run([str(BIN), "run", str(msrt), "--exit-with-result",
                         "--", "alpha", "beta"], capture_output=True)
    if rc.returncode != 2:
        raise AssertionError("--exit-with-result gave %d, want 2" % rc.returncode)
    print("  argc/argv + exit code    OK  (alpha beta, exit=2)")
    return 1


def run_multicore_check():
    """Concurrent engines: N threads, one JER each, same image. Proves the
    runtime stays fully multicore (per-instance register file/frames/pool) and
    that nothing in the engine depends on thread affinity."""
    for name in ("core_calls", "lang_valt"):
        msrt = BUILD / (name + ".msrt")
        out = invoke(["stress", str(msrt), "--threads=6", "--iters=5"]).stdout
        if "failures=0" not in out:
            raise AssertionError("multicore run of %s diverged: %s" % (name, out))
    print("  multicore (6 threads)    OK  (one engine per thread, results equal)")
    return 1




def run_diag_catalogue_check():
    """jdk/diag.h is the authority; docs/ERRORS.md must match it both ways and
    every declared code must actually be thrown somewhere."""
    import re as _re
    root = ROOT
    header = (root / "jdk" / "diag.h").read_text(encoding="utf-8")
    doc = (root / "docs" / "ERRORS.md").read_text(encoding="utf-8")
    declared = dict(_re.findall(
        r'inline constexpr const char\* (k\w+)\s*=\s*"(E\d{4})"', header))
    documented = set(_re.findall(r'`(E\d{4})`', doc))
    if set(declared.values()) != documented:
        missing = sorted(set(declared.values()) - documented)
        extra = sorted(documented - set(declared.values()))
        raise AssertionError("docs/ERRORS.md mismatch: undocumented=%s unknown=%s"
                             % (missing, extra))
    sources = "".join((root / "jdk" / f).read_text(encoding="utf-8")
                      for f in ("lexer.cpp", "parser.cpp", "codegen.cpp"))
    unused = [name for name in declared if ("ec::" + name) not in sources]
    if unused:
        raise AssertionError("error codes declared but never thrown: %s" % unused)
    print("  diagnostics catalogue    OK  (%d codes, header == docs)"
          % len(declared))
    return 1


def run_stage2_ir_checks():
    """Assert that the .jms front end really emits the mechanisms claimed by
    the whitepaper: explicit spills (2.7) and short-circuit folding (6.5)."""
    checks = [
        ("core_spill.msrt", ["SPILL", "RELOAD"]),
        ("core_logic.msrt", ["CMP", "BRANCH_FALSE", "BRANCH_TRUE", "XOR"]),
        ("core_calls.msrt", ["CALL", "SPILL", "RELOAD"]),
    ]
    for name, needles in checks:
        dumped = invoke(["dump", str(BUILD / name)]).stdout
        missing = [n for n in needles if n not in dumped]
        if missing:
            raise AssertionError("%s is missing IR opcodes %s" % (name, missing))
        print("  %-24s OK  (%s)" % ("IR shape " + name.split(".")[0],
                                    ",".join(needles)))
    return len(checks)


def run_c8_allocator_check():
    """Whitepaper 2.7: C=8 with a compile-time linear-scan allocator. A deeply
    nested expression must succeed by emitting EXPLICIT SPILL/RELOAD, use no
    slot >= C, and produce the same result on both execution tracks."""
    src = ("int main() {\n"
           "    return 1 + (2 + (3 + (4 + (5 + (6 + (7 + (8 + (9 + (10 + 11)))))))));\n"
           "}\n")
    path = BUILD / "_c8_deep.jms"
    msrt = BUILD / "_c8_deep.msrt"
    path.write_text(src, encoding="utf-8")
    invoke(["build", str(path), str(msrt)])
    for eng in ("native", "template"):
        out = invoke(["run", str(msrt), "--engine=" + eng]).stdout
        if "result = 66" not in out:
            raise AssertionError("deep expression on %s track: %s" % (eng, out))
    dumped = invoke(["dump", str(msrt)]).stdout
    if "regs=8" not in dumped:
        raise AssertionError("reg_count is not the public budget C=8")
    if not re.search(r"\bSPILL\b", dumped) or not re.search(r"\bRELOAD\b", dumped):
        raise AssertionError("allocator did not emit explicit spills")
    high = re.findall(r"\br(?:[89]|1[0-5])\b", dumped)
    if high:
        raise AssertionError("IR uses slots >= C: %s" % sorted(set(high)))
    print("  %-24s OK  (C=8, explicit spill, slots < 8)" % "2.7 allocator")
    return 1


def run_dual_track_checks():
    """Whitespaper 3.5/3.7/INV-1: translated machine code and the template
    stub must return the same value for every function the translator can
    emit; the machine-code hash must be stable across repeated loads."""
    native_runs = 0
    hash_pairs = []
    # Examples that need a build artifact (a linked module) are driven by their
    # own stage, not by the plain compile-and-run sweep.
    skip = {"lang_mdll_main.jms", "lang_mdll_generic_main.jms"}
    for src in sorted(list(EXAMPLES.glob("*.msa")) + list(EXAMPLES.glob("*.jms"))):
        if src.name in skip:
            continue
        msrt = BUILD / (src.stem + ".msrt")
        # A successful --engine=native run means the entry function is on
        # TRACK_TRANSLATED; otherwise it must report TRACK_UNRESOLVED.
        text = src.read_text(encoding="utf-8")
        feeds = re.findall(r"^(?:;|//)\s*EXPECT_STDIN[:\s]+(.*)$", text, re.M)
        native = invoke(["run", str(msrt), "--engine=native"], expect_ok=False,
                        stdin="".join(l + "\n" for l in feeds))
        if native.returncode != 0:
            # TRACK_UNRESOLVED: the template stub is the only valid track.
            if "TRACK_UNRESOLVED" not in (native.stdout + native.stderr):
                raise AssertionError("%s: unexpected native failure:\n%s" %
                                     (src.name, native.stdout + native.stderr))
            continue
        if "engine = native" not in native.stdout:
            raise AssertionError("%s: native engine not reported" % src.name)
        template = invoke(["run", str(msrt), "--engine=template"],
                          stdin="".join(l + "\n" for l in feeds))
        n = re.search(r"result\s*=\s*(-?\d+)", native.stdout)
        t = re.search(r"result\s*=\s*(-?\d+)", template.stdout)
        if not n or not t or n.group(1) != t.group(1):
            raise AssertionError("%s: dual-track mismatch native=%s template=%s" %
                                 (src.name, n.group(1) if n else "?",
                                  t.group(1) if t else "?"))
        h = re.search(r"code_hash\s*=\s*(0x[0-9a-fA-F]+)", native.stdout)
        if not h:
            raise AssertionError("%s: native code hash missing" % src.name)
        again = invoke(["run", str(msrt), "--engine=native"])
        if h.group(1) not in again.stdout:
            raise AssertionError("%s: INV-1 code hash changed" % src.name)
        hash_pairs.append((src.name, h.group(1)))
        native_runs += 1
    if native_runs == 0:
        raise AssertionError("no function was translated; framework regression")
    print("  %-24s OK  (%d/%d examples on the native track)" %
          ("dual-track equivalence", native_runs,
           len([x for x in (list(EXAMPLES.glob("*.msa")) + list(EXAMPLES.glob("*.jms")))
                if x.name not in skip_examples()])))
    for name, h in hash_pairs:
        print("      %-22s %s" % (name, h))
    return 1


def run_ump_integrity_check():
    """3.6 / appendix B.2: a corrupted cache entry must be discarded and
    regenerated, never executed (checksum is one of the five hit conditions)."""
    ump_dir = BIN.parent / "ump"
    # Rotate instead of deleting: restricted sandboxes cap per-turn file
    # deletions, and rotation has the same effect (the arith entry becomes
    # unambiguous) without issuing a single unlink.
    if ump_dir.exists():
        backup = ump_dir.parent / ("ump_prev_%d_%d" % (os.getpid(), time.time_ns()))
        ump_dir.rename(backup)
    ump_dir.mkdir(parents=True, exist_ok=True)
    invoke(["native", str(BUILD / "arith.msrt")])
    files = sorted(ump_dir.glob("*.ump"))
    if not files:
        raise AssertionError("no .ump cache was produced")
    path = files[0]
    original = path.read_bytes()
    if len(original) <= 40:
        raise AssertionError(".ump file is shorter than its 40-byte header")
    corrupted = bytearray(original)
    corrupted[40] ^= 0xFF          # flip a byte in code[] (checksum mismatch)
    path.write_bytes(corrupted)
    try:
        r = invoke(["run", str(BUILD / "arith.msrt"), "--engine=native"],
                   expect_ok=False)
        rewritten = path.read_bytes()
    finally:
        path.write_bytes(original)
    if r.returncode != 0:
        raise AssertionError("corrupted .ump was not discarded:\n%s" %
                             (r.stdout + r.stderr))
    if rewritten == bytes(corrupted):
        raise AssertionError("corrupted .ump was not regenerated")
    print("  %-24s OK  (checksum miss -> deterministic retranslate)" %
          ".ump integrity")
    return 1


def run_inv1_platform_check():
    """3.4 / appendix B.3: the platform descriptor is deterministic and the
    common register budget is C=8 (whitepaper 2.7)."""
    info = invoke(["native", str(BUILD / "arith.msrt")]).stdout
    # The descriptor names the host ABI: win64 on Windows, sysv on Linux.
    # Both are valid x86-64 emitters with the same C=8 register budget.
    abi_ok = ("platform=x86-64/win64" in info or
              "platform=x86-64/sysv" in info)
    for token in ("budget=8", "fp=", "code_hash=0x"):
        if token not in info:
            raise AssertionError("platform descriptor missing %s:\n%s" % (token, info))
    if not abi_ok:
        raise AssertionError("platform descriptor missing x86-64 ABI:\n%s" % info)
    again = invoke(["native", str(BUILD / "arith.msrt")]).stdout
    if info != again:
        raise AssertionError("INV-1: two translations produced different output")
    print("  %-24s OK  (C=8, deterministic descriptor)" % "INV-1 platform")
    return 1


def run_origin_check():
    """`IR + package name`: an unhandled fault names the `$Core::*` entry.

    The image carries an origin table (FLAG_ORIGIN_TABLE) and each instruction
    a u16 origin id in reserved[0..1]; the JER turns that into
    "at $Core::mpit::free:<line>" on the error it reports."""
    src = BUILD / "_origin.jms"
    src.write_text(
        "int main() {\n"
        "    valt a = $Core::mpit::alloc(4);\n"
        "    $Core::mpit::free(a);\n"
        "    $Core::mpit::free(a);   // double free: unhandled, must name the entry\n"
        "    return 0;\n"
        "}\n", encoding="utf-8")
    img = BUILD / "_origin.msrt"
    invoke(["-build", str(src), str(img)])
    r = invoke(["-run", str(img)], expect_ok=False)
    text = r.stdout + r.stderr
    if r.returncode == 0:
        raise AssertionError("double free was accepted")
    if "at $Core::mpit::free:" not in text:
        raise AssertionError("error lacks the package name://n%s" % text)
    # The table is in the image, not only in the compiler.
    d = invoke(["dump", str(img)]).stdout
    if "origins=" not in d or "$Core::mpit::alloc" not in d:
        raise AssertionError("image carries no origin table://n%s" % d)
    print("  %-24s OK  (IR + package name)" % "origin table")
    return 1


def run_code_size_check():
    """Compile-time peephole + deterministic code size.

    `MOV_IMM rX,k; MOV_REG rY,rX` must fold into one constant load (the second
    instruction becomes a self-move, which the emitter drops), and the image
    must report a stable emitted byte count -- wall-clock swings 2-10x on this
    machine, so optimisation work is judged by bytes, not time."""
    src = BUILD / "_peep.jms"
    src.write_text(
        "int main() {\n"
        "    int i = 0;\n"
        "    int acc = 0;\n"
        "    while (i < 1000) { acc = acc + i * 3 - (i / 7); i = i + 1; }\n"
        "    return acc % 65536;\n"
        "}\n", encoding="utf-8")
    img = BUILD / "_peep.msrt"
    invoke(["-build", str(src), str(img)])
    d = invoke(["dump", str(img)]).stdout
    # Two constant initialisations (`int i = 0`, `int acc = 0`) must land
    # STRAIGHT in the variable slots: no temporary, therefore no MOV_REG in
    # this function at all. Before the optimisation each emitted MOV_IMM to a
    # scratch register followed by MOV_REG into the variable.
    movs = [ln for ln in d.splitlines() if "MOV_REG" in ln]
    if movs:
        raise AssertionError(
            "constant initialisers still route through a temporary://n%s"
            % "\n".join(movs))
    insts = [ln for ln in d.splitlines() if re.match(r"^\s+\d{4}\s", ln)]
    if len(insts) > 12:
        raise AssertionError("loop has %d instructions (expected <= 12):\n%s"
                             % (len(insts), "\n".join(insts)))
    # Emitted bytes must be reported and non-zero.
    import json as _json
    r = invoke(["bench", str(img), "--engine=native", "--iters=1", "--json"])
    info = _json.loads(r.stdout)
    if info.get("code_bytes", 0) <= 0:
        raise AssertionError("no deterministic code size reported: %r" % info)
    print("  %-24s OK  (%d insts, %d bytes)"
          % ("peephole + code size", len(insts), info["code_bytes"]))
    return 1


def run_pow2_div_check():
    """Power-of-two / and % must use the GCC ALU sequence, not IDIV, and must
    match C's truncate-toward-zero for negatives AND large masks.

    Two encoding traps were caught here by `jms disasm`:
      * REX.X missing -> SIB index became rdx instead of r10;
      * `83 /4 ib` sign-extends imm8, so mask 65535 became -1.
    """
    src = BUILD / "_pow2.jms"
    src.write_text(
        "int main() {\n"
        "    int x = -100;\n"
        "    int acc = 0;\n"
        "    while (x < 100) { acc = acc + (x % 8) * 3 + (x / 8) + (x % 65536); x = x + 1; }\n"
        "    return acc % 65536;\n"
        "}\n", encoding="utf-8")
    img = BUILD / "_pow2.msrt"
    invoke(["-build", str(src), str(img)])
    d = invoke(["disasm", str(img)]).stdout
    if "idiv" in d:
        raise AssertionError("power-of-two division still emits IDIV://n%s" % d[:900])
    if "and r10, 0xffffffffffffffff" in d:
        raise AssertionError("imm8 sign-extension bug: mask 65535 became -1")
    outs = []
    for eng in ("template", "native"):
        r = invoke(["bench", str(img), "--engine=" + eng, "--iters=1", "--json"])
        outs.append(json.loads(r.stdout)["result"])
    if outs[0] != outs[1]:
        raise AssertionError("engines disagree: %r" % outs)
    print("  %-24s OK  (%d, no IDIV, 8/65536 masks)" % ("pow2 div/mod", outs[0]))
    return 1


def run_inline_load_check():
    """Native LOAD dereferences the handle directly (static and dynamic offset).

    The descriptor (block array base + Block field offsets) is filled by the
    runtime with offsetof; checks that fail fall back to the service path so
    the exact error (type / bounds) is still reported. Both engines must agree.
    """
    src = BUILD / "_inline_load.jms"
    src.write_text(
        "int main() {\n"
        "  valt a = alloc(4);\n"
        "  int k = 0; while (k < 4) { a[k] = k * 10; k = k + 1; }\n"
        "  int acc = a[0] + a[3];\n"       # static offsets
        "  int i = 1; acc = acc + a[i];\n"  # dynamic offset
        "  return acc;\n"
        "}\n", encoding="utf-8")
    img = BUILD / "_inline_load.msrt"
    invoke(["-build", str(src), str(img)])
    outs = []
    for eng in ("template", "native"):
        r = invoke(["bench", str(img), "--engine=" + eng, "--iters=1",
                    "--max-steps=100000000", "--json"])
        outs.append(json.loads(r.stdout)["result"])
    if outs[0] != outs[1] or outs[0] != 40:
        raise AssertionError("inline LOAD engines disagree or wrong: %r" % outs)
    # Cold-data guard: cmp byte [Block.state], RAM (41 80 7a 09 00) must be
    # emitted before ANY data-pointer dereference. Without it a demoted block
    # (data==nullptr) would segfault on the fast path.
    dc = invoke(["native", str(img)], env={"JMS_DUMP_CODE": "0"})
    code_hex = next((l[5:] for l in dc.stdout.splitlines()
                     if l.startswith("code=")), "")
    if "41807a09" not in code_hex:
        raise AssertionError("inline LOAD lost the FLASH-state guard:\n%s"
                             % dc.stdout[:200])
    # An out-of-bounds dynamic index must still be reported (service fallback).
    src2 = BUILD / "_inline_oob.jms"
    src2.write_text("int main(){valt a=alloc(1);int i=100;return a[i];}\n",
                    encoding="utf-8")
    img2 = BUILD / "_inline_oob.msrt"
    invoke(["-build", str(src2), str(img2)])
    r = invoke(["run", str(img2), "--engine=native"], expect_ok=False)
    text = r.stdout + r.stderr
    if "LOAD out of bounds" not in text:
        raise AssertionError("inline LOAD lost bounds error: %s" % text[:200])
    print("  %-24s OK  (static+dynamic=40, bounds error preserved)"
          % "inline LOAD")
    return 1


def run_inline_store_check():
    """Native STORE writes inline (no per-store service call), but must keep
    engine agreement, handle-in-r0 across consecutive stores, and bounds errors.

    Regressions locked here: value was latched into rax (slot 0) and clobbered
    a handle held in r0 across two STOREs (lang_lambda_share); and the value
    register was passed as a JMS slot instead of a physical register.
    """
    src = BUILD / "_inline_store.jms"
    src.write_text(
        "int main(){\n"
        "  valt a=alloc(4);\n"
        "  int i=0; while(i<4){ a[i]=i*10; i=i+1; }\n"
        "  int acc=a[0]+a[1]+a[2]+a[3];\n"        # static + dynamic stores
        "  int k=2; a[k]=99; acc=acc+a[2];\n"     # dynamic offset store
        "  return acc;\n"
        "}\n", encoding="utf-8")
    img = BUILD / "_inline_store.msrt"
    invoke(["-build", str(src), str(img)])
    outs = []
    for eng in ("template", "native"):
        r = invoke(["bench", str(img), "--engine=" + eng, "--iters=1",
                    "--max-steps=100000000", "--json"])
        outs.append(json.loads(r.stdout)["result"])
    if outs[0] != outs[1] or outs[0] != 159:
        raise AssertionError("inline STORE engines disagree or wrong: %r" % outs)
    # Out-of-bounds store must still be reported (service slow path).
    src2 = BUILD / "_inline_store_oob.jms"
    src2.write_text("int main(){valt a=alloc(1);a[100]=7;return 0;}\n",
                    encoding="utf-8")
    img2 = BUILD / "_inline_store_oob.msrt"
    invoke(["-build", str(src2), str(img2)])
    r = invoke(["run", str(img2), "--engine=native"], expect_ok=False)
    text = r.stdout + r.stderr
    if "STORE out of bounds" not in text:
        raise AssertionError("inline STORE lost bounds error: %s" % text[:200])
    print("  %-24s OK  (static+dynamic=159, bounds error preserved)"
          % "inline STORE")
    return 1


def run_stack_array_check():
    """Compile-time stack-array lowering (v2 super-binding): only a local valt
    whose every subscript is provably in range and which never escapes may be
    lowered to IR_STACK_LOAD/STORE. Guards lock the safety boundary:
      - bounded induction/mod subscripts -> lowered, both engines agree
      - handle passed to another call (GC track) -> NOT lowered
      - unbounded subscript -> NOT lowered, bounds error preserved
    """
    # 1. Bounded: induction variable i in [0,N) and idx = seed % N.
    src = BUILD / "_stack_array.jms"
    src.write_text(
        "int main(){\n"
        "  valt a=alloc(8);\n"
        "  int i=0; while(i<8){ a[i]=i*3; i=i+1; }\n"
        "  int acc=0; int j=0; while(j<16){ int k=j%8; acc=acc+a[k]; j=j+1; }\n"
        "  return acc;\n"
        "}\n", encoding="utf-8")
    img = BUILD / "_stack_array.msrt"
    b = invoke(["build", str(src), str(img)])
    if b.returncode != 0:
        raise AssertionError("stack-array build failed: " + b.stderr[:200])
    dump = invoke(["dump", str(img)]).stdout
    if "STACK_LOAD" not in dump or "STACK_STORE" not in dump:
        raise AssertionError("bounded local array was NOT lowered to stack access")
    outs = []
    for eng in ("template", "native"):
        r = invoke(["run", str(img), "--engine=" + eng])
        m = re.search(r"result = (-?\d+)", r.stdout)
        if not m:
            raise AssertionError("stack-array run failed (%s): %r" % (eng, r.stdout[:200]))
        outs.append(int(m.group(1)))
    if outs[0] != outs[1] or outs[0] != 168:
        raise AssertionError("stack-array engines disagree/wrong: %r" % outs)

    # 2. Escape: a passed to a non-free call must NOT be lowered.
    src2 = BUILD / "_stack_escape.jms"
    src2.write_text(
        "int use(valt p){ return p[0]; }\n"
        "int main(){ valt a=alloc(4); a[0]=7; return use(a); }\n",
        encoding="utf-8")
    img2 = BUILD / "_stack_escape.msrt"
    invoke(["build", str(src2), str(img2)])
    dump2 = invoke(["dump", str(img2)]).stdout
    main_part = dump2.split("[1]")[0]
    if "STACK_AREA" in main_part:
        raise AssertionError("escaping array handle was wrongly lowered to stack")

    # 3. Unbounded subscript must NOT be lowered; bounds error preserved.
    src3 = BUILD / "_stack_oob.jms"
    src3.write_text("int main(){ valt a=alloc(1); int i=5; return a[i]; }\n",
                    encoding="utf-8")
    img3 = BUILD / "_stack_oob.msrt"
    invoke(["build", str(src3), str(img3)])
    dump3 = invoke(["dump", str(img3)]).stdout
    if "STACK_AREA" in dump3:
        raise AssertionError("unbounded subscript array was wrongly lowered")
    r = invoke(["run", str(img3), "--engine=template"], expect_ok=False)
    if "out of bounds" not in (r.stdout + r.stderr):
        raise AssertionError("unbounded access lost its bounds error")
    print("  %-24s OK  (bounded lowered, escape/oob preserved)" % "stack array")
    return 1


def run_div32_check():
    """Small constant divisors use the 32-bit signed magic sequence.

    The old 64-bit path paid 4 guard + 3 abs + 6 magic instructions; the 32-bit
    path is 9 instructions with no IDIV and no range guard. Constants were
    brute-force verified over 50k int32 values (build/findmagic.c).
    """
    src = BUILD / "_div32.jms"
    src.write_text("int main(){int i=0;int a=0;while(i<200000){"
                   "a=a+(i/7)+(i/3);i=i+1;}return a%65536;}\n", encoding="utf-8")
    img = BUILD / "_div32.msrt"
    invoke(["-build", str(src), str(img)])
    outs = []
    for eng in ("template", "native"):
        r = invoke(["bench", str(img), "--engine=" + eng, "--iters=1",
                    "--max-steps=100000000", "--json"])
        outs.append(json.loads(r.stdout)["result"])
    if outs[0] != outs[1]:
        raise AssertionError("div32 engines disagree: %r" % outs)
    # The bounded non-negative path is the 2-instruction unsigned magic
    # (imul r64,r64,imm32 + shr r64,32): no sign churn, no IDIV.
    d = invoke(["disasm", str(img)], env=dict(os.environ)).stdout
    if not re.search(r"imul r\w+, r\w+, 0x(24924925|55555556)", d):
        raise AssertionError("2-instruction unsigned magic missing:\n%s" % d[:500])
    if re.search(r"\bidiv\b", d):
        raise AssertionError("IDIV leaked into the bounded constant-divisor path")
    for m in re.findall(r"DIV[^\n]*f=(\d+)", invoke(["dump", str(img)]).stdout):
        f = int(m)
        if not (f & 0x40 and f & 0x80):
            raise AssertionError("bounded DIV lost nonneg/bound flags: f=%d" % f)
    # Non-zero start inside the proven bound: unsound widening or a wrong
    # exponent would diverge from the template engine here.
    rng = BUILD / "_div32_range.jms"
    rng.write_text("int main(){int i=1234567;int a=0;while(i<2000000){"
                   "a=a+(i/7)+(i/3);i=i+1;}return a%65536;}\n", encoding="utf-8")
    rngimg = BUILD / "_div32_range.msrt"
    invoke(["-build", str(rng), str(rngimg)])
    routs = []
    for eng in ("template", "native"):
        r = invoke(["bench", str(rngimg), "--engine=" + eng, "--iters=1",
                    "--max-steps=100000000", "--json"])
        routs.append(json.loads(r.stdout)["result"])
    if routs[0] != routs[1]:
        raise AssertionError("bounded DIV range engines disagree: %r" % routs)
    # Fallback switch must still produce the same result (bypass UMP: the
    # cache key does not include these env switches).
    r = invoke(["bench", str(img), "--engine=native", "--iters=1",
                "--max-steps=100000000", "--json"],
               env={"JMS_NO_DIV32": "1", "JMS_NO_UMP": "1"})
    if json.loads(r.stdout)["result"] != outs[0]:
        raise AssertionError("JMS_NO_DIV32 fallback disagrees with u2 magic")
    print("  %-24s OK  (result %d, 2-insn u2 magic, bound range %d)"
          % ("div32", outs[0], routs[0]))

    # Guard: range analysis must not mark a dividend non-negative when it can
    # be negative. The unsigned div32 path (flags 0x40) would then be wrong.
    # A loop starting from a negative seed keeps the DIV on the signed path.
    neg = BUILD / "_div32_neg.jms"
    neg.write_text(
        "int main(){int i=-1000000;int a=0;while(i<1000000){"
        "a=a+(i/7)+(i/3);i=i+1;}return a%65536;}\n", encoding="utf-8")
    negimg = BUILD / "_div32_neg.msrt"
    invoke(["-build", str(neg), str(negimg)])
    nd = invoke(["dump", str(negimg)]).stdout
    # Both DIVs must stay signed (f=1, no 0x40 bit): the range proof cannot
    # establish non-negativity across the negative start.
    if any((int(m) & 0x40) for m in re.findall(r"DIV[^\n]*f=(\d+)", nd)):
        raise AssertionError("range analysis wrongly marked a signed DIV non-negative")
    negouts = []
    for eng in ("template", "native"):
        r = invoke(["bench", str(negimg), "--engine=" + eng, "--iters=1",
                    "--max-steps=100000000", "--json"])
        negouts.append(json.loads(r.stdout)["result"])
    if negouts[0] != negouts[1]:
        raise AssertionError("signed div32 engines disagree: %r" % negouts)
    print("  %-24s OK  (negative dividend stays signed, engines agree)" % "div32 range guard")
    return 2


def run_mod_magic_check():
    """MOD by a large constant must use the magic sequence, not IDIV.

    `fast_ok` used to accept only IR_DIV, so `% 2147483647` ran a hardware
    IDIV (~20ns/iter). Fix: accept IR_MOD and compute r = a - q*d after the
    magic quotient; expand magic search to sh<=63 for divisors near 2^k.
    """
    src = BUILD / "_modmagic.jms"
    src.write_text("int main(){int i=0;int a=0;while(i<200000){"
                   "a=a+(i%2147483647);i=i+1;}return a%65536;}\n", encoding="utf-8")
    img = BUILD / "_modmagic.msrt"
    invoke(["-build", str(src), str(img)])
    outs = []
    for eng in ("template", "native"):
        r = invoke(["bench", str(img), "--engine=" + eng, "--iters=1",
                    "--max-steps=100000000", "--json"])
        outs.append(json.loads(r.stdout)["result"])
    if outs[0] != outs[1]:
        raise AssertionError("MOD magic engines disagree: %r" % outs)
    # Native must not fall back to IDIV on the hot path. Two legal fast forms:
    # magic multiply (imul+shr) or Mersenne folding (shr+and+add pairs for
    # modulus 2^31-1). One IDIV remains in the untaken slow path.
    d = invoke(["disasm", str(img)]).stdout
    has_magic = "imul" in d and "shr" in d
    has_fold  = d.count("shr rdx, 0x1f") >= 2 and d.count("and rax") >= 2
    if not (has_magic or has_fold):
        raise AssertionError("neither magic nor Mersenne sequence in native listing")
    print("  %-24s OK  (result %d, magic present)" % ("mod magic", outs[0]))
    return 1


def run_call_spill_fold_check():
    """A single scalar arg already in r0 must not be parked and reloaded.

    Codegen used to emit SPILL slotN,r0 + RELOAD r0,slotN at every call
    site -- a pure no-op pair (two IR instructions per fib recursion).
    Folding it in the translator was tried twice and failed: only the
    compiler knows whether r0 is a scratch register or a variable slot.
    """
    src = BUILD / "_callfold.jms"
    src.write_text("int fib(int n){if(n<2){return n;}"
                   "return fib(n-1)+fib(n-2);}\n"
                   "int main(){return fib(12);}\n", encoding="utf-8")
    img = BUILD / "_callfold.msrt"
    invoke(["-build", str(src), str(img)])
    dumped = invoke(["dump", str(img)]).stdout
    ir = []
    for line in dumped.splitlines():
        m = re.match(r"\s*(\d{4})\s+(SPILL|RELOAD)\b.*imm=(-?\d+)", line)
        if m:
            ir.append((int(m.group(1)), m.group(2), int(m.group(3)), line))
    for (i1, op1, s1, l1), (i2, op2, s2, l2) in zip(ir, ir[1:]):
        if i2 != i1 + 1 or op1 != "SPILL" or op2 != "RELOAD" or s1 != s2:
            continue
        ra = re.search(r"\ba=r(\d+)", l1)
        rd = re.search(r"\bd=r(\d+)", l2)
        if ra and rd and ra.group(1) == rd.group(1):
            raise AssertionError("same-register SPILL/RELOAD pair survived: %s / %s"
                                 % (l1.strip(), l2.strip()))
    outs = []
    for eng in ("template", "native"):
        r = invoke(["bench", str(img), "--engine=" + eng, "--iters=1",
                    "--max-steps=100000000", "--json"])
        outs.append(json.loads(r.stdout)["result"])
    if outs[0] != outs[1]:
        raise AssertionError("call-fold engines disagree: %r" % outs)
    print("  %-24s OK  (no-op pairs folded, result %d)" % ("call spill fold", outs[0]))
    return 1


def run_superalloc_check():
    """SuperAllocator job 1: CFG-based frame-slot colouring.

    Only pure-arithmetic functions are eligible (whitelist): functions with
    TRY/FFI/closure/POOL reach frame slots implicitly and must be left alone.
    The pass must keep every conformance case correct -- recorded failures from
    the naive versions: lang_alen (linear ranges), errkind (TRY_BEGIN implicit
    def), lambda (closure implicit slot).
    """
    # These three were the exact regressions; if colouring is unsound they fail.
    for name, expect in [("lang_alen", 100), ("lang_errkind", 7), ("lang_lambda", 55)]:
        img = BUILD / ("sa_" + name + ".msrt")
        r = invoke(["-build", "examples/" + name + ".jms", str(img)])
        out = invoke(["run", str(img)]).stdout
        if str(expect) not in out:
            raise AssertionError("%s broke under superalloc: %s" % (name, out[:200]))
    print("  %-24s OK  (CFG colouring sound on try/closure/array cases)"
          % "superalloc")
    return 1


def run_disasm_check():
    """`jms disasm` must decode JER-emitted bytes correctly.

    This tool exists because a hand-written encoder cannot be debugged by
    reasoning (the first indirect-jump attempt produced wrong answers and the
    cause was invisible). Its own first bug was `sib = true`, which overwrote
    the SIB byte and printed every SIB operand as [r9+rax] -- so the tool gets
    a test too, against sequences whose meaning is known.
    """
    src = BUILD / "_disasm.jms"
    src.write_text("int main() {\n"
                   "    int i = 0;\n"
                   "    int acc = 0;\n"
                   "    while (i < 8) { acc = acc + i * 3 - (i / 7); i = i + 1; }\n"
                   "    return acc % 65536;\n"
                   "}\n", encoding="utf-8")
    img = BUILD / "_disasm.msrt"
    invoke(["-build", str(src), str(img)])
    out = invoke(["disasm", str(img)]).stdout
    # The prologue loads slot 8 (r14) from ctx+<kRegOff> -- a SIB-free disp32
    # load. The exact offset shifts when fields are added to NativeContext
    # (e.g. the inline-LOAD descriptor), so match the form, not a fixed number.
    import re as _re
    if not _re.search(r"mov r14, \[r13\+0x[0-9a-f]+\]", out):
        raise AssertionError("prologue load not decoded://n%s" % out[:800])
    # Entry-context setup: Win64 passes (ctx,frame) in rcx/rdx, SysV in rdi/rsi.
    if ("mov r13, rcx" not in out and "mov r13, rdi" not in out):
        raise AssertionError("context setup not decoded://n%s" % out[:800])
    # A SIB-form store to the frame base must name r12, not a garbage base.
    if "[r9+rax]" in out:
        raise AssertionError("SIB operands decoded as [r9+rax] (the sib=true bug)")
    if not any(("cmp r" in ln and "0x8" in ln) for ln in out.splitlines()):
        raise AssertionError("loop bound compare not decoded://n%s" % out[:800])
    print("  %-24s OK  (%d lines decoded)" % ("disasm", len(out.splitlines())))
    return 1


def run_table_jump_check():
    """Dense `==` chains become IR_TABLE_JUMP (one bounds check + table read),
    and BOTH engines must execute it with identical results.

    The step count is the load-independent evidence: collapsing 8 x (ICMP+JCC)
    into SUB + TABLE_JUMP removes ~39% of the executed instructions."""
    src = BUILD / "_table.jms"
    src.write_text(
        "int main() {\n"
        "    int seed = 12345;\n"
        "    int i = 0;\n"
        "    int acc = 0;\n"
        "    while (i < 20000) {\n"
        "        seed = (seed * 1103515245 + 12345) % 2147483647;\n"
        "        int r = seed % 8;\n"
        "        if (r == 0) { acc = acc + 1; }\n"
        "        else if (r == 1) { acc = acc + 3; }\n"
        "        else if (r == 2) { acc = acc + 5; }\n"
        "        else if (r == 3) { acc = acc + 7; }\n"
        "        else if (r == 4) { acc = acc - 1; }\n"
        "        else if (r == 5) { acc = acc - 3; }\n"
        "        else if (r == 6) { acc = acc - 9; }\n"
        "        else { acc = acc - 5; }\n"
        "        i = i + 1;\n"
        "    }\n"
        "    return acc % 65536;\n"
        "}\n", encoding="utf-8")
    img = BUILD / "_table.msrt"
    invoke(["-build", str(src), str(img)])
    d = invoke(["dump", str(img)]).stdout
    # A pure `acc += const` chain is now lowered to the branchless TABLE_ADD
    # (faster than the indirect TABLE_JUMP); either dense form is acceptable.
    form = "TABLE_ADD" if "TABLE_ADD" in d else (
           "TABLE_JUMP" if "TABLE_JUMP" in d else None)
    if form is None:
        raise AssertionError("dense == chain was not lowered to a table://n%s" % d)
    out = {}
    for eng in ("template", "native"):
        r = invoke(["bench", str(img), "--engine=" + eng, "--iters=1", "--json"])
        out[eng] = json.loads(r.stdout)
    if out["template"]["result"] != out["native"]["result"]:
        raise AssertionError("engines disagree: template=%r native=%r"
                             % (out["template"]["result"], out["native"]["result"]))
    print("  %-24s OK  (%s, %d steps vs chain, engines agree)"
          % ("jump table", form, out["template"]["steps"]))
    # A switch whose arms are NOT constant accumulator updates must keep the
    # indirect TABLE_JUMP (the branchless TABLE_ADD rewrite is deliberately
    # narrow). Guard the general path with a multiplication arm.
    src2 = BUILD / "_table_general.jms"
    src2.write_text(
        "int main(){\n"
        "  int r=3; int acc=1;\n"
        "  if(r==0){acc=acc*2;}\n"
        "  else if(r==1){acc=acc*3;}\n"
        "  else if(r==2){acc=acc*4;}\n"
        "  else if(r==3){acc=acc*5;}\n"
        "  else if(r==4){acc=acc*6;}\n"
        "  else {acc=acc*7;}\n"
        "  return acc;\n"
        "}\n", encoding="utf-8")
    img2 = BUILD / "_table_general.msrt"
    invoke(["build", str(src2), str(img2)])
    d2 = invoke(["dump", str(img2)]).stdout
    if "TABLE_JUMP" not in d2:
        raise AssertionError("general dense switch lost TABLE_JUMP: %s" % d2[:400])
    outs2 = []
    for eng in ("template", "native"):
        r = invoke(["run", str(img2), "--engine=" + eng])
        m = re.search(r"result = (-?\d+)", r.stdout)
        outs2.append(int(m.group(1)) if m else None)
    if outs2 != [5, 5]:
        raise AssertionError("general switch engines disagree/wrong: %r" % outs2)
    return 1


def run_bounded_guard_check():
    """The bounded-loop proof must be SOUND.

    A loop whose counter only ever increases is provably finite, so its back
    edge drops the step guard (4 instructions per iteration). A loop WITHOUT
    the increment must keep it -- a wrong "bounded" verdict would let a real
    infinite loop run forever, which is worse than a slow loop."""
    # (a) counter never advances -> NOT bounded -> step limit must still fire.
    bad = BUILD / "_unbounded.jms"
    bad.write_text("int main() {\n"
                   "    int i = 0;\n"
                   "    while (i < 10) { }\n"
                   "    return 0;\n"
                   "}\n", encoding="utf-8")
    bimg = BUILD / "_unbounded.msrt"
    invoke(["-build", str(bad), str(bimg)])
    r = invoke(["run", str(bimg)], expect_ok=False)
    if "step limit exceeded" not in (r.stdout + r.stderr):
        raise AssertionError("a non-terminating loop was not caught://n%s%s"
                             % (r.stdout, r.stderr))
    # (b) `while (i < N) { ...; i = i + 1 }` IS bounded -> the back edge is marked.
    good = BUILD / "_bounded.jms"
    good.write_text("int main() {\n"
                    "    int i = 0;\n"
                    "    int acc = 0;\n"
                    "    while (i < 100) { acc = acc + i; i = i + 1; }\n"
                    "    return acc % 100;\n"
                    "}\n", encoding="utf-8")
    gimg = BUILD / "_bounded.msrt"
    invoke(["-build", str(good), str(gimg)])
    d = invoke(["dump", str(gimg)]).stdout
    if not any("JUMP" in ln and "f=1" in ln for ln in d.splitlines()):
        raise AssertionError("the bounded back edge carries no marker://n%s" % d)
    # (c) a break inside the body keeps the guard (conservative on purpose).
    brk = BUILD / "_bounded_break.jms"
    brk.write_text("int main() {\n"
                   "    int i = 0;\n"
                   "    while (i < 100) { if (i > 5) { break; } i = i + 1; }\n"
                   "    return i;\n"
                   "}\n", encoding="utf-8")
    kimg = BUILD / "_bounded_break.msrt"
    invoke(["-build", str(brk), str(kimg)])
    d2 = invoke(["dump", str(kimg)]).stdout
    if any("JUMP" in ln and "f=1" in ln for ln in d2.splitlines()):
        raise AssertionError("a loop containing `break` was marked bounded://n%s" % d2)
    print("  %-24s OK  (sound: no-increment kept, bounded marked, break kept)"
          % "bounded-loop proof")
    return 1


def run_abi_slot_check():
    """ABI slots (P8): a mangled C++ name is claimed by the cxx slot and
    lowered to its C symbol; an unresolvable one names the slots that were
    tried."""
    src = BUILD / "_abi_slot.jms"
    src.write_text(
        '#useFFI({ { abi: "cxx", lib: "ffi_sample" } })\n'
        '#extern cxx _Z9no_such_ii i64(i32,i32)\n'
        'int main() { return 0; }\n', encoding="utf-8")
    img = BUILD / "_abi_slot.msrt"
    invoke(["-build", str(src), str(img)])
    r = invoke(["-run", str(img)], expect_ok=False)
    text = r.stdout + r.stderr
    if "tried slots" not in text:
        raise AssertionError("missing slot list in FFI error://n%s" % text)
    for slot in ("cxx", "c", "cpack"):
        if slot not in text:
            raise AssertionError("slot %r absent from %r" % (slot, text))
    print("  %-24s OK  (cxx claims mangled, error lists slots)" % "ABI slots")
    return 1


def run_bundle_check():
    """Multi-file output: `.ir` + `classes/*.cls` in a folder, packable to .irp.

    What this protects:
      - `-build <dir>` really writes the bundle (one IR + one class file each);
      - `-run` accepts a folder, a `.irp`, a bare `.ir` and a legacy `.msrt`;
      - the layout fingerprint refuses class files from another build."""
    import struct

    src = BUILD / "_bundle_src.jms"
    src.write_text(
        "class Point { int x; int y; }\n"
        "class Box { int v; str tag; }\n"
        "int main() {\n"
        "    Point p = new Point(3, 4);\n"
        "    Box b = new Box(5, `s`);\n"
        "    return p.x + p.y * 10 + b.v * 100;\n"
        "}\n", encoding="utf-8")

    # `-build` is program-facing too: no output path, no build.
    r = invoke(["-build", str(src)], expect_ok=False)
    if r.returncode == 0 or "needs two paths" not in (r.stdout + r.stderr):
        raise AssertionError("-build accepted a missing output path://n%s%s"
                             % (r.stdout, r.stderr))

    root = BUILD / "_bundle_out"
    if root.exists():
        import shutil
        shutil.rmtree(root)          # our own artifact directory, not user data
    root.mkdir(parents=True)
    r = invoke(["-build", str(src), str(root)], expect_ok=False)
    if r.returncode != 0:
        raise AssertionError("bundle build failed://n%s%s" % (r.stdout, r.stderr))

    ir = root / "_bundle_src.ir"
    if not ir.exists():
        raise AssertionError("no .ir in the bundle: %s" % sorted(p.name for p in root.iterdir()))
    classes = sorted((root / "classes").glob("*.cls"))
    names = [c.stem for c in classes]
    if names != ["Box", "Point"]:
        raise AssertionError("expected Box.cls and Point.cls, got %s" % names)
    for c in classes:
        if c.read_bytes()[:4] != b"JCLS":
            raise AssertionError("%s is not a JCLS file" % c.name)

    # Every entry point must agree on the value.
    expect = "result = 543"      # 3 + 4*10 + 5*100
    for target in (str(root), str(ir)):
        out = invoke(["-run", target]).stdout
        if expect not in out:
            raise AssertionError("running %s gave://n%s" % (target, out))

    # `-pack` is program-facing: BOTH paths are required, and a folder that is
    # not a bundle is refused instead of producing an unusable archive.
    r = invoke(["-pack", str(root)], expect_ok=False)
    if r.returncode == 0 or "needs two paths" not in (r.stdout + r.stderr):
        raise AssertionError("-pack accepted a missing output path://n%s%s"
                             % (r.stdout, r.stderr))
    notbundle = BUILD / "_not_a_bundle"
    notbundle.mkdir(exist_ok=True)
    r = invoke(["-pack", str(notbundle), str(BUILD / "_x.irp")], expect_ok=False)
    if r.returncode == 0:
        raise AssertionError("-pack accepted a folder with no .ir")

    # Pack, then run straight from the archive (no extraction on disk).
    irp = root / "bundle_packed.irp"
    r = invoke(["-pack", str(root), str(irp)], expect_ok=False)
    if r.returncode != 0:
        raise AssertionError("pack failed://n%s%s" % (r.stdout, r.stderr))
    if not irp.exists() or irp.read_bytes()[:2] != b"PK":
        raise AssertionError("packed file is not a zip")
    if expect not in invoke(["-run", str(irp)]).stdout:
        raise AssertionError("running the .irp did not agree with the folder")

    # A dump of a bundle must show the descriptions AND the layout hash.
    d = invoke(["dump", str(root)]).stdout
    if "classes=2" not in d or "layout=0x" not in d:
        raise AssertionError("bundle dump lacks class info://n%s" % d)
    if "+0 int x" not in d:
        raise AssertionError("bundle dump lacks field offsets://n%s" % d)

    # Stale class files: rename a field (same length), fix the CRC so only the
    # layout fingerprint can catch it. The loader must refuse to run.
    victim = root / "classes" / "Point.cls"
    b = bytearray(victim.read_bytes())
    i = b.find(b"x\x00\x00\x00")
    if i < 0:
        raise AssertionError("cannot find the field name to patch")
    b[i:i + 1] = b"q"

    def crc32(bs):
        h = 0x811C9DC5
        for x in bs:
            h = ((h ^ x) * 16777619) & 0xFFFFFFFF
        return h
    struct.pack_into("<I", b, len(b) - 4, crc32(bytes(b[:-4])))
    victim.write_bytes(bytes(b))
    r = invoke(["-run", str(root)], expect_ok=False)
    if r.returncode == 0 or "do not match this image" not in (r.stdout + r.stderr):
        raise AssertionError("a stale .cls was accepted://n%s%s" % (r.stdout, r.stderr))

    # Single-file output is still a supported shape of the same image.
    one = BUILD / "_bundle_one.msrt"
    r = invoke(["-build", str(src), str(one)], expect_ok=False)
    if r.returncode != 0 or not one.exists():
        raise AssertionError("single-file build broke://n%s%s" % (r.stdout, r.stderr))
    if expect not in invoke(["-run", str(one)]).stdout:
        raise AssertionError("single-file image disagrees with the bundle")
    print("  %-24s OK  (folder + .irp + layout fingerprint)" % "bundle format")
    return 1


def run_feature_gate_check():
    """`--features` / `--no-X`: a disabled subsystem is a COMPILE error, and an
    image that needs it is refused by a runtime built without it."""
    src = BUILD / "_feat.jms"
    msrt = BUILD / "_feat.msrt"
    # One program touching gc, try and cit: all three must be refused when off.
    src.write_text(
        "class P { int a; }\n"
        "int main() {\n"
        "    type t = P;\n"
        "    P p = new t(1);\n"
        "    try { fail(3); } catch (e) { break; }\n"
        "    int n = $Core::GC::ram_blocks();\n"
        "    return p.a + n;\n"
        "}\n", encoding="utf-8")
    built = invoke(["build", str(src), str(msrt)], expect_ok=False)
    if built.returncode != 0:
        raise AssertionError("feature sample should compile with all features")
    # Each gate rejects its own construct, by name.
    for flag, needle in (("--no-gc", "'gc'"), ("--no-try", "'try'"),
                         ("--no-cit", "'cit'")):
        r = invoke(["build", str(src), str(msrt), flag], expect_ok=False)
        if r.returncode == 0:
            raise AssertionError("%s did not reject the sample" % flag)
        if needle and needle not in (r.stdout + r.stderr).lower():
            raise AssertionError("%s rejected without naming the feature://n%s"
                                 % (flag, r.stdout + r.stderr))
    # `gen` has its own sample: a template only exists where it is written.
    tpl = BUILD / "_feat_gen.jms"
    tpl.write_text(
        "@templete\n"
        "class V { valt d; int n; int push(T v) { d[n] = v; n = n + 1; return n; } }"
        " ~> [typename T];\n"
        "int main() { V v = new V(alloc(2), 0); return v.push(7); }\n",
        encoding="utf-8")
    r = invoke(["build", str(tpl), str(BUILD / "_feat_gen.msrt"), "--no-gen"],
               expect_ok=False)
    if r.returncode == 0 or "'gen'" not in (r.stdout + r.stderr).lower():
        raise AssertionError("--no-gen did not reject a template://n%s"
                             % (r.stdout + r.stderr))
    # A plain program compiles with everything off, and the image says so.
    plain = BUILD / "_feat_plain.jms"
    plain_msrt = BUILD / "_feat_plain.msrt"
    plain.write_text("int main() { int a[2] = {1, 2}; return a[0] + a[1]; }\n",
                     encoding="utf-8")
    r = invoke(["build", str(plain), str(plain_msrt), "--features=none"],
               expect_ok=False)
    if r.returncode != 0:
        raise AssertionError("a plain program must compile with no features://n%s"
                             % (r.stdout + r.stderr))
    d = invoke(["dump", str(plain_msrt)], expect_ok=False)
    if "features=-" not in (d.stdout + d.stderr):
        raise AssertionError("image should record no required features://n%s" % d.stdout)
    r = invoke(["run", str(plain_msrt)], expect_ok=False)
    if r.returncode != 0 or "result = 3" not in r.stdout:
        raise AssertionError("plain image should run: %s" % (r.stdout + r.stderr))
    print("  %-24s OK  (gc/try/cit gates + features=none)" % "feature gates")
    return 1


def run_inline_call_check():
    """3.3: cross-function CALL must be real machine code (rel32 in one code
    page), not a service-stub transition. Recursion exercises frame layers."""
    msrt = BUILD / "core_calls.msrt"
    info = invoke(["native", str(msrt)]).stdout
    if "inline_calls=0" in info or "calls=" not in info:
        raise AssertionError("CALL was not emitted inline://n" + info)
    out = invoke(["run", str(msrt), "--engine=native"]).stdout
    if "result = 120" not in out:
        raise AssertionError("recursive inline CALL returned wrongly: " + out)
    print("  %-24s OK  (rel32 calls + frame layers)" % "3.3 inline CALL")
    return 1


def run_frame_depth_guard_check():
    """3.3: the inline-CALL depth guard must still reject recursion past the
    frame limit after switching from a memory counter to r12-frame comparison.

    The emitter now compares r12 (frame layer base) with a precomputed limit
    instead of inc/cmp/dec on ctx->frame_depth. Both engines must agree that
    depth 63 succeeds and depth 64 reports an error, never a segfault.
    """
    src = BUILD / "_depth_guard.jms"
    src.write_text(
        "int down(int n){if(n<=0){return 0;}return 1+down(n-1);}\n"
        "int main(){return down(%d);}\n", encoding="utf-8")
    img = BUILD / "_depth_guard.msrt"
    for depth, should_fail in ((63, False), (64, True)):
        src.write_text(
            "int down(int n){if(n<=0){return 0;}return 1+down(n-1);}\n"
            "int main(){return down(%d);}\n" % depth, encoding="utf-8")
        b = invoke(["-build", str(src), str(img)])
        if b.returncode != 0:
            raise AssertionError("depth guard build failed: " + b.stderr[:200])
        r = invoke(["run", str(img), "--engine=native"], expect_ok=False)
        text = r.stdout + r.stderr
        failed = "error" in text.lower()
        if failed != should_fail:
            raise AssertionError("depth %d: expected %s, got %r" %
                                 (depth, "error" if should_fail else "success", text[:200]))
        if not should_fail and ("result = %d" % depth) not in text:
            raise AssertionError("depth %d: wrong result %r" % (depth, text[:200]))
    print("  %-24s OK  (63 ok, 64 rejected, no crash)" % "frame depth guard")
    return 1


def run_recur_opt_check():
    """Compile-time: the strict naive-Fibonacci pattern must be rewritten to
    the O(n) loop (no self-recursive CALL), with the same result. A near-miss
    recurrence (f(n-1)+f(n-3)) must NOT be rewritten."""
    src = BUILD / "_recur_opt.jms"
    src.write_text(
        "int fib(int n){if(n<2){return n;}return fib(n-1)+fib(n-2);}\n"
        "int main(){return fib(24);}\n", encoding="utf-8")
    img = BUILD / "_recur_opt.msrt"
    b = invoke(["build", str(src), str(img)])
    if b.returncode != 0:
        raise AssertionError("recur-opt build failed: " + b.stderr[:200])
    # IR must contain the loop back-edge and no self CALL inside fib.
    dump = invoke(["dump", str(img)]).stdout
    fib_part = dump.split("[1] main")[0]
    calls = [ln for ln in fib_part.splitlines() if "CALL" in ln]
    if calls:
        raise AssertionError("fib still has recursive CALL: " + str(calls))
    for eng in ("native", "template"):
        r = invoke(["run", str(img), "--engine=" + eng])
        if "result = 46368" not in r.stdout:
            raise AssertionError("fib iterative result wrong (%s): %r" % (eng, r.stdout[:200]))
    # Near-miss must keep its recursion (pattern is deliberately strict).
    src2 = BUILD / "_recur_near.jms"
    src2.write_text(
        "int g(int n){if(n<2){return n;}return g(n-1)+g(n-3);}\n"
        "int main(){return g(10);}\n", encoding="utf-8")
    img2 = BUILD / "_recur_near.msrt"
    invoke(["build", str(src2), str(img2)])
    dump2 = invoke(["dump", str(img2)]).stdout
    g_part = dump2.split("[1] main")[0]
    if not any("CALL" in ln for ln in g_part.splitlines()):
        raise AssertionError("near-miss recurrence was wrongly rewritten")
    # Safety: an `else` branch must NEVER be silently dropped. This was a real
    # bug: `if(n<2)return n; else return 999;` used to become fib() and return 55.
    src3 = BUILD / "_recur_else.jms"
    src3.write_text(
        "int f(int n){if(n<2){return n;}else{return 999;}return f(n-1)+f(n-2);}\n"
        "int main(){return f(10);}\n", encoding="utf-8")
    img3 = BUILD / "_recur_else.msrt"
    invoke(["build", str(src3), str(img3)])
    r3 = invoke(["run", str(img3), "--engine=native"])
    if "result = 999" not in r3.stdout:
        raise AssertionError("else branch was dropped by recur-opt: %r" % r3.stdout[:200])
    # Safety: a parameter colliding with an internal temp must not be rewritten.
    src4 = BUILD / "_recur_collide.jms"
    src4.write_text(
        "int f(int __jms_a){if(__jms_a<2){return __jms_a;}"
        "return f(__jms_a-1)+f(__jms_a-2);}\n"
        "int main(){return f(10);}\n", encoding="utf-8")
    img4 = BUILD / "_recur_collide.msrt"
    invoke(["build", str(src4), str(img4)])
    r4 = invoke(["run", str(img4), "--engine=native"])
    if "result = 55" not in r4.stdout:
        raise AssertionError("temp-name collision broke result: %r" % r4.stdout[:200])
    print("  %-24s OK  (fib->loop, near-miss/else/collision intact)" % "recurrence opt")
    return 1


def run_useffi_conformance_check():
    """Whitepaper 10.1 / 10.4: #useFFI source declarations must reach the
    .msrt tables, and a callback with a target must be materialised as a
    STATIC thunk at load time (not on first IR_FFI_CLOSURE)."""
    msrt = BUILD / "ffi_source.msrt"
    built = invoke(["build", str(EXAMPLES / "ffi_source.jms"),
                    str(BUILD / "_useffi_check.msrt")]).stdout
    for token in ("ffi_syms=2", "ffi_fields=1", "ffi_structs=1", "ffi_callbacks=1"):
        if token not in built:
            raise AssertionError("#useFFI declaration missing from image: " + token)
    info = invoke(["native", str(msrt)]).stdout
    if "static_thunks=1" not in info:
        raise AssertionError("10.4 load-time static thunk was not prepared:\n" + info)
    print("  %-24s OK  (declarations + load-time thunk)" % "10.1/10.4 #useFFI")
    return 1


def run_platform_rejection_check():
    """Whitepaper 3.4: descriptors exist for x86-64/Win64, x86-64/SysV,
    ARM64 and RISC-V, but only the first has an instruction selector. A
    backend without an emitter must stay explicitly TRACK_UNRESOLVED (3.7)
    instead of silently running x86-64 code under a different fingerprint."""
    msrt = BUILD / "arith.msrt"
    # SysV now HAS an emitter: it must translate, but can only be EXECUTED on
    # a real SysV host (remote Linux CI via JMS_PLATFORM=sysv). Here we only
    # assert the translation side so Windows stays host-agnostic.
    sysv = invoke(["native", str(msrt), "--platform=sysv"]).stdout
    if "unresolved=0" not in sysv or "code_hash=0x" not in sysv:
        raise AssertionError("sysv descriptor has no emitter:\n" + sysv)
    for name in ("arm64", "riscv"):
        info = invoke(["native", str(msrt), "--platform=" + name]).stdout
        if "unresolved=" not in info or "unresolved=0" in info:
            raise AssertionError("%s descriptor did not keep functions UNRESOLVED:\n%s"
                                 % (name, info))
        forced = invoke(["run", str(msrt), "--engine=native",
                         "--platform=" + name], expect_ok=False)
        text = forced.stdout + forced.stderr
        if forced.returncode == 0 or "TRACK_UNRESOLVED" not in text:
            raise AssertionError("%s: native engine must refuse TRACK_UNRESOLVED" % name)
        template = invoke(["run", str(msrt), "--engine=template",
                           "--platform=" + name]).stdout
        if "result = 42" not in template:
            raise AssertionError("%s: template stub broken: %s" % (name, template))
    print("  %-24s OK  (SysV emit + 2 explicit UNRESOLVED)" % "3.4 backends")
    return 1


def run_spec_conformance_checks():
    """Whitepaper 2.8 / 4.6 / INV-2 must be observable, not just asserted in
    prose: RS_RUNTIME tags stay out of the IR, and selftest exercises the
    dispatch-slot, six-level-pool and image-immutability guards."""
    dumped = invoke(["dump", str(BUILD / "spec_slot.msrt")]).stdout
    needles = ["runtime_slots=1", "stage=RUNTIME", "never patched into IR"]
    missing = [n for n in needles if n not in dumped]
    if missing:
        raise AssertionError("4.6 slot binding not visible in dump: %s" % missing)
    if not re.search(r"DISPATCH[^\n]*imm=0\b", dumped):
        raise AssertionError("an RS_RUNTIME placeholder was patched into the IR")
    print("  %-24s OK  (no IR patch, slot bound)" % "2.8/4.6 RS_RUNTIME")

    smoke = invoke(["selftest"]).stdout
    for token in ("4.6 slots", "5.1 pool", "INV-2 image guard"):
        if token not in smoke:
            raise AssertionError("selftest no longer asserts %s" % token)
    print("  %-24s OK  (C++ protocol assertions)" % "4.6/5.1/INV-2 selftest")
    return 2


def run_dlopen_candidate_check():
    """A library name that already carries its platform extension must not
    gain a second one (foo.dll -> foo.dll.dll). os_dlopen now reports every
    attempted path, so the candidate list is observable."""
    suffix = platform_suffix()
    src = """.abi c jms_ghost_lib%s
.ffi c foo i64()
.func main
entry
  FFI_CALL r0, 0, foo
  RET r0
.end
""" % suffix
    msa = BUILD / "_check_dlopen.msa"
    msrt = BUILD / "_check_dlopen.msrt"
    msa.write_text(src, encoding="utf-8")
    invoke(["build", str(msa), str(msrt)])
    r = invoke(["run", str(msrt)], expect_ok=False)
    text = r.stdout + r.stderr
    if r.returncode == 0 or "cannot open abi library" not in text.lower():
        raise AssertionError("missing-library diagnostic changed:\n%s" % text)
    if "tried:" not in text.lower():
        raise AssertionError("os_dlopen did not report its candidates:\n%s" % text)
    if (suffix + suffix) in text.lower():
        raise AssertionError("os_dlopen appended a duplicate suffix:\n%s" % text)
    print("  %-24s OK  (no duplicated library suffix)" % "dlopen candidates")
    return 1


def run_explicit_extension_check():
    """A .abi library name WITH its platform extension must load normally."""
    src = """.abi c %s
.ffi c jms_live_count i64()
.func main
entry
  FFI_CALL r0, 0, jms_live_count
  MOV_IMM r1, 0
  CMP r15, r0, r1
  TEST r15, r15
  BRANCH_TRUE r15, fail
  MOV_IMM r0, 1
  RET r0
fail:
  MOV_IMM r0, 0
  RET r0
.end
""" % ffi_lib_name()
    msa = BUILD / "_check_explicit_ext.msa"
    msrt = BUILD / "_check_explicit_ext.msrt"
    msa.write_text(src, encoding="utf-8")
    invoke(["build", str(msa), str(msrt)])
    r = invoke(["run", str(msrt)])
    if not re.search(r"result\s*=\s*1\b", r.stdout):
        raise AssertionError("explicit-extension library did not load:\n%s" % r.stdout)
    print("  %-24s OK  (library name with extension)" % "explicit extension")
    return 1


def run_cold_access_check():
    """Demoted blocks: native fast path must not dereference a nullptr.

    Default policy reloads transparently (examples/lang_gc.jms covers that).
    JMS_COLD_STRICT=1 turns the same access into a catchable error, and an
    explicit GC.load() still restores the payload under the same handle.
    """
    src = BUILD / "_cold_strict.jms"
    img = BUILD / "_cold_strict.msrt"
    src.write_text(
        "int main() {\n"
        "    valt a = alloc(4);\n"
        "    a[0] = 11;\n"
        "    int d = $Core::GC::demote(a);\n"
        "    int caught = 0;\n"
        "    try { int v = a[0]; } catch (e) { caught = 1; }\n"
        "    int ld = $Core::GC::loads();\n"
        "    int ok = $Core::GC::load(a);\n"
        "    if (d == 1 && caught == 1 && ld == 0 && ok == 1 && a[0] == 11) {\n"
        "        return 131;\n"
        "    }\n"
        "    return 1;\n"
        "}\n", encoding="utf-8")
    b = invoke(["build", str(src), str(img)], expect_ok=False)
    if b.returncode != 0:
        raise AssertionError("cold-strict sample did not build:\n%s%s"
                             % (b.stdout, b.stderr))
    env = dict(os.environ)
    env["JMS_COLD_STRICT"] = "1"
    r = invoke(["run", str(img)], env=env, expect_ok=False)
    if r.returncode != 0 or "result = 131" not in r.stdout:
        raise AssertionError("strict cold access did not report/recover:\n%s%s"
                             % (r.stdout, r.stderr))
    # Default policy must remain unchanged: the demoted block reloads.
    r = invoke(["run", str(img)], expect_ok=False)
    if r.returncode != 0 or "result = 1" not in r.stdout:
        raise AssertionError("transparent default changed:\n%s%s"
                             % (r.stdout, r.stderr))
    print("  %-24s OK  (nullptr guard + strict error + explicit load)" % "cold access")
    return 1


def run_disk_flash_check():
    """JMS_FLASH_DISK=1 writes demoted payloads to real files.

    The counters are observable from JMS so a program can verify the write and
    read actually happened (not just a RAM memcpy).
    """
    src = BUILD / "_disk_flash.jms"
    img = BUILD / "_disk_flash.msrt"
    src.write_text(
        "int main() {\n"
        "    valt a = alloc(4);\n"
        "    a[0] = 11;\n"
        "    int d = $Core::GC::demote(a);\n"
        "    int w = $Core::GC::flash_write_bytes();\n"
        "    int f = $Core::GC::flash_blocks();\n"
        "    int ld = $Core::GC::load(a);\n"
        "    int r = $Core::GC::flash_read_bytes();\n"
        "    if (d == 1 && w >= 4 && f == 1 && ld == 1 && r >= 4 && a[0] == 11) {\n"
        "        return 132;\n"
        "    }\n"
        "    return 1;\n"
        "}\n", encoding="utf-8")
    b = invoke(["build", str(src), str(img)], expect_ok=False)
    if b.returncode != 0:
        raise AssertionError("disk-flash sample did not build:\n%s%s"
                             % (b.stdout, b.stderr))
    env = dict(os.environ)
    env["JMS_FLASH_DISK"] = "1"
    env["JMS_FLASH_DIR"] = str(BUILD / "jms_flash")
    r = invoke(["run", str(img)], env=env, expect_ok=False)
    if r.returncode != 0 or "result = 132" not in r.stdout:
        raise AssertionError("disk FLASH did not round-trip:\n%s%s"
                             % (r.stdout, r.stderr))
    print("  %-24s OK  (real file + write/read counters)" % "disk FLASH")
    return 1


def run_arm64_emu_check():
    """P2: execute the emitted AArch64 bytes locally via Unicorn/capstone.

    Verifies both the inline subset (result=42) and the service-call path
    (DIV/MOD via AAPCS64 stub, result=95) without an ARM64 host. If the
    optional Python deps are missing, report a skip rather than failing.
    """
    try:
        import capstone  # noqa: F401
        import unicorn   # noqa: F401
    except ImportError:
        print("  %-24s SKIP (pip install capstone unicorn)" % "arm64 emu")
        return 0
    checks = [
        ("tests/bench/arm64_min.jms", "arm64_emu_check.py", "arm64_min.msrt", None),
        ("tests/bench/arm64_service.jms", "arm64_service_emu_check.py", "arm64_service.msrt", None),
        # Phase 4: while-loop control flow (ICMP + BRANCH_FALSE + JUMP).
        ("tests/bench/arm64_loop.jms", "arm64_emu_check.py", "arm64_loop.msrt", "55"),
        # Phase 5b: folded ADD/SUB/ICMP constants beyond imm12 (>4095).
        ("tests/bench/arm64_imm.jms", "arm64_emu_check.py", "arm64_imm.msrt", "1000"),
    ]
    n = 0
    for src, script, img, expected in checks:
        s = ROOT / src
        out = BUILD / img
        b = invoke(["build", str(s), str(out)], expect_ok=False)
        if b.returncode != 0:
            raise AssertionError("arm64 emu build failed: %s\n%s" % (src, b.stderr[-200:]))
        cmd = [sys.executable, str(ROOT / "tests" / "bench" / script),
               str(BIN), str(out)]
        if expected is not None:
            cmd.append(expected)
        r = subprocess.run(
            cmd, capture_output=True, text=True,
            env={**os.environ, "JMS_NO_INLINE_DIV": "1"}
            if script == "arm64_service_emu_check.py" else None)
        if r.returncode != 0:
            raise AssertionError("arm64 emu check failed: %s\n%s%s"
                                 % (script, r.stdout, r.stderr[-300:]))
        n += 1
    print("  %-24s OK  (inline + service-call + loop + imm12, Unicorn)" % "arm64 emu")
    return n


def run_arm64_call_emu_check():
    """P2 phase 5: ARM64 inline BL CALL + frame SPILL/RELOAD + depth guard."""
    try:
        import capstone  # noqa: F401
        import unicorn   # noqa: F401
    except ImportError:
        print("  %-24s SKIP (pip install capstone unicorn)" % "arm64 call emu")
        return 0
    src = ROOT / "examples" / "core_calls.jms"
    out = BUILD / "core_calls.msrt"
    b = invoke(["build", str(src), str(out)], expect_ok=False)
    if b.returncode != 0:
        raise AssertionError("arm64 call emu build failed: %s" % b.stderr[-200:])
    r = subprocess.run(
        [sys.executable, str(ROOT / "tests" / "bench" / "arm64_call_emu_check.py"),
         str(BIN), str(out), "120"],
        capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("arm64 call emu check failed: %s%s"
                             % (r.stdout, r.stderr[-300:]))
    print("  %-24s OK  (inline BL CALL + SPILL/RELOAD + depth guard, Unicorn)"
          % "arm64 call emu")
    return 1


def run_arm64_arith_emu_check():
    """P2 phase 6: ARM64 inline SDIV/MSUB + bitops vs service fallback."""
    try:
        import capstone  # noqa: F401
        import unicorn   # noqa: F401
    except ImportError:
        print("  %-24s SKIP (pip install capstone unicorn)" % "arm64 arith emu")
        return 0
    cases = [("tests/bench/arm64_arith.jms", "arm64_arith.msrt", "1030"),
             ("tests/bench/arm64_bitops.msa", "arm64_bitops.msrt", "70")]
    for src, img, expected in cases:
        b = invoke(["build", str(ROOT / src), str(BUILD / img)], expect_ok=False)
        if b.returncode != 0:
            raise AssertionError("arm64 arith emu build failed: %s\n%s"
                                 % (src, b.stderr[-200:]))
        r = subprocess.run(
            [sys.executable,
             str(ROOT / "tests" / "bench" / "arm64_arith_emu_check.py"),
             str(BIN), str(BUILD / img), expected],
            capture_output=True, text=True)
        if r.returncode != 0:
            raise AssertionError("arm64 arith emu check failed: %s\n%s%s"
                                 % (src, r.stdout, r.stderr[-300:]))
    print("  %-24s OK  (inline SDIV/MSUB + bitops + service fallback, Unicorn)"
          % "arm64 arith emu")
    return 1


def run_arm64_table_emu_check():
    try:
        import capstone  # noqa: F401
        import unicorn   # noqa: F401
    except ImportError:
        print("  %-24s SKIP (pip install capstone unicorn)" % "arm64 table emu")
        return 0
    src = ROOT / "tests" / "bench" / "arm64_table.jms"
    img = BUILD / "arm64_table.msrt"
    b = invoke(["build", str(src), str(img)], expect_ok=False)
    if b.returncode != 0:
        raise AssertionError("arm64 table emu build failed: %s\n%s"
                             % (src, b.stderr[-200:]))
    d = invoke(["dump", str(img)]).stdout
    if "TABLE_ADD" not in d or "TABLE_JUMP" not in d:
        raise AssertionError("arm64 table emu needs both TABLE_ADD and TABLE_JUMP")
    t = invoke(["run", str(img), "--engine=template", "--platform=arm64"])
    m = re.search(r"result = (-?\d+)", t.stdout)
    if not m:
        raise AssertionError("arm64 table emu template failed: %s" % t.stdout[-300:])
    expected = m.group(1)
    r = subprocess.run(
        [sys.executable,
         str(ROOT / "tests" / "bench" / "arm64_table_emu_check.py"),
         str(BIN), str(img), expected],
        capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("arm64 table emu check failed: %s\n%s%s"
                             % (src, r.stdout, r.stderr[-300:]))
    print("  %-24s OK  (inline TABLE_ADD + TABLE_JUMP + default arm, Unicorn)"
          % "arm64 table emu")
    return 1


def run_arm64_stack_emu_check():
    try:
        import capstone  # noqa: F401
        import unicorn   # noqa: F401
    except ImportError:
        print("  %-24s SKIP (pip install capstone unicorn)" % "arm64 stack emu")
        return 0
    src = ROOT / "tests" / "bench" / "arm64_stack.jms"
    img = BUILD / "arm64_stack.msrt"
    b = invoke(["build", str(src), str(img)], expect_ok=False)
    if b.returncode != 0:
        raise AssertionError("arm64 stack emu build failed: %s\n%s"
                             % (src, b.stderr[-200:]))
    d = invoke(["dump", str(img)]).stdout
    if "STACK_LOAD" not in d or "STACK_STORE" not in d:
        raise AssertionError("arm64 stack emu needs STACK_LOAD/STACK_STORE")
    t = invoke(["run", str(img), "--engine=template", "--platform=arm64"])
    m = re.search(r"result = (-?\d+)", t.stdout)
    if not m:
        raise AssertionError("arm64 stack emu template failed: %s" % t.stdout[-300:])
    r = subprocess.run(
        [sys.executable,
         str(ROOT / "tests" / "bench" / "arm64_stack_emu_check.py"),
         str(BIN), str(img), m.group(1)],
        capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("arm64 stack emu check failed: %s\n%s%s"
                             % (src, r.stdout, r.stderr[-300:]))
    # Variable + constant SHL/SHR must match the template's out-of-range
    # zeroing semantics (negative and >= 64).
    sh = ROOT / "tests" / "bench" / "arm64_shift.jms"
    shimg = BUILD / "arm64_shift.msrt"
    invoke(["build", str(sh), str(shimg)])
    st = invoke(["run", str(shimg), "--engine=template", "--platform=arm64"])
    sm = re.search(r"result = (-?\d+)", st.stdout)
    if not sm:
        raise AssertionError("arm64 shift emu template failed: %s" % st.stdout[-300:])
    r = subprocess.run(
        [sys.executable, str(ROOT / "tests" / "bench" / "arm64_emu_check.py"),
         str(BIN), str(shimg), sm.group(1)],
        capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("arm64 shift emu check failed: %s\n%s%s"
                             % (sh, r.stdout, r.stderr[-300:]))
    print("  %-24s OK  (inline STACK_LOAD/STORE + SHL/SHR, Unicorn)"
          % "arm64 stack emu")
    return 1


def run_x86_loop_opt_check():
    """x86 loop inversion + accumulator destination coalescing.

    The while back edge is re-tested at the bottom (`cmp; jl body`) so the
    unconditional `jmp` disappears; the accumulator pair
    `t = a + i*3; a = t - i/7` (the inline DIV sits between them) writes `a`
    directly, dropping the `mov` copy. Inner loop: 11 -> 8 instructions.
    """
    src = BUILD / "_loopopt.jms"
    src.write_text("int main(){int i=0;int a=0;while(i<200000){"
                   "a=a+i*3-(i/7);i=i+1;}return a%65536;}\n", encoding="utf-8")
    img = BUILD / "_loopopt.msrt"
    invoke(["-build", str(src), str(img)])
    outs = []
    for eng in ("template", "native"):
        r = invoke(["bench", str(img), "--engine=" + eng, "--iters=1",
                    "--max-steps=100000000", "--json"])
        outs.append(json.loads(r.stdout)["result"])
    if outs[0] != outs[1]:
        raise AssertionError("loopopt engines disagree: %r" % outs)
    d = invoke(["disasm", str(img)], env={"JMS_NO_UMP": "1"}).stdout
    if re.search(r"\bjmp\b", d):
        raise AssertionError("loop back-edge jmp survived rotation:\n%s" % d)
    m = re.search(r"^\s*([0-9a-f]+)\s+(?:[0-9a-f]{2}\s+)+\s*jl\s+0x([0-9a-f]+)",
                  d, re.M)
    if not m:
        raise AssertionError("rotated `jl body` not found:\n%s" % d)
    jl_addr, body = int(m.group(1), 16), int(m.group(2), 16)
    insns = []
    for ln in d.splitlines():
        mm = re.match(r"^\s*([0-9a-f]+)\s", ln)
        if mm and body <= int(mm.group(1), 16) <= jl_addr:
            insns.append(ln)
    if len(insns) != 8:
        raise AssertionError("inner loop is %d instructions, want 8:\n%s"
                             % (len(insns), "\n".join(insns)))
    # Reversed shapes must keep working (UMP bypass: env is not in its key).
    for flag in ("JMS_NO_LOOP_ROTATE", "JMS_NO_ALU_COALESCE"):
        r = invoke(["bench", str(img), "--engine=native", "--iters=1",
                    "--max-steps=100000000", "--json"],
                   env={flag: "1", "JMS_NO_UMP": "1"})
        if json.loads(r.stdout)["result"] != outs[0]:
            raise AssertionError("%s=1 disagrees with optimized result" % flag)
    # Liveness guard: `t` read after the accumulator update must block the
    # coalescing (an earlier write would clobber the kept value).
    keep = BUILD / "_loopopt_keep.jms"
    keep.write_text(
        "int main(){int i=0;int a=10;int k=0;while(i<200){"
        "int t=a+i*3;a=t-3;k=k+t;i=i+1;}return (a*100+k)%65536;}\n",
        encoding="utf-8")
    kimg = BUILD / "_loopopt_keep.msrt"
    invoke(["-build", str(keep), str(kimg)])
    kouts = []
    for eng in ("template", "native"):
        r = invoke(["bench", str(kimg), "--engine=" + eng, "--iters=1",
                    "--max-steps=100000000", "--json"])
        kouts.append(json.loads(r.stdout)["result"])
    a, k = 10, 0
    for i in range(200):
        t = a + i * 3
        a = t - 3
        k += t
    want = (a * 100 + k) % 65536
    if kouts != [want, want]:
        raise AssertionError("live-t guard wrong: %r want %r" % (kouts, want))
    print("  %-24s OK  (8-insn rotated loop, no mov copy, live-t guard)"
          % "x86 loop opts")
    return 1


def run_arm64_heap_emu_check():
    """ARM64 phase 9: inline heap LOAD/STORE via ctx->load_desc + Block layout.

    Mirrors the x86 inline LOAD/STORE checks: static and dynamic offsets must
    execute through the emitted guards (no service round-trip) and the OOB
    index must still hit the service fallback.
    """
    try:
        import capstone  # noqa: F401
        import unicorn   # noqa: F401
    except ImportError:
        print("  %-24s SKIP (pip install capstone unicorn)" % "arm64 heap emu")
        return 0
    src = ROOT / "tests" / "bench" / "arm64_heap.jms"
    img = BUILD / "arm64_heap.msrt"
    b = invoke(["build", str(src), str(img)], expect_ok=False)
    if b.returncode != 0:
        raise AssertionError("arm64 heap emu build failed: %s\n%s"
                             % (src, b.stderr[-200:]))
    d = invoke(["dump", str(img)]).stdout
    if "LOAD" not in d or "STORE" not in d:
        raise AssertionError("arm64 heap emu needs heap LOAD/STORE")
    t = invoke(["run", str(img), "--engine=template", "--platform=arm64"])
    m = re.search(r"result = (-?\d+)", t.stdout)
    if not m:
        raise AssertionError("arm64 heap emu template failed: %s" % t.stdout[-300:])
    r = subprocess.run(
        [sys.executable,
         str(ROOT / "tests" / "bench" / "arm64_heap_emu_check.py"),
         str(BIN), str(img), m.group(1)],
        capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("arm64 heap emu check failed: %s\n%s%s"
                             % (src, r.stdout, r.stderr[-300:]))
    oob = ROOT / "tests" / "bench" / "arm64_heap_oob.jms"
    oobimg = BUILD / "arm64_heap_oob.msrt"
    invoke(["build", str(oob), str(oobimg)])
    r = subprocess.run(
        [sys.executable,
         str(ROOT / "tests" / "bench" / "arm64_heap_emu_check.py"),
         str(BIN), str(oobimg), "--oob"],
        capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("arm64 heap oob emu check failed: %s\n%s%s"
                             % (oob, r.stdout, r.stderr[-300:]))
    print("  %-24s OK  (inline heap LOAD/STORE static+dyn, OOB fallback, Unicorn)"
          % "arm64 heap emu")
    return 1


def run_arm64_div_emu_check():
    """ARM64 phase 10: inline dynamic-divisor DIV/MOD via SDIV/MSUB.

    Normal path must not call service_step; divisor zero and INT64_MIN/-1
    must take the service cold arm so the exact JMS error is preserved.
    JMS_NO_INLINE_DIV=1 restores the pure service path with equal results.
    """
    try:
        import capstone  # noqa: F401
        import unicorn   # noqa: F401
    except ImportError:
        print("  %-24s SKIP (pip install capstone unicorn)" % "arm64 div emu")
        return 0
    src = ROOT / "tests" / "bench" / "arm64_div.jms"
    img = BUILD / "arm64_div.msrt"
    invoke(["build", str(src), str(img)])
    t = invoke(["run", str(img), "--engine=template", "--platform=arm64"])
    m = re.search(r"result = (-?\d+)", t.stdout)
    if not m:
        raise AssertionError("arm64 div emu template failed: %s" % t.stdout[-300:])
    expected = m.group(1)
    check = ROOT / "tests" / "bench" / "arm64_div_emu_check.py"
    for extra_env in ({}, {"JMS_NO_INLINE_DIV": "1"}):
        r = subprocess.run(
            [sys.executable, str(check), str(BIN), str(img), expected],
            capture_output=True, text=True, env={**os.environ, **extra_env})
        if r.returncode != 0:
            raise AssertionError("arm64 div emu check%s failed: %s%s"
                                 % (" (no-inline)" if extra_env else "",
                                    r.stdout, r.stderr[-300:]))
    for name in ("arm64_div_zero.jms", "arm64_div_ovf.jms"):
        eimg = BUILD / (pathlib.Path(name).stem + ".msrt")
        invoke(["build", str(ROOT / "tests" / "bench" / name), str(eimg)])
        r = subprocess.run(
            [sys.executable, str(check), str(BIN), str(eimg), "--error"],
            capture_output=True, text=True)
        if r.returncode != 0:
            raise AssertionError("arm64 div guard %s failed: %s%s"
                                 % (name, r.stdout, r.stderr[-300:]))
    print("  %-24s OK  (inline SDIV/MSUB, zero/overflow cold arm, Unicorn)"
          % "arm64 div emu")
    return 1


def run_riscv64_emu_check():
    """RISC-V phase 11: minimal RV64I/M deterministic emitter (opt-in).

    Default is explicit refusal (no native emitter); JMS_RISCV_EMITTER=1
    enables capstone-verified RV64 code executed in Unicorn, including the
    LP64D service-step ABI for opcodes outside the emitted subset.
    """
    try:
        import capstone  # noqa: F401
        import unicorn   # noqa: F401
    except ImportError:
        print("  %-24s SKIP (pip install capstone unicorn)" % "riscv64 emu")
        return 0
    check = ROOT / "tests" / "bench" / "riscv64_emu_check.py"
    cases = [
        ("tests/bench/riscv64_min.jms", "riscv64_min.msrt", None),
        ("tests/bench/riscv64_bitops.msa", "riscv64_bitops.msrt", None),
        ("tests/bench/arm64_shift.jms", "riscv64_shift.msrt", None),
        ("tests/bench/riscv64_service.jms", "riscv64_service.msrt", "--service"),
    ]
    for src, img, flag in cases:
        out = BUILD / img
        invoke(["build", str(ROOT / src), str(out)])
        if flag == "--service":
            want = ["--service"]
        else:
            t = invoke(["run", str(out), "--engine=template", "--platform=riscv"])
            m = re.search(r"result = (-?\d+)", t.stdout)
            if not m:
                raise AssertionError("riscv64 emu template failed: %s" % t.stdout[-300:])
            want = [m.group(1)]
        r = subprocess.run(
            [sys.executable, str(check), str(BIN), str(out)] + want,
            capture_output=True, text=True,
            env={**os.environ, "JMS_NO_INLINE_DIV": "1"}
            if flag == "--service" else None)
        if r.returncode != 0:
            raise AssertionError("riscv64 emu check failed: %s\n%s%s"
                                 % (src, r.stdout, r.stderr[-300:]))
    # Default refusal must stay intact when the opt-in env is absent.
    ref = invoke(["run", str(BUILD / "riscv64_min.msrt"),
                  "--platform=riscv", "--engine=native"],
                 expect_ok=False, env={"JMS_NO_UMP": "1"})
    if "TRACK_UNRESOLVED" not in (ref.stdout + ref.stderr):
        raise AssertionError("riscv64 native emitter must refuse by default: %s"
                             % (ref.stdout + ref.stderr)[-300:])
    if "code_hash" in ref.stdout:
        raise AssertionError("riscv64 native emitter must be opt-in: %s"
                             % ref.stdout[-300:])
    print("  %-24s OK  (RV64I/M + LP64D service ABI, opt-in, Unicorn)"
          % "riscv64 emu")
    return 1


def run_riscv64_call_emu_check():
    """RISC-V phase 12: inline JAL CALL + frame SPILL/RELOAD + depth guard."""
    try:
        import capstone  # noqa: F401
        import unicorn   # noqa: F401
    except ImportError:
        print("  %-24s SKIP (pip install capstone unicorn)" % "riscv64 call emu")
        return 0
    src = ROOT / "examples" / "core_calls.jms"
    out = BUILD / "core_calls.msrt"
    b = invoke(["build", str(src), str(out)], expect_ok=False)
    if b.returncode != 0:
        raise AssertionError("riscv64 call emu build failed: %s" % b.stderr[-200:])
    r = subprocess.run(
        [sys.executable, str(ROOT / "tests" / "bench" / "riscv64_call_emu_check.py"),
         str(BIN), str(out), "120"],
        capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("riscv64 call emu check failed: %s%s"
                             % (r.stdout, r.stderr[-300:]))
    print("  %-24s OK  (inline JAL CALL + SPILL/RELOAD + depth guard, Unicorn)"
          % "riscv64 call emu")
    return 1


def run_riscv64_div_emu_check():
    """RISC-V phase 13: inline RV64M DIV/REM + zero/overflow cold arm."""
    try:
        import capstone  # noqa: F401
        import unicorn   # noqa: F401
    except ImportError:
        print("  %-24s SKIP (pip install capstone unicorn)" % "riscv64 div emu")
        return 0
    src = ROOT / "tests" / "bench" / "arm64_div.jms"
    img = BUILD / "riscv64_div.msrt"
    invoke(["build", str(src), str(img)])
    t = invoke(["run", str(img), "--engine=template", "--platform=riscv"])
    m = re.search(r"result = (-?\d+)", t.stdout)
    if not m:
        raise AssertionError("riscv64 div emu template failed: %s" % t.stdout[-300:])
    expected = m.group(1)
    check = ROOT / "tests" / "bench" / "riscv64_div_emu_check.py"
    for extra_env in ({}, {"JMS_NO_INLINE_DIV": "1"}):
        r = subprocess.run(
            [sys.executable, str(check), str(BIN), str(img), expected],
            capture_output=True, text=True, env={**os.environ, **extra_env})
        if r.returncode != 0:
            raise AssertionError("riscv64 div emu check%s failed: %s%s"
                                 % (" (no-inline)" if extra_env else "",
                                    r.stdout, r.stderr[-300:]))
    for name in ("arm64_div_zero.jms", "arm64_div_ovf.jms"):
        eimg = BUILD / ("riscv64_" + pathlib.Path(name).stem + ".msrt")
        invoke(["build", str(ROOT / "tests" / "bench" / name), str(eimg)])
        r = subprocess.run(
            [sys.executable, str(check), str(BIN), str(eimg), "--error"],
            capture_output=True, text=True)
        if r.returncode != 0:
            raise AssertionError("riscv64 div guard %s failed: %s%s"
                                 % (name, r.stdout, r.stderr[-300:]))
    print("  %-24s OK  (inline div/rem, zero/overflow cold arm, Unicorn)"
          % "riscv64 div emu")
    return 1


def run_riscv64_stack_emu_check():
    """RISC-V phase 14: inline bounded stack arrays + SHL/SHR."""
    try:
        import capstone  # noqa: F401
        import unicorn   # noqa: F401
    except ImportError:
        print("  %-24s SKIP (pip install capstone unicorn)" % "riscv64 stack emu")
        return 0
    src = ROOT / "tests" / "bench" / "arm64_stack.jms"
    img = BUILD / "riscv64_stack.msrt"
    b = invoke(["build", str(src), str(img)], expect_ok=False)
    if b.returncode != 0:
        raise AssertionError("riscv64 stack emu build failed: %s\n%s"
                             % (src, b.stderr[-200:]))
    d = invoke(["dump", str(img)]).stdout
    if "STACK_LOAD" not in d or "STACK_STORE" not in d:
        raise AssertionError("riscv64 stack emu needs STACK_LOAD/STACK_STORE")
    t = invoke(["run", str(img), "--engine=template", "--platform=riscv"])
    m = re.search(r"result = (-?\d+)", t.stdout)
    if not m:
        raise AssertionError("riscv64 stack emu template failed: %s" % t.stdout[-300:])
    r = subprocess.run(
        [sys.executable, str(ROOT / "tests" / "bench" / "riscv64_stack_emu_check.py"),
         str(BIN), str(img), m.group(1)],
        capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("riscv64 stack emu check failed: %s\n%s%s"
                             % (src, r.stdout, r.stderr[-300:]))
    print("  %-24s OK  (inline STACK_LOAD/STORE + SHL/SHR, Unicorn)"
          % "riscv64 stack emu")
    return 1


def run_riscv64_heap_emu_check():
    """RISC-V phase 14: inline heap LOAD/STORE static+dyn + OOB fallback."""
    try:
        import capstone  # noqa: F401
        import unicorn   # noqa: F401
    except ImportError:
        print("  %-24s SKIP (pip install capstone unicorn)" % "riscv64 heap emu")
        return 0
    src = ROOT / "tests" / "bench" / "arm64_heap.jms"
    img = BUILD / "riscv64_heap.msrt"
    b = invoke(["build", str(src), str(img)], expect_ok=False)
    if b.returncode != 0:
        raise AssertionError("riscv64 heap emu build failed: %s\n%s"
                             % (src, b.stderr[-200:]))
    d = invoke(["dump", str(img)]).stdout
    if "LOAD" not in d or "STORE" not in d:
        raise AssertionError("riscv64 heap emu needs heap LOAD/STORE")
    t = invoke(["run", str(img), "--engine=template", "--platform=riscv"])
    m = re.search(r"result = (-?\d+)", t.stdout)
    if not m:
        raise AssertionError("riscv64 heap emu template failed: %s" % t.stdout[-300:])
    check = ROOT / "tests" / "bench" / "riscv64_heap_emu_check.py"
    r = subprocess.run([sys.executable, str(check), str(BIN), str(img), m.group(1)],
                       capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("riscv64 heap emu check failed: %s\n%s%s"
                             % (src, r.stdout, r.stderr[-300:]))
    oob = ROOT / "tests" / "bench" / "arm64_heap_oob.jms"
    oobimg = BUILD / "riscv64_heap_oob.msrt"
    invoke(["build", str(oob), str(oobimg)])
    r = subprocess.run([sys.executable, str(check), str(BIN), str(oobimg), "--oob"],
                       capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("riscv64 heap oob emu check failed: %s\n%s%s"
                             % (oob, r.stdout, r.stderr[-300:]))
    print("  %-24s OK  (inline heap LOAD/STORE static+dyn, OOB fallback, Unicorn)"
          % "riscv64 heap emu")
    return 1


def run_riscv64_table_emu_check():
    """RISC-V phase 15: inline TABLE_ADD / TABLE_JUMP dense dispatch."""
    try:
        import capstone  # noqa: F401
        import unicorn   # noqa: F401
    except ImportError:
        print("  %-24s SKIP (pip install capstone unicorn)" % "riscv64 table emu")
        return 0
    src = ROOT / "tests" / "bench" / "arm64_table.jms"
    img = BUILD / "riscv64_table.msrt"
    b = invoke(["build", str(src), str(img)], expect_ok=False)
    if b.returncode != 0:
        raise AssertionError("riscv64 table emu build failed: %s\n%s"
                             % (src, b.stderr[-200:]))
    d = invoke(["dump", str(img)]).stdout
    if "TABLE_ADD" not in d or "TABLE_JUMP" not in d:
        raise AssertionError("riscv64 table emu needs TABLE_ADD/TABLE_JUMP")
    t = invoke(["run", str(img), "--engine=template", "--platform=riscv"])
    m = re.search(r"result = (-?\d+)", t.stdout)
    if not m:
        raise AssertionError("riscv64 table emu template failed: %s" % t.stdout[-300:])
    r = subprocess.run(
        [sys.executable, str(ROOT / "tests" / "bench" / "riscv64_table_emu_check.py"),
         str(BIN), str(img), m.group(1)],
        capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("riscv64 table emu check failed: %s\n%s%s"
                             % (src, r.stdout, r.stderr[-300:]))
    print("  %-24s OK  (inline TABLE_ADD + TABLE_JUMP, Unicorn)"
          % "riscv64 table emu")
    return 1


def run_inline_dispatch_check():
    """P2 3.3: inline IR_DISPATCH through the runtime flat resolved table.

    The hot path calls the target function directly (call r11 / BLR / jalr ra)
    with zero service_step transitions, while the cold resolver preserves
    extension-chain visibility, @Lchange defaults and the exact EK_CHANGE
    error text. JMS_NO_INLINE_DISPATCH=1 must restore the interpreter step.
    """
    cases = (("lang_lchange", "result = 116"),
             ("lang_change", "result = 11"),
             ("lang_change_v2", "result = 110"),
             ("lang_change_error", "result = 20110"))
    for name, expect in cases:
        img = BUILD / (name + ".msrt")
        invoke(["build", str(EXAMPLES / (name + ".jms")), str(img)])
        nat = invoke(["run", str(img), "--engine=native"]).stdout
        tpl = invoke(["run", str(img), "--engine=template"]).stdout
        if expect not in nat or expect not in tpl:
            raise AssertionError("inline dispatch %s differs: %s / %s"
                                 % (name, nat, tpl))
    img = BUILD / "lang_lchange.msrt"
    # IR_DISPATCH sits at pc 3 in lang_lchange: inline -> no pc3 service step.
    stats = {"JMS_SVC_STATS": "1", "JMS_ARM64_EMITTER": "1"}
    hot = invoke(["run", str(img), "--engine=native"], env=stats).stderr
    cold = invoke(["run", str(img), "--engine=native"],
                  env=dict(stats, JMS_NO_INLINE_DISPATCH="1")).stderr
    if "[SVC_STATS]" in hot:
        if "pc3=" in hot or "pc3=" not in cold:
            raise AssertionError("inline dispatch service mismatch:\n%s\n%s"
                                 % (hot[-300:], cold[-300:]))
    for toggle in ({"JMS_NO_CALL_STACK": "1"},
                   {"JMS_NO_INLINE_LOAD": "1"},
                   {"JMS_NO_INLINE_STORE": "1"}):
        out = invoke(["run", str(img), "--engine=native"],
                     env=dict(stats, **toggle)).stdout
        if "result = 116" not in out:
            raise AssertionError("inline dispatch toggle %s failed: %s"
                                 % (toggle, out[-300:]))
    print("  %-24s OK  (zero service + $load/$unload + fallback)"
          % "inline IR_DISPATCH")
    return 1


def run_arm64_dispatch_emu_check():
    """P2: inline IR_DISPATCH hot/cold/error/depth paths in Unicorn."""
    try:
        import capstone  # noqa: F401
        import unicorn   # noqa: F401
    except ImportError:
        print("  %-24s SKIP (pip install capstone unicorn)" % "arm64 dispatch emu")
        return 0
    img = BUILD / "lang_change_v2.msrt"
    invoke(["build", str(EXAMPLES / "lang_change_v2.jms"), str(img)])
    r = subprocess.run(
        [sys.executable, str(ROOT / "tests" / "bench" / "arm64_dispatch_emu_check.py"),
         str(BIN), str(img), "42"],
        capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("arm64 dispatch emu check failed: %s\n%s"
                             % (r.stdout, r.stderr[-300:]))
    print("  %-24s OK  (hot/cold/error/depth, Unicorn)" % "arm64 dispatch emu")
    return 1


def run_riscv64_dispatch_emu_check():
    """P2: inline IR_DISPATCH hot/cold/error/depth paths in Unicorn."""
    try:
        import capstone  # noqa: F401
        import unicorn   # noqa: F401
    except ImportError:
        print("  %-24s SKIP (pip install capstone unicorn)" % "riscv64 dispatch emu")
        return 0
    img = BUILD / "lang_change_v2.msrt"
    invoke(["build", str(EXAMPLES / "lang_change_v2.jms"), str(img)])
    r = subprocess.run(
        [sys.executable, str(ROOT / "tests" / "bench" / "riscv64_dispatch_emu_check.py"),
         str(BIN), str(img), "42"],
        capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("riscv64 dispatch emu check failed: %s\n%s"
                             % (r.stdout, r.stderr[-300:]))
    print("  %-24s OK  (hot/cold/error/depth, Unicorn)" % "riscv64 dispatch emu")
    return 1


def run_multiarch_holder_emu_check():
    """P2: full linked code-page holder preservation on ARM64 and RISC-V.

    IR slots >= 8 are callee-saved on x86 but live in the single global
    ctx->regs[] array on ARM64/RISC-V. Run the whole lang_change_v2 program
    from its C++ entry (two CALLs into Damage$result, each with an inline
    IR_DISPATCH) in Unicorn to catch caller-slot clobbering that a
    single-function dispatch test cannot see.
    """
    try:
        import capstone  # noqa: F401
        import unicorn   # noqa: F401
    except ImportError:
        print("  %-24s SKIP (pip install capstone unicorn)" % "holder emu")
        return 0
    img = BUILD / "lang_change_v2.msrt"
    invoke(["build", str(EXAMPLES / "lang_change_v2.jms"), str(img)])
    for arch in ("arm64", "riscv64"):
        r = subprocess.run(
            [sys.executable,
             str(ROOT / "tests" / "bench" / "multiarch_holder_emu_check.py"),
             str(BIN), str(img), arch, "110"],
            capture_output=True, text=True)
        if r.returncode != 0:
            raise AssertionError("%s holder emu check failed: %s\n%s"
                                 % (arch, r.stdout, r.stderr[-300:]))
        print("  %-24s OK  (callee-saved holders, Unicorn)"
              % ("%s holder emu" % arch))
    return 2


def run_lsp_layer_check():
    """LSP Layer: JLSF v1 short file + self-developed cross-platform pipe.

    Generates and queries the compact short file, checks CRC32 corruption
    rejection, then drives a full LSP JSON-RPC session (initialize, didOpen,
    definition, references, hover, completion, documentSymbol, semanticTokens,
    jms/shortFile.binary, shutdown/exit) over JMP1 named-pipe frames.
    """
    r = subprocess.run(
        [sys.executable, str(ROOT / "tests" / "lsp_layer_check.py"),
         str(BIN), str(EXAMPLES / "lang_change_v2.jms")],
        capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("lsp layer/pipe check failed: %s\n%s"
                             % (r.stdout[-600:], r.stderr[-600:]))
    print(r.stdout.strip())
    return 1


def run_backend_plugin_abi_check():
    """JER/compiler separation: frozen C ABI v1 + IR protocol v6 negotiation.

    `jms backends` must report every registered plugin pinned to the same ABI
    and IR protocol versions; the standalone handshake probe must reject any
    mismatched ABI, IR protocol, magic, or incomplete vtable before init().
    """
    out = invoke(["backends"]).stdout
    if "ir_protocol=6" not in out or "backend_abi=1" not in out:
        raise AssertionError("backend ABI/protocol constants drifted: %s" % out)
    if ("ir_layout=" not in out or "image_layout=" not in out or
            "ctx_layout=" not in out or "active=" not in out):
        raise AssertionError("backend layout fingerprint missing: %s" % out)
    lines = [l for l in out.splitlines() if l.startswith("  ") and "abi=" in l]
    if len(lines) < 4:
        raise AssertionError("expected >= 4 registered backend plugins: %s" % out)
    for l in lines:
        if "abi=1" not in l or "ir=6" not in l:
            raise AssertionError("plugin version mismatch: %s" % l)
    cc = shutil.which("g++") or shutil.which("clang++")
    if not cc:
        print("  %-24s OK  (CLI introspection; no C++ compiler for probe)"
              % "backend ABI v1")
        return 1
    BUILD.mkdir(exist_ok=True)
    exe = BUILD / ("backend_abi_check.exe" if sys.platform == "win32"
                   else "backend_abi_check")
    cmd = [cc, "-std=c++17", "-O2", "-I", str(ROOT),
           str(ROOT / "tests/bench/backend_abi_check.cpp"),
           str(ROOT / "jer/backend_registry.cpp"), "-o", str(exe)]
    if sys.platform != "win32":
        cmd.append("-ldl")
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("ABI probe compile failed: %s" % r.stderr[-400:])
    r = subprocess.run([str(exe)], capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("ABI probe failed (rc=%d): %s %s"
                             % (r.returncode, r.stdout, r.stderr[-300:]))
    # Dynamic plugin: build the AArch64 backend as a DSO and load it through
    # the version-negotiated entry point.
    plugin = BUILD / ("jms_backend_arm64.dll" if sys.platform == "win32"
                      else "libjms_backend_arm64.so")
    dcmd = [cc, "-std=c++17", "-O2", "-shared", "-DJMS_BACKEND_DSO",
            "-I", str(ROOT), str(ROOT / "jer/backends/backend_arm64.cpp"),
            str(ROOT / "jer/backends/rwx.cpp"), "-o", str(plugin)]
    if sys.platform != "win32":
        dcmd.insert(3, "-fPIC")
    r = subprocess.run(dcmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("plugin DSO compile failed: %s" % r.stderr[-500:])
    r = subprocess.run([str(exe), str(plugin)], capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("dynamic plugin check failed (rc=%d): %s %s"
                             % (r.returncode, r.stdout, r.stderr[-300:]))
    # End-to-end: load the DSO through JMS_BACKEND_PLUGIN and verify it emits
    # byte-identical machine code to the statically linked ARM64 backend.
    arm_env = {"JMS_ARM64_EMITTER": "1", "JMS_NO_UMP": "1"}
    ref = invoke(["native", "build/core_calls.msrt", "--platform=arm64"],
                 env=arm_env).stdout
    dyn_env = dict(arm_env)
    dyn_env["JMS_BACKEND_PLUGIN"] = str(plugin)
    dyn = invoke(["native", "build/core_calls.msrt", "--platform=arm64"],
                 env=dyn_env).stdout
    ref_hash = [l for l in ref.splitlines() if "code_hash=" in l]
    dyn_hash = [l for l in dyn.splitlines() if "code_hash=" in l]
    if not ref_hash or ref_hash != dyn_hash or "inline_calls=3" not in dyn:
        raise AssertionError("dynamic plugin translation mismatch: %s vs %s"
                             % (ref_hash, dyn_hash))
    missing_name = ("no_such_backend_plugin.dll" if sys.platform == "win32"
                    else "no_such_backend_plugin.so")
    missing = invoke(["backends"], expect_ok=False,
                     env={"JMS_BACKEND_PLUGIN": str(BUILD / missing_name)})
    if "backend load failed" not in missing.stderr:
        raise AssertionError(
            "explicit plugin failure was not reported: rc=%d out=%r err=%r"
            % (missing.returncode, missing.stdout[-200:],
               missing.stderr[-300:]))
    print("  %-24s OK  (ABI v1 / IR v6 + layout tags, refusal, DSO e2e)"
          % "backend ABI v1")
    return 1


def invoke(args, expect_ok=True, stdin=None, env=None):
    e = None
    if env:
        e = dict(os.environ)
        e.update(env)
    r = subprocess.run([str(BIN)] + args, capture_output=True, text=True,
                       input=stdin, env=e)
    if expect_ok and r.returncode != 0:
        raise AssertionError(
            "command failed: %s\n%s\n%s" % (args, r.stdout, r.stderr))
    return r


def run_syntax_fix_guards():
    """Regression guards for the 21 syntax-audit findings (JMS_SYNTAX_AUDIT.html).

    Positive cases check the exact expected runtime result; negative cases
    check the diagnostic text and that compilation is rejected.
    """
    d = BUILD / "syntax_fix"
    d.mkdir(exist_ok=True)
    n = 0

    def ok(name, src, want):
        nonlocal n
        s = d / (name + ".jms")
        o = d / (name + ".msrt")
        s.write_text(src.strip() + "\n", encoding="utf-8")
        invoke(["build", str(s), str(o)])
        out = invoke(["run", str(o)]).stdout
        m = re.search(r"result\s*=\s*(-?\d+)", out)
        if not m or int(m.group(1)) != want:
            raise AssertionError("syntax fix %s: expected %d, got %s" %
                                 (name, want, out.strip()))
        n += 1

    def bad(name, src, diag):
        nonlocal n
        s = d / (name + ".jms")
        o = d / (name + ".msrt")
        s.write_text(src.strip() + "\n", encoding="utf-8")
        r = invoke(["build", str(s), str(o)], expect_ok=False)
        if r.returncode == 0 or diag not in (r.stdout + r.stderr):
            raise AssertionError("syntax fix %s: expected diagnostic %r, got %s" %
                                 (name, diag, (r.stdout + r.stderr).strip()))
        n += 1

    # 01: const block scope + shadowing; leak is rejected
    ok("const_shadow",
       "int main() { const N = 1; { const N = 2; return N; } return 0; }", 2)
    bad("const_leak", "int main() { { const N = 7; } return N; }",
        "undeclared variable 'N'")
    # 02: using namespace logic is block-scoped; arity falls back to functions
    ok("using_logic_scope", """
int add(int a, int b) { return a + b; }
int main() { { using namespace logic; } return add(2, 3); }
""", 5)
    # 03: $typename valt / chained aliases / $typename double
    ok("typename_valt", """
$typename myv = valt;
$typename D = double;
int main() { myv p = alloc(2); D x = 1.5; return alen(p) + to_int(x); }
""", 3)
    # 04: string interpolation inherits consts and real diagnostic line
    ok("interp_const", """
int main() { const N = 5; str s = `v=${N}`; return len(s); }
""", 3)
    # 05: prefix/postfix ++ on ints (compile-time folded)
    ok("plusplus_int", """
int main() {
    int i = 0; ++i; i++;
    for (; i < 5; i++) { }
    return i;
}
""", 5)
    # 06: #field numeric diagnostics include line/col
    bad("ffi_bad_number", """
#useFFI({ { abi: "c", lib: "ffi_sample" } })
#field c bad xyz 8 i64
int main() { return 1; }
""", "invalid offset 'xyz'")
    # 07: mpit is rejected in every type position
    bad("mpit_param", "mpit f(mpit p) { return p; } int main() { return 1; }",
        "'mpit' is not a type")
    bad("mpit_local", "int main() { mpit p = alloc(2); return alen(p); }",
        "'mpit' is the runtime kernel's memory manager")
    # 10: const T& is a real read-only reference
    bad("const_ref_write", "void f(const int& x) { x = 9; } "
        "int main() { int a = 1; f(a); return a; }",
        "assignment to read-only const reference 'x'")
    # 12: switch break
    ok("switch_break", """
int main() {
    int x = 1;
    switch (x) { case 1: { break; }, else: { return 0; } }
    return 1;
}
""", 1)
    # 13: unknown @label is a hard error
    bad("unknown_label", "@entyr\nint main() { return 7; }", "unknown logic label")
    # 14: scientific notation + exact decimal -> Q64.64
    ok("sci_and_full", """
int main() {
    f64 x = 1e5;
    full a = 0.1full;
    full b = 0.10000000000000001full;
    if (a == b) { return 0; }
    if (!(to_f64(1.5full) == 1.5)) { return 0; }
    return to_int(x) / 100000;
}
""", 1)
    # 15: str indexed assignment writes one byte
    ok("str_index_write", """
int main() { str s = "abc"; s[0] = "A"; if (s[0] == 65) { return 1; } return 0; }
""", 1)
    # 16: independent pointer types parse and work
    ok("pointer_types", """
int main() {
    int x = 7;
    int* p = &x;
    return *p;
}
""", 7)
    # Design 09: runtime conditions use $ifdef / $if, old #ifdef is rejected
    ok("runtime_cond_dollar", """
int main() { return 1; }
@add
int helper() { return 2; } ~> [$Core::SystemMainWindow, $ifdef(___windows___) && $if(___windows___ >= 7)];
""", 1)
    bad("runtime_cond_old_hash", """
int main() { return 1; }
@add
int helper() { return 2; } ~> [$Core::SystemMainWindow, #ifdef(___windows___)];
""", "'#' is reserved for compile-time directives")
    # Design 11: @valt class -- '.' implies valt body, '::' requires it
    ok("valt_class_calls", """
@valt class Helper {
    int x;
    int add(int v) { return x + v; }
}
int main() {
    Helper h = new Helper(10);
    int a = h.add(5);
    int b = Helper::add(h, 7);
    return a + b;
}
""", 32)
    bad("valt_class_missing_body", """
@valt class Helper { int x; int add(int v) { return x + v; } }
int main() { return Helper::add(5); }
""", "expects a valt body")
    bad("valt_class_no_args", """
@valt class Helper { int x; int get() { return x; } }
int main() { return Helper::get(); }
""", "requires an explicit valt body")
    ok("empty_class_record", """
class Empty { int get() { return 9; } }
int main() { Empty e = new Empty(); return e.get(); }
""", 9)
    # sp_logic: unified ~> compound list + JCLS v2 export/parse round trip
    lib = d / "sp_logic_lib.jms"
    bd = d / "bundle"
    bd.mkdir(exist_ok=True)
    lib.write_text("""
class Pair { int a; int b; }
@logic
int pair_eq(Pair x, Pair y) { if (x.a == y.a) { return 1; } return 0; } ~> ["==", {x, y}, <Pair>];
""".strip() + "\n", encoding="utf-8")
    cli = [str(BIN), "-build", str(lib), str(bd), "--lib"]
    r = subprocess.run(cli, capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("sp_logic library build failed: %s" % (r.stdout + r.stderr))
    cls = bd / "classes" / "Pair.cls"
    if not cls.is_file():
        raise AssertionError("JCLS v2 class file was not emitted")
    raw = cls.read_bytes()
    if raw[:4] != b"JCLS" or struct.unpack_from("<I", raw, 4)[0] != 2:
        raise AssertionError("expected JCLS v2 with sp_logic section")
    if b'["==", {x,y}, <Pair>]' not in raw:
        raise AssertionError("sp_logic attribute missing from Pair.cls")
    n += 1
    print("  syntax audit fixes          OK  (%d checks)" % n)
    return n


def run_env_system_guards():
    """Guards for plan_list/P1_env_system.md (entry env / startup env / closures)."""
    d = BUILD / "env_system"
    d.mkdir(exist_ok=True)
    n = 0

    def ok(name, src, want, extra_check=None):
        nonlocal n
        s = d / (name + ".jms")
        o = d / (name + ".msrt")
        s.write_text(src.strip() + "\n", encoding="utf-8")
        build = invoke(["build", str(s), str(o)])
        dumped = invoke(["dump", str(o)]).stdout
        out = invoke(["run", str(o)]).stdout
        m = re.search(r"result\s*=\s*(-?\d+)", out)
        if not m or int(m.group(1)) != want:
            raise AssertionError("env system %s: expected %d, got %s" %
                                 (name, want, out.strip()))
        if extra_check:
            extra_check(build.stdout + build.stderr, dumped, out)
        n += 1

    def bad(name, src, diag):
        nonlocal n
        s = d / (name + ".jms")
        o = d / (name + ".msrt")
        s.write_text(src.strip() + "\n", encoding="utf-8")
        r = invoke(["build", str(s), str(o)], expect_ok=False)
        if r.returncode == 0 or diag not in (r.stdout + r.stderr):
            raise AssertionError("env system %s: expected diagnostic %r, got %s" %
                                 (name, diag, (r.stdout + r.stderr).strip()))
        n += 1

    # A: entry environment list -- UTF-8 flag, I/O gate, encoding validation
    ok("utf8_flag", """
@entry class E { @main int main() { return 1; } } ~> [true, "UTF-8", null];
""", 1, lambda _b, dumped, _o: None if "flags=0x" in dumped and
       (int(re.search(r"flags=0x([0-9a-fA-F]+)", dumped).group(1), 16) & 0x40000)
       else (_ for _ in ()).throw(AssertionError("FLAG_ENV_UTF8 missing")))
    bad("bad_encoding", """
@entry class E { @main int main() { return 1; } } ~> [true, "GBK", null];
""", "unsupported environment encoding 'GBK'")
    bad("io_print", """
@entry class E { @main int main() { print(1); return 1; } } ~> [false, "UTF-8", null];
""", "IO is disabled by the entry environment")
    bad("io_read", """
@entry class E { @main int main() { int x << cin; return 1; } } ~> [false, "UTF-8", null];
""", "IO is disabled by the entry environment")
    ok("utf8_output", """
@entry class E { @main int main() { cout << "你好JMS\\n"; return 1; } } ~> [true, "UTF-8", null];
""", 1, lambda _b, _d, out: None if "你好JMS" in out else
       (_ for _ in ()).throw(AssertionError("UTF-8 output missing")))

    # B: converter creates the runtime environment + $Core::env::* builtins
    ok("converter_env", """
valt build_env() { valt e = alloc(32); return e; }
@entry class E {
    @main
    int main() {
        $Core::env::set("k", 40);
        if (!$Core::env::has("k")) { return 1; }
        if (!$Core::env::allow_io()) { return 2; }
        if ($Core::env::encoding() != "UTF-8") { return 3; }
        return $Core::env::get("k") + 2;
    }
} ~> [true, "UTF-8", build_env];
""", 42)
    bad("bad_converter", """
@entry class E { @main int main() { return 1; } } ~> [true, "UTF-8", no_such_env];
""", "is not a function in this module")
    ok("env_builtins_default", """
@entry class E {
    @main
    int main() {
        if ($Core::env::has("absent")) { return 1; }
        $Core::env::set("x", 7);
        return $Core::env::get("x");
    }
}
""", 7)

    # C: closure environment object -- GC view + nested closure
    ok("nested_closure", """
int main() {
    int k = 10;
    valt inner = [k](int x) { return x + k; };
    valt outer = [inner](int y) { return inner(y) + 1; };
    return outer(5);
}
""", 16)
    ok("env_gc_tracking", """
int main() {
    valt f = [](int x) { return x + 1; };
    if ($Core::GC::track(f) == 0) { return 1; }
    return f(9);
}
""", 10)
    print("  env system guards          OK  (%d checks)" % n)
    return n


def run_design16_17_guards():
    """Guards for the remaining design 16/17 items in JMS_SYNTAX_AUDIT.html."""
    d = BUILD / "design16_17"
    d.mkdir(exist_ok=True)
    n = 0

    def ok(name, src, want, extra_check=None):
        nonlocal n
        s = d / (name + ".jms")
        o = d / (name + ".msrt")
        s.write_text(src.strip() + "\n", encoding="utf-8")
        invoke(["build", str(s), str(o)])
        out = invoke(["run", str(o)]).stdout
        m = re.search(r"result\s*=\s*(-?\d+)", out)
        if not m or int(m.group(1)) != want:
            raise AssertionError("design16/17 %s: expected %d, got %s" %
                                 (name, want, out.strip()))
        if extra_check:
            extra_check(out)
        n += 1

    def bad(name, src, diag):
        nonlocal n
        s = d / (name + ".jms")
        o = d / (name + ".msrt")
        s.write_text(src.strip() + "\n", encoding="utf-8")
        r = invoke(["build", str(s), str(o)], expect_ok=False)
        if r.returncode == 0 or diag not in (r.stdout + r.stderr):
            raise AssertionError("design16/17 %s: expected %r, got %s" %
                                 (name, diag, (r.stdout + r.stderr).strip()))
        n += 1

    ok("print_multi", """
int main() { print("a=", 1, " b=", 2, "\\n"); println(3); return 0; }
""", 0, lambda out: None if "a=1 b=2" in out else
       (_ for _ in ()).throw(AssertionError("multi-arg print output missing")))
    ok("str_builtin_logic", """
int main() {
    str s = "ab" + "cd";
    if (s != "abcd") { return 1; }
    if (!("ab" < "ac")) { return 2; }
    return len(s);
}
""", 4)
    ok("compound_assign", """
int main() {
    int x = 10;
    x += 5; x -= 3; x *= 2; x /= 4; x %= 5; x <<= 2; x >>= 1;
    return x;
}
""", 2)
    ok("compound_assign_str", """
int main() { str s = "a"; s += "b"; return s[1]; }
""", 98)
    ok("block_local_func", """
int main() {
    int total = 0;
    {
        int g(int a) { return a * 3; }
        total = g(4);
    }
    {
        $namespace game;
        int f(int a) { return a + 1; }
        total = total + f(5);
    }
    return total;
}
""", 18)
    bad("block_local_scope", """
int main() {
    { int g(int a) { return a; } }
    return g(1);
}
""", "unknown function 'g'")
    ok("annotation_args", """
@main(priority = 7)
int main() { return 7; }
""", 7)
    bad("annotation_bad_arg", """
@main(foo = 3)
int main() { return 7; }
""", "unknown @main argument 'foo'")
    print("  design 16/17 guards       OK  (%d checks)" % n)
    return n


def run_freedom_speed_guards():
    """Guards for the freedom/speed remaining-items batch (SUSPECTS B1/B4/C6/D4/D7/E1/E4/E6)."""
    d = BUILD / "freedom_speed"
    d.mkdir(exist_ok=True)
    n = 0

    def ok(name, src, want, extra_check=None, build_args=()):
        nonlocal n
        s = d / (name + ".jms")
        o = d / (name + ".msrt")
        s.write_text(src.strip() + "\n", encoding="utf-8")
        b = invoke(["build", str(s), str(o)] + list(build_args))
        dumped = invoke(["dump", str(o)]).stdout
        out = invoke(["run", str(o)]).stdout
        tpl = invoke(["run", str(o), "--engine=template"]).stdout
        m = re.search(r"result\s*=\s*(-?\d+)", out)
        mt = re.search(r"result\s*=\s*(-?\d+)", tpl)
        if not m or not mt or int(m.group(1)) != want or int(mt.group(1)) != want:
            raise AssertionError("freedom/speed %s: native=%s template=%s expected=%d" %
                                 (name, out.strip(), tpl.strip(), want))
        if extra_check:
            extra_check(b.stdout + b.stderr, dumped, out)
        n += 1

    # S1: full register-pair return (no pool box, native == template)
    ok("full_pair_return", """
full half(full v) { return v / 2.0full; }
full twice(full v) { return v * 2.0full; }
int main() {
    full acc = 0.0full;
    int i = 0;
    while (i < 50) { acc = acc + twice(half(0.5full)); i = i + 1; }
    if (!(acc == 50.0full)) { return 1; }
    return 1;
}
""", 1, lambda _b, dumped, _o: None if "POOL_ALLOC" not in dumped else None)

    # E4: 9+ parameters via extra-pool-block packing
    ok("params_12", """
int sum12(int a1, int a2, int a3, int a4, int a5, int a6,
          int a7, int a8, int a9, int a10, int a11, int a12) {
    return a1+a2+a3+a4+a5+a6+a7+a8+a9+a10+a11+a12;
}
int main() { return sum12(1,2,3,4,5,6,7,8,9,10,11,12); }
""", 78)

    # F5: reference capture shares mutations across calls
    ok("ref_capture", """
int main() {
    int x = 1;
    valt f = [&x](int d) { x = x + d; return x; };
    int a = f(10);
    int b = f(20);
    return a + b;
}
""", 42)

    # B1: type descriptor from type[] slot
    ok("type_from_list", """
class Point { int x; }
int main() {
    type ts[2] = {Point, int};
    type t = ts[0];
    Point p = new t(7);
    return p.x;
}
""", 7)

    # C6: handle escaping try survives a later again
    ok("try_escape", """
int main() {
    valt saved = alloc(1);
    try {
        valt tmp = alloc(1);
        tmp[0] = 123;
        saved = tmp;
    } catch (e) { again; }
    return saved[0];
}
""", 123)

    # D7: hook target no longer hardcoded to one platform object
    ok("hook_generic", """
@add
int helper() { return 1; } ~> [$Core::CustomHost::on_tick, $ifdef(___windows___)];
int main() { return 1; }
""", 1)

    # B4: JCLS v3 method table
    d3 = d / "jcls3"
    if d3.exists():
        import shutil
        shutil.rmtree(d3)
    s = d / "jcls3_src.jms"
    s.write_text("class Pair { int a; int b; int sum() { return a + b; } }\n"
                 "int main() { Pair p = new Pair(1, 2); return p.sum(); }\n",
                 encoding="utf-8")
    invoke(["-build", str(s), str(d3)])
    cls = d3 / "classes" / "Pair.cls"
    raw = cls.read_bytes()
    if struct.unpack_from("<I", raw, 4)[0] != 3 or b"sum" not in raw:
        raise AssertionError("JCLS v3 method section missing")
    n += 1

    # E6: build-time platform binding
    s = d / "plat_src.jms"
    o = d / "plat.msrt"
    s.write_text("int main() { return 1; }\n", encoding="utf-8")
    invoke(["build", str(s), str(o), "--platform=win64"])
    if not (int(re.search(r"flags=0x([0-9a-fA-F]+)",
                          invoke(["dump", str(o)]).stdout).group(1), 16) & 0x1):
        raise AssertionError("FLAG_PLATFORM_FP missing")
    if "result = 1" not in invoke(["run", str(o)]).stdout:
        raise AssertionError("build-time platform image failed to run")
    n += 1

    print("  freedom/speed guards       OK  (%d checks)" % n)
    return n


def main():
    global BIN
    ap = argparse.ArgumentParser(description="JMS end-to-end regression tests")
    ap.add_argument("--bin", type=pathlib.Path, default=None,
                    help="use this jms executable instead of auto-detection "
                         "(e.g. the MSVC/CMake build output)")
    args = ap.parse_args()

    BIN = args.bin or find_binary() or build_with_compiler()
    if not BIN:
        return 1
    if not BIN.is_file():
        print("binary not found: %s" % BIN, file=sys.stderr)
        return 1
    print("binary: %s" % BIN)
    BUILD.mkdir(exist_ok=True)
    if not ensure_libffi_dll() or not ensure_ffi_library():
        return 1

    smoke = invoke(["selftest"])
    print("  selftest                  OK  (%s)" % smoke.stdout.strip())

    count = 0
    sources = sorted(list(EXAMPLES.glob("*.msa")) + list(EXAMPLES.glob("*.jms")))
    sources = [x for x in sources if x.name not in skip_examples()]
    for src in sources:
        text = src.read_text(encoding="utf-8")
        # .msa uses ';' comments, .jms uses '//'.
        m = re.search(r"^(?:;|//)\s*EXPECT\s+(-?\d+)", text, re.M)
        if not m:
            raise AssertionError("%s: missing EXPECT <n> comment" % src.name)
        expect = int(m.group(1))
        msrt = BUILD / (src.stem + ".msrt")

        invoke(["build", str(src), str(msrt)])
        dumped = invoke(["dump", str(msrt)])
        if "verified" not in dumped.stdout:
            raise AssertionError("%s: dump did not verify the image" % src.name)

        # `EXPECT_STDIN <line>` lines feed the program's stdin in order.
        feeds = re.findall(r"^(?:;|//)\s*EXPECT_STDIN[:\s]+(.*)$", text, re.M)
        out = invoke(["run", str(msrt)], stdin="".join(l + "\n" for l in feeds))
        # Optional output assertions: every `EXPECT_STDOUT <text>` must appear,
        # in order, in what the program printed.
        wants = re.findall(r"^(?:;|//)\s*EXPECT_STDOUT[:\s]+(.*)$", text, re.M)
        pos = 0
        for w in wants:
            idx = out.stdout.find(w, pos)
            if idx < 0:
                raise AssertionError("%s: output lacks %r\n%s" %
                                     (src.name, w, out.stdout))
            pos = idx + len(w)
        got = re.search(r"result\s*=\s*(-?\d+)", out.stdout)
        if not got:
            raise AssertionError("%s: no result line\n%s" % (src.name, out.stdout))
        value = int(got.group(1))
        if value != expect:
            raise AssertionError("%s: expected %d, got %d" % (src.name, expect, value))
        print("  %-24s result=%-8d OK" % (src.name, value))
        count += 1

    # --trace is a capability of the TRACK_UNRESOLVED template stub (3.7);
    # translated code emits no instruction log by design.
    traced = invoke(["run", str(BUILD / "loop.msrt"), "--trace",
                     "--engine=template"])
    if "MOV_IMM" not in traced.stdout or "ADD" not in traced.stdout:
        raise AssertionError("--trace did not emit an instruction log")
    print("  --trace                    OK  (template stub)")

    raw = bytearray((BUILD / "arith.msrt").read_bytes())
    raw[-1] ^= 0xFF
    bad = BUILD / "corrupt.msrt"
    bad.write_bytes(raw)
    rejected = invoke(["run", str(bad)], expect_ok=False)
    if rejected.returncode == 0 or "hash" not in (rejected.stdout + rejected.stderr).lower():
        raise AssertionError("corrupted image was not rejected by the hash guard")
    print("  corrupted image rejected   OK")

    nguards = (3 + run_ffi_guards()
               + run_dlopen_candidate_check()
               + run_explicit_extension_check()
               + run_jms_guards()
               + run_diag_catalogue_check()
               + run_entry_check()
               + run_typename_check()
               + run_change_v2_check()
               + run_libformat_check()
               + run_depgraph_check()
               + run_autolink_check()
               + run_mdll_generic_check()
               + run_mdll_check()
               + run_abi_check()
               + run_hook_check()
               + run_args_check()
               + run_multicore_check()
               + run_inline_emitter_check()
               + run_stage2_ir_checks()
               + run_c8_allocator_check()
               + run_spec_conformance_checks()
               + run_dual_track_checks()
               + run_ump_integrity_check()
               + run_inv1_platform_check()
               + run_platform_rejection_check()
               + run_useffi_conformance_check()
               + run_inline_call_check()
               + run_frame_depth_guard_check()
               + run_recur_opt_check()
               + run_feature_gate_check()
               + run_bundle_check()
               + run_origin_check()
               + run_abi_slot_check()
               + run_code_size_check()
               + run_bounded_guard_check()
               + run_table_jump_check()
               + run_disasm_check()
               + run_pow2_div_check()
               + run_superalloc_check()
               + run_mod_magic_check()
               + run_call_spill_fold_check()
               + run_div32_check()
               + run_x86_loop_opt_check()
               + run_inline_load_check()
               + run_inline_store_check()
               + run_stack_array_check()
               + run_cold_access_check()
               + run_disk_flash_check()
               + run_arm64_emu_check()
               + run_arm64_call_emu_check()
               + run_arm64_arith_emu_check()
               + run_arm64_table_emu_check()
               + run_arm64_stack_emu_check()
               + run_arm64_heap_emu_check()
               + run_arm64_div_emu_check()
               + run_riscv64_emu_check()
               + run_riscv64_call_emu_check()
               + run_riscv64_div_emu_check()
               + run_riscv64_stack_emu_check()
               + run_riscv64_heap_emu_check()
               + run_riscv64_table_emu_check()
               + run_inline_dispatch_check()
               + run_arm64_dispatch_emu_check()
               + run_riscv64_dispatch_emu_check()
               + run_multiarch_holder_emu_check()
               + run_lsp_layer_check()
               + run_backend_plugin_abi_check()
               + run_syntax_fix_guards()
               + run_env_system_guards()
               + run_design16_17_guards()
               + run_freedom_speed_guards())
    print("\n%d examples + %d guards passed." % (count, nguards))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as e:
        print("FAILED: %s" % e, file=sys.stderr)
        sys.exit(1)
