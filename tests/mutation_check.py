#!/usr/bin/env python3
"""Verify that the regression suite actually detects defects (mutation testing).

Deliberately injects three faults, asserts the expected failure, then restores
every touched file byte-for-byte:

  A. wrong `; EXPECT` in an example  -> run_tests.py must exit nonzero and
                                        report "expected 43, got 42"
  B. native C function returns +1.0  -> ffi_marshal result must flip 1 -> 0
  C. native DLL removed              -> runtime must refuse to load it

This guards against a "green but vacuous" suite. Run:

    python tests/mutation_check.py
    python tests/mutation_check.py --suite-bin <exe> --ffi-bin <exe>

Requires g++ on PATH (to build the mutated C library).
"""
import argparse
import hashlib
import pathlib
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
SUITE = ROOT / "tests" / "run_tests.py"
ARITH = ROOT / "examples" / "arith.msa"
MARSHAL = ROOT / "examples" / "ffi_marshal.msa"
NATIVE = ROOT / "native" / "ffi_sample.cpp"


def digest(p):
    return hashlib.sha256(pathlib.Path(p).read_bytes()).hexdigest()


def run(cmd):
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True)


def result_of(r):
    m = re.search(r"result\s*=\s*(-?\d+)", r.stdout)
    return int(m.group(1)) if m else None


def check(label, ok, detail=""):
    print("  %-46s %s" % (label, "PASS" if ok else "FAIL"))
    if not ok and detail:
        print("    " + str(detail).strip().replace("\n", "\n    ")[-800:])
    return ok


def pick(*names):
    for n in names:
        p = BUILD / n
        if p.is_file():
            return p
    return None


def ffi_lib_name():
    if sys.platform == "win32":
        return "ffi_sample.dll"
    if sys.platform == "darwin":
        return "ffi_sample.dylib"
    return "ffi_sample.so"


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--suite-bin", type=pathlib.Path, default=None,
                    help="executable used to run the full regression suite")
    ap.add_argument("--ffi-bin", type=pathlib.Path, default=None,
                    help="executable whose adjacent native DLL gets mutated")
    args = ap.parse_args()

    suite_bin = args.suite_bin or pick("msvc2026/jms.exe", "jms.exe")
    ffi_bin = args.ffi_bin or pick("jms.exe", "msvc2026/jms.exe")
    dll = ffi_bin.parent / ffi_lib_name()
    for label, p in (("suite binary", suite_bin), ("ffi binary", ffi_bin),
                     ("native DLL", dll)):
        if p is None or not pathlib.Path(p).is_file():
            print("missing %s; build the project first" % label, file=sys.stderr)
            return 1

    print("suite binary: %s" % suite_bin)
    print("ffi binary:   %s" % ffi_bin)
    print("native DLL:   %s\n" % dll)
    before = {ARITH: digest(ARITH), dll: digest(dll)}
    results = []

    print("=== A. wrong EXPECT must fail the suite ===")
    orig = ARITH.read_bytes()                # bytes: preserve LF/CRLF exactly
    if b"; EXPECT 42" not in orig:
        print("arith.msa no longer has '; EXPECT 42'", file=sys.stderr)
        return 1
    try:
        ARITH.write_bytes(orig.replace(b"; EXPECT 42", b"; EXPECT 43", 1))
        r = run([sys.executable, SUITE, "--bin", suite_bin])
        text = r.stdout + r.stderr
        results.append(check("suite exits nonzero on wrong EXPECT",
                             r.returncode != 0, text))
        results.append(check("suite names expected 43 / got 42",
                             "expected 43, got 42" in text, text))
    finally:
        ARITH.write_bytes(orig)

    r = run([sys.executable, SUITE, "--bin", suite_bin])
    results.append(check("suite green again after restore",
                         r.returncode == 0, r.stdout + r.stderr))
    results.append(check("arith.msa restored byte-for-byte",
                         digest(ARITH) == before[ARITH]))

    print("=== B. mutated native C function must change the FFI result ===")
    work = BUILD / "_mutant"
    work.mkdir(exist_ok=True)
    mutant_cpp = work / "ffi_sample_mutant.cpp"
    mutant_dll = work / ffi_lib_name()
    orig_dll = work / ("orig_" + ffi_lib_name())
    msrt = work / "ffi_marshal.msrt"
    shutil.copy2(dll, orig_dll)              # exact backup, restored in finally

    src = NATIVE.read_text(encoding="utf-8")
    needle = "JMS_FFI_EXPORT double mul_f64(double a, double b) { return a * b; }"
    if needle not in src:
        print("native/ffi_sample.cpp no longer contains mul_f64", file=sys.stderr)
        return 1
    mutant_cpp.write_text(src.replace(needle, needle.replace("a * b;", "a * b + 1.0;")),
                          encoding="utf-8")
    cc = shutil.which("g++") or shutil.which("clang++")
    if not cc:
        print("no C++ compiler to build the mutated library", file=sys.stderr)
        return 1
    cmd = [cc, "-std=c++17", "-O2", "-shared"]
    if sys.platform != "win32":
        cmd.append("-fPIC")
    cmd += [str(mutant_cpp), "-o", str(mutant_dll)]
    c = run(cmd)
    if c.returncode != 0:
        print(c.stdout, c.stderr, sep="\n", file=sys.stderr)
        return 1

    try:
        shutil.copy2(mutant_dll, dll)
        run([ffi_bin, "build", MARSHAL, msrt])
        r = run([ffi_bin, "run", msrt])
        results.append(check("mutated mul_f64 -> result=0 (was 1)",
                             r.returncode == 0 and result_of(r) == 0,
                             r.stdout + r.stderr))
    finally:
        shutil.copy2(orig_dll, dll)

    r = run([ffi_bin, "run", msrt])
    results.append(check("pristine DLL -> result=1 again",
                         r.returncode == 0 and result_of(r) == 1,
                         r.stdout + r.stderr))
    results.append(check("native DLL restored byte-for-byte",
                         digest(dll) == before[dll]))

    print("=== C. missing native DLL must be rejected ===")
    hidden = dll.with_name(dll.name + ".hidden")
    try:
        dll.rename(hidden)
        r = run([ffi_bin, "run", msrt])
        text = (r.stdout + r.stderr).lower()
        results.append(check("runtime refuses to load without DLL",
                             r.returncode != 0 and "cannot open abi library" in text,
                             text))
    finally:
        if hidden.is_file():
            hidden.rename(dll)

    results.append(check("all touched artifacts unchanged at exit",
                         digest(ARITH) == before[ARITH] and digest(dll) == before[dll]))
    print("\n%d/%d mutation checks passed." % (sum(results), len(results)))
    return 0 if all(results) else 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as e:
        print("FAILED: %s" % e, file=sys.stderr)
        sys.exit(1)
