#!/usr/bin/env python3
"""Compilation-time benchmark: JMS `build` (.jms->.msrt) vs gcc -O2 for the
same four workloads in docs/BENCH_VS_C.md.

Runtime speed compares JIT engines; compilation speed is the other half of
the picture. A language can win at runtime yet lose at developer iteration
time. This measures the latter with the same methodology as compare_dims:
minimum over N cold runs (process startup included on both sides, since that
is what a developer actually waits for).

    python tests/bench/compile_time.py [--rounds 10]
"""
import argparse, pathlib, subprocess, time

ROOT = pathlib.Path(__file__).resolve().parents[2]
BIN = ROOT / "build" / "jms.exe" if (ROOT / "build" / "jms.exe").exists() else ROOT / "build" / "jms"
SRC = ROOT / "tests" / "bench" / "cmp"
TMP = ROOT / "build" / "ctmp"
CASES = ["arith", "branch", "sparse", "calls"]

def sh(argv):
    return subprocess.run(argv, cwd=str(ROOT), capture_output=True, text=True)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rounds", type=int, default=10)
    args = ap.parse_args()
    TMP.mkdir(parents=True, exist_ok=True)

    # warm-up both toolchains once (page-cache / first-run effects)
    for name in CASES:
        sh(["gcc", "-O2", "-o", str(TMP / (name + ".exe")),
            str(SRC / (name + ".c")), "-I", str(SRC)])
        sh([str(BIN), "build", str(SRC / (name + ".jms")), str(TMP / (name + ".msrt"))])

    results = {}
    for name in CASES:
        c = []
        j = []
        for _ in range(args.rounds):
            a = time.perf_counter()
            r = sh(["gcc", "-O2", "-o", str(TMP / (name + ".exe")),
                    str(SRC / (name + ".c")), "-I", str(SRC)])
            if r.returncode == 0: c.append((time.perf_counter() - a) * 1000)
            a = time.perf_counter()
            r = sh([str(BIN), "build", str(SRC / (name + ".jms")),
                    str(TMP / (name + ".msrt"))])
            if r.returncode == 0: j.append((time.perf_counter() - a) * 1000)
        results[name] = (min(c) if c else None, min(j) if j else None)

    print("\ncompile time (min of %d cold runs, ms):" % args.rounds)
    print("  %-8s %10s %10s %10s" % ("case", "gcc -O2", "jms build", "JMS/gcc"))
    for name in CASES:
        c, j = results[name]
        if c and j:
            print("  %-8s %10.1f %10.1f %9.2fx" % (name, c, j, c / j))
        else:
            print("  %-8s %10s %10s %10s" % (name, c or "-", j or "-", "-"))
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
