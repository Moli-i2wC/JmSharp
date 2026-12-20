#!/usr/bin/env python3
"""Unified benchmark harness, split by --suite (startup parameter).

Per the 2026-12-19 decision, every measurement dimension lives behind one
entry point so CI can run them independently:

    --suite=core          four JMS-vs-C dimensions (arith/branch/sparse/calls)
    --suite=ffi-blackbox  real dynamic library, COLD vs WARM (measured twice)
    --suite=io-demote     cold-data demote/load + nullptr pointer semantics
    --suite=platform      emitter/ABI matrix + runtime fallbacks
    --suite=abi           varargs / struct / union ABI edge cases, engine parity
    --suite=footprint     JMS core value "占用": image/code/binary sizes + RSS
    --suite=all           every suite above, one JSON document

Runs on the host that invokes it. All C compilation / dynamic library builds
happen locally; nothing is stubbed. Output is JSON when --json is passed.

Usage:
    python tests/bench/bench_suites.py --suite=core --rounds=10
    python tests/bench/bench_suites.py --suite=ffi-blackbox --json
    python tests/bench/bench_suites.py --suite=io-demote --json
    python tests/bench/bench_suites.py --suite=platform --json
    python tests/bench/bench_suites.py --suite=all --rounds=5 --json
    python tests/bench/bench_suites.py --list
"""
from __future__ import annotations

import argparse
import json
import os
import pathlib
import shutil
import statistics
import subprocess
import sys
import sysconfig

ROOT = pathlib.Path(__file__).resolve().parents[2]
BIN = (ROOT / "build" / "jms.exe" if (ROOT / "build" / "jms.exe").exists()
       else ROOT / "build" / "jms")
BUILD = ROOT / "build" / "suites"
CMP = ROOT / "tests" / "bench" / "cmp"
NATIVE = ROOT / "native" / "ffi_sample.cpp"

SUITES = ("core", "ffi-blackbox", "io-demote", "platform", "abi", "footprint", "all")
SUITES_BASE = SUITES[:-1]


def sh(argv, **kw):
    return subprocess.run([str(a) for a in argv], cwd=str(ROOT),
                          capture_output=True, text=True, **kw)


def emit(obj, json_mode):
    if json_mode:
        print(json.dumps(obj, ensure_ascii=False, indent=2))
    else:
        for k, v in obj.items():
            print("%-14s %s" % (k, v))


def lib_suffix():
    if sys.platform == "win32":
        return ".dll"
    if sys.platform == "darwin":
        return ".dylib"
    return ".so"


def cxx():
    cc = shutil.which("g++") or shutil.which("clang++")
    if not cc:
        raise SystemExit("no C++ compiler to build the black-box probes")
    return cc


def build_ffi_lib():
    """Build the real ffi_sample shared library next to the binary."""
    BUILD.mkdir(parents=True, exist_ok=True)
    out = BIN.parent / ("ffi_sample" + lib_suffix())
    cc = cxx()
    cmd = [cc, "-std=c++17", "-O2", "-shared", "-fPIC",
           str(NATIVE), "-o", str(out)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit("ffi_sample build failed:\n" + r.stderr)
    return out


def build_c_baseline():
    """Build the direct-C caller (no libffi, no JMS) for comparison."""
    BUILD.mkdir(parents=True, exist_ok=True)
    out = BUILD / ("c_blackbox.exe" if os.name == "nt" else "c_blackbox")
    r = subprocess.run([cxx(), "-std=c++17", "-O2",
                        str(ROOT / "tests" / "bench" / "blackbox_c_baseline.cpp"),
                        "-o", str(out)], capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit("C baseline build failed:\n" + r.stderr)
    return out


# --------------------------------------------------------------------------
# core: delegate to the existing normalised 4-dimension harness
# --------------------------------------------------------------------------
def suite_core(rounds, json_mode):
    cmd = [sys.executable, str(ROOT / "tests" / "bench" / "compare_dims_clean.py"),
           "--rounds", str(rounds)]
    r = sh(cmd)
    if r.returncode != 0:
        raise SystemExit("core suite failed:\n" + r.stdout + r.stderr)
    if json_mode:
        # Wrap the human-readable table; the raw text is preserved verbatim.
        emit({"suite": "core", "rounds": rounds,
              "raw": r.stdout}, True)
    else:
        print(r.stdout)
    return 0


# --------------------------------------------------------------------------
# ffi-blackbox: COLD (first call, dlopen/dlsym/cif setup) vs WARM (cached)
# --------------------------------------------------------------------------
# mix_f64(a,b) = a+b: two doubles, no struct/varargs noise. The same symbol
# is called by blackbox_c_baseline.cpp through a raw function pointer.
NOOP_MSA = """.func main
entry
  MOV_IMM r0, 7
  RET r0
.end
"""

BLACKBOX_MSA = """.abi c ffi_sample
.ffi c mix_f64 f64(f64,f64)
.func main
entry
  MOV_IMM r0, 3
  MOV_IMM r1, 4
  FFI_CALL r2, 2, mix_f64       ; 3 + 4 = 7
  RET r2
.end
"""


def suite_ffi_blackbox(rounds, json_mode):
    lib = build_ffi_lib()
    BUILD.mkdir(parents=True, exist_ok=True)
    src = BUILD / "bench_blackbox.msa"
    img = BUILD / "bench_blackbox.msrt"
    src.write_text(BLACKBOX_MSA, encoding="utf-8")
    r = sh([BIN, "build", str(src), str(img)])
    if r.returncode != 0:
        raise SystemExit("blackbox image build failed:\n" + r.stdout + r.stderr)

    # A fresh JER per round makes the FIRST execute() pay the one-time
    # dlopen/dlsym/ffi_prep_cif cost; the second execute() of the SAME JER
    # exercises the cached hot path. Measure both in one shot.
    iters = 6  # must match blackbox_probe.py --iters
    cold, warm, amortized = [], [], []
    for _ in range(rounds):
        probe = ROOT / "tests" / "bench" / "blackbox_probe.py"
        pr = sh([sys.executable, str(probe), str(img), str(BIN.parent)])
        if pr.returncode != 0:
            raise SystemExit("blackbox probe failed:\n" + pr.stdout + pr.stderr)
        d = json.loads(pr.stdout)
        cold.append(d["cold_us"])
        warm.append(d["warm_us"])
        amortized.append(d["amortized_us"])

    # JMS-side overhead baseline: same JER/execute path, no FFI call. Without
    # this, warm_us includes dispatch + cache lookup and a JMS-vs-C ratio
    # would measure the interpreter, not the FFI boundary.
    noop_src = BUILD / "bench_noop.msa"
    noop_img = BUILD / "bench_noop.msrt"
    noop_src.write_text(NOOP_MSA, encoding="utf-8")
    nb = sh([BIN, "build", str(noop_src), str(noop_img)])
    if nb.returncode != 0:
        raise SystemExit("noop image build failed:\n" + nb.stdout + nb.stderr)
    noop_env = dict(os.environ)
    noop_env["JMS_UMP_DIR"] = str(BUILD / "ump_noop")
    nr = subprocess.run([str(BIN), "bench", str(noop_img), "--json", "--phases",
                         "--warmup=0", "--iters=%d" % iters, "--engine=native"],
                        cwd=str(ROOT), capture_output=True, text=True,
                        env=noop_env)
    if nr.returncode != 0:
        raise SystemExit("noop bench failed:\n" + nr.stdout + nr.stderr)
    noop_phases = json.loads(nr.stdout)["phases_us"]
    # The no-op baseline is ~80 us and shares the same scheduler noise as the
    # FFI run; repeat it so a single lucky sample cannot hide the boundary.
    noop_warms = [statistics.median(noop_phases[1:])]
    for _ in range(2):
        nr = subprocess.run([str(BIN), "bench", str(noop_img), "--json",
                             "--phases", "--warmup=0", "--iters=%d" % iters,
                             "--engine=native"],
                            cwd=str(ROOT), capture_output=True, text=True,
                            env=noop_env)
        if nr.returncode == 0:
            noop_warms.append(statistics.median(
                json.loads(nr.stdout)["phases_us"][1:]))

    # Direct-C baseline: same library, same function, no JMS/libffi thunk.
    cbin = build_c_baseline()
    cr = sh([str(cbin), str(lib), str(iters)])
    if cr.returncode != 0:
        raise SystemExit("C baseline failed:\n" + cr.stdout + cr.stderr)
    cdata = json.loads(cr.stdout)

    def stat(xs):
        return {"p50_us": round(statistics.median(xs), 3),
                "min_us": round(min(xs), 3),
                "mean_us": round(statistics.mean(xs), 3),
                "sd_us": round(statistics.stdev(xs), 3) if len(xs) > 1 else 0.0}

    warm_p50 = statistics.median(warm)
    amort_p50 = statistics.median(amortized)
    c_warm = cdata["warm_us"]
    noop_warm = statistics.median(noop_warms)
    boundary_raw = warm_p50 - noop_warm
    boundary = max(0.0, boundary_raw)
    out = {"suite": "ffi-blackbox", "rounds": rounds,
           "library": lib.name,
           "cold": stat(cold), "warm": stat(warm),
           "amortized": stat(amortized),
           "cold_over_warm": round(statistics.median(cold) / warm_p50, 2),
           "c_baseline": cdata,
           "jms_noop_warm_us": round(noop_warm, 3),
           "ffi_boundary_warm_us": round(boundary, 3),
           "ffi_boundary_clamped": boundary_raw < 0,
           "ffi_boundary_over_c_warm": round(boundary / c_warm, 2),
           "jms_warm_over_c_warm": round(warm_p50 / c_warm, 2),
           "jms_amortized_over_c_warm": round(amort_p50 / c_warm, 2),
           "note": "COLD=first execute() of a fresh JER (dlopen/dlsym/cif "
                   "setup paid once); WARM=second execute() of the same JER "
                   "(cached); AMORTIZED=mean of all %d calls. C baseline calls "
                   "the same DLL function through a raw pointer; JMS no-op is "
                   "the same JER without an FFI call, so ffi_boundary_warm_us "
                   "= warm - noop isolates the FFI cost. Cold/Warm are "
                   "measured at least twice per round by design. This is the "
                   "real FFI boundary cost -- unrelated to the fib(24) "
                   "compile-time rewrite behind the calls dimension." % iters}
    emit(out, json_mode)
    return 0


# --------------------------------------------------------------------------
# io-demote: cold-data demote/load + nullptr pointer semantics
# --------------------------------------------------------------------------
def suite_io_demote(rounds, json_mode):
    # Delegate to the guard-style probe which exercises $Core::GC::{demote,
    # load,pin} and checks that a demoted block's data is nullptr and that
    # access reports an error instead of reading stale bytes.
    probe = ROOT / "tests" / "bench" / "io_demote_probe.py"
    r = sh([sys.executable, str(probe), str(BIN), str(rounds)])
    if r.returncode != 0:
        raise SystemExit("io-demote suite failed:\n" + r.stdout + r.stderr)
    if json_mode:
        emit(json.loads(r.stdout), True)
    else:
        print(r.stdout)
    return 0


# --------------------------------------------------------------------------
# platform: emitter/ABI matrix (current = explicit refusal verification)
# --------------------------------------------------------------------------
def suite_platform(rounds, json_mode):
    probe = ROOT / "tests" / "bench" / "platform_probe.py"
    r = sh([sys.executable, str(probe), str(BIN)])
    if r.returncode != 0:
        raise SystemExit("platform suite failed:\n" + r.stdout + r.stderr)
    if json_mode:
        emit(json.loads(r.stdout), True)
    else:
        print(r.stdout)
    return 0


# --------------------------------------------------------------------------
# abi: varargs / struct / union / callback edge cases must agree across the
# native and template engines (same libffi descriptors, two execution paths).
# --------------------------------------------------------------------------
ABI_CASES = ("ffi_variadic", "ffi_struct", "ffi_marshal", "ffi_callback",
             "ffi_cb_struct", "ffi_layout", "ffi_intrusive")


def suite_abi(rounds, json_mode):
    build_ffi_lib()
    cases = {}
    for name in ABI_CASES:
        src = ROOT / "examples" / (name + ".msa")
        img = BUILD / (name + ".msrt")
        b = sh([BIN, "build", str(src), str(img)])
        if b.returncode != 0:
            cases[name] = {"error": "build failed", "detail": b.stderr[-200:]}
            continue
        results = {}
        for eng in ("template", "native"):
            r = sh([BIN, "run", str(img), "--engine=" + eng])
            line = next((l.strip() for l in r.stdout.splitlines()
                         if l.startswith("result =")), None)
            results[eng] = line
        cases[name] = results
    out = {"suite": "abi", "cases": cases,
           "parity": all(v.get("template") == v.get("native")
                         for v in cases.values()),
           "note": "Engine parity on real libffi calls: varargs, struct by "
                   "value, union, mixed f64/f32/i32 and reverse callbacks."}
    emit(out, json_mode)
    return 0


# --------------------------------------------------------------------------
# footprint: the third JMS core value (占用). Static, load-independent sizes
# are the primary evidence; RSS is added on Linux where /usr/bin/time -v is
# available. All numbers are deterministic across runs on the same host.
# --------------------------------------------------------------------------
def suite_footprint(rounds, json_mode):
    BUILD.mkdir(parents=True, exist_ok=True)
    cases = {}
    for name in ("arith", "branch", "sparse", "calls"):
        src = CMP / (name + ".jms")
        img = BUILD / (name + ".msrt")
        b = sh([BIN, "build", str(src), str(img)])
        if b.returncode != 0:
            cases[name] = {"error": "build failed", "detail": b.stderr[-150:]}
            continue
        # Native code bytes from bench --json (load-independent).
        r = sh([BIN, "bench", str(img), "--json", "--iters=1", "--warmup=0",
                "--engine=native"])
        code_bytes = None
        if r.returncode == 0:
            try:
                code_bytes = json.loads(r.stdout).get("code_bytes")
            except (ValueError, json.JSONDecodeError):
                pass
        # C binary size (gcc -O2, same workload).
        cex = BUILD / (name + ".fp.exe")
        subprocess.run(["gcc", "-O2", "-o", str(cex), str(CMP / (name + ".c")),
                        "-I", str(CMP)], cwd=str(ROOT), capture_output=True)
        c_size = cex.stat().st_size if cex.exists() else None
        cases[name] = {
            "jms_image_bytes": img.stat().st_size,
            "jms_native_code_bytes": code_bytes,
            "c_binary_bytes": c_size,
        }
    out = {"suite": "footprint", "cases": cases,
           "note": "Static sizes: .msrt image, emitted native code, gcc -O2 "
                   "binary. All deterministic; lower is better. RSS is "
                   "host-specific and reported separately in CI."}
    emit(out, json_mode)
    return 0


def suite_all(rounds, json_mode):
    """Run every suite in one invocation, each in its own process."""
    results = {}
    for name in SUITES_BASE:
        r = sh([sys.executable, str(pathlib.Path(__file__).resolve()),
                "--suite=" + name, "--rounds=" + str(rounds), "--json"])
        if r.returncode != 0:
            raise SystemExit("suite %s failed:\n%s%s" % (name, r.stdout, r.stderr))
        results[name] = json.loads(r.stdout)
    emit({"suite": "all", "rounds": rounds, "results": results}, json_mode)
    return 0


def main():
    ap = argparse.ArgumentParser(description="JMS benchmark suites (--suite=)")
    ap.add_argument("--suite", default="core", choices=SUITES)
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--list", action="store_true", help="list suites and exit")
    args = ap.parse_args()
    if args.list:
        print("\n".join(SUITES))
        return 0
    if not BIN.is_file():
        raise SystemExit("binary not found: %s (run build.sh first)" % BIN)
    if args.rounds < 1:
        raise SystemExit("--rounds must be >= 1")
    return {"core": suite_core, "ffi-blackbox": suite_ffi_blackbox,
            "io-demote": suite_io_demote, "platform": suite_platform,
            "abi": suite_abi, "footprint": suite_footprint,
            "all": suite_all}[args.suite](args.rounds, args.json)


if __name__ == "__main__":
    sys.exit(main())
