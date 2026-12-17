#!/usr/bin/env python3
"""Load-normalised C-vs-JMS measurement for the four dimensions.

Wall clock on a shared machine swings by 2-3x, so a single pair of numbers is
meaningless. `tests/bench/compare.py` solved this for one kernel by measuring a
calibration workload in the SAME round and scaling each sample:

    normalised = measured * (min_cal / cal_of_this_round)

This is the same method, applied to all four dimensions of docs/BENCH_VS_C.md:

    arith   pure ALU loop            (CPU-bound)
    branch  8-way if/else on an LCG  (branch prediction)
    sparse  random index into a pool (irregular access)
    calls   naive recursive fib      (per-call frame cost)

A round whose calibration is far from the best is marked `!`: its numbers are
normalised, but it was disturbed. The minimum over clean rounds is the
estimate; `!` rounds can still win, so they are shown, not hidden.

    python tests/bench/compare_dims.py               # 4 rounds
    python tests/bench/compare_dims.py --rounds 6
"""
import argparse
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
BIN = ROOT / "build" / "jms.exe" if (ROOT / "build" / "jms.exe").exists() else ROOT / "build" / "jms"
CAL = ROOT / "build" / "calib.exe"
SRC = ROOT / "tests" / "bench" / "cmp"
BUILD = ROOT / "build" / "dim"

CASES = ["arith", "branch", "sparse", "calls"]

# Iterations per C process / JMS bench call. Chosen so each measurement is a
# few milliseconds at least: below that, timer resolution and per-process
# startup dominate the very thing being measured.
ITERS = {"arith": 3, "branch": 5, "sparse": 5, "calls": 10}


def sh(argv, cwd=None):
    return subprocess.run(argv, cwd=str(cwd or ROOT), capture_output=True, text=True)


def prepare():
    BUILD.mkdir(parents=True, exist_ok=True)
    for name in CASES:
        c_src = SRC / (name + ".c")
        exe = BUILD / (name + ".exe")
        if c_src.exists():
            r = sh(["gcc", "-O2", "-o", str(exe), str(c_src), "-I", str(SRC)])
            if r.returncode != 0:
                raise SystemExit("gcc failed for %s\n%s" % (name, r.stderr))
        img = BUILD / (name + ".msrt")
        r = sh([str(BIN), "build", str(SRC / (name + ".jms")), str(img)])
        if r.returncode != 0:
            raise SystemExit("jms build failed for %s\n%s" % (name, r.stderr))
    if not CAL.exists():
        raise SystemExit("missing %s (gcc -O2 -o build/calib.exe "
                         "tests/bench/calib.c)" % CAL)


def calib_ms():
    """calib prints `... per-iter=<ms> ...` (same contract as compare.py)."""
    m = re.search(r"per-iter=([0-9.]+)", sh([str(CAL), "5"]).stdout)
    if not m:
        raise SystemExit("cannot parse calibration output")
    return float(m.group(1))


def c_ms(name):
    r = sh([str(BUILD / (name + ".exe")), str(ITERS[name])])
    if r.returncode != 0:
        return None
    # The C harnesses print "<per-iter ms> <sink>".
    return float(r.stdout.split()[0])


def jms_ms(name):
    """p50 of the in-process loop; None when the function is outside the
    deterministic translation subset (a result, not an error)."""
    args = [str(BIN), "bench", str(BUILD / (name + ".msrt")), "--json",
            "--iters=%d" % ITERS[name], "--warmup=3"]
    for eng in ("native", "template"):
        r = sh(args + ["--engine=" + eng])
        if r.returncode == 0:
            import json
            return json.loads(r.stdout)["p50_us"] / 1000.0, eng
        if "TRACK_UNRESOLVED" not in (r.stdout + r.stderr):
            raise SystemExit("jms bench failed for %s\n%s%s" % (name, r.stdout, r.stderr))
    return None, None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rounds", type=int, default=4)
    args = ap.parse_args()

    prepare()

    rounds = []
    for i in range(args.rounds):
        # Clean translation cache ONCE per round (not per call: bulk-delete
        # protection trips at 50 deletes/turn). With loadavg 20+, stale caches
        # plus single-shot measurements caused a 2x underestimation of the
        # inline-LOAD speedup. Each round must start from a cold cache.
        import shutil as _sh
        _sh.rmtree(str(BUILD / "ump"), ignore_errors=True)
        c = calib_ms()
        row = {"cal": c, "c": {}, "j": {}}
        for name in CASES:
            row["c"][name] = c_ms(name)
            row["j"][name] = jms_ms(name)
        rounds.append(row)
        sys.stdout.write("round %d:  calib %.3f ms" % (i + 1, c))
        for name in CASES:
            v = row["j"][name][0] if row["j"][name][0] else None
            sys.stdout.write("   %s C %.3f JMS %s" %
                             (name, row["c"][name] or 0,
                              "%.3f" % v if v else "n/a"))
        sys.stdout.write("\n")

    min_cal = min(r["cal"] for r in rounds)
    print("\nper-round ratio (C and JMS measured in the SAME round):")

    # Per-round ratios, then the MINIMUM ratio. Why not "min of each side":
    # if one side is disturbed 2x in some round, taking each side's own minimum
    # compares two different moments. A ratio inside one round shares the load,
    # and the smallest such ratio is the cleanest observation of the pair.
    ratios = {k: [] for k in CASES}
    for i, r in enumerate(rounds):
        load = r["cal"] / min_cal
        mark = "!" if load > 1.35 else " "
        line = "  round %d:  load %.2fx%s" % (i + 1, load, mark)
        for name in CASES:
            c = r["c"][name]
            j, eng = r["j"][name]
            if c is None or j is None:
                line += "   %s n/a" % name
                continue
            # Normalising both sides by the same factor cannot change their
            # ratio; the calibration is kept only to flag disturbed rounds.
            ratios[name].append((100.0 * c / j, c, j, eng))
            line += "   %s %5.1f%%" % (name, 100.0 * c / j)
        print(line)

    print("\nbest (min per-round ratio):")
    print("  %-8s %10s %10s %8s %8s" % ("case", "C ms", "JMS ms", "JMS/C", "median"))
    for name in CASES:
        rs = ratios[name]
        if not rs:
            print("  %-8s %10s %10s %8s %8s" % (name, "-", "n/a", "-", "-"))
            continue
        pct, c, j, eng = min(rs, key=lambda t: t[0])
        med = sorted(t[0] for t in rs)[len(rs) // 2]
        print("  %-8s %10.3f %10.3f %7.1f%% %7.1f%%  (%s)" %
              (name, c, j, pct, med, eng))
    print("\nnote: '!' marks a round pulled by background load; n/a = outside "
          "the native subset. `median` shows the spread: a wide gap between it "
          "and the best means the case is load-sensitive (arith, which carries "
          "a 20-40 cycle IDIV, is the usual one).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
