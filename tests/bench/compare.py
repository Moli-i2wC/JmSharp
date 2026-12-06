#!/usr/bin/env python3
"""Load-normalised C vs JMS measurement for the hot integer kernel.

Problem: wall clock on a shared machine swings by several times. A single pair
of numbers is meaningless, and "take the minimum of each" only works if at
least one round happened to be idle.

Fix: measure a calibration workload (branch-free LCG, pure ALU) in the same
round as the two real kernels. Its runtime is a proxy for "how fast is the
machine right now", so every sample is scaled to the fastest calibration seen:

    normalised = measured * (min_cal / cal_of_this_round)

Those normalised numbers are comparable across rounds; the minimum of each is
the estimate of the true cost. A round that was badly disturbed is marked `!`
so a suspicious number is visible instead of silent.

    python tests/bench/compare.py                # 4 rounds
    python tests/bench/compare.py --rounds 6
"""
import argparse
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
BIN = ROOT / "build" / "jms.exe"
REF = ROOT / "build" / "ref_hot_int.exe"
CAL = ROOT / "build" / "calib.exe"
IMG = ROOT / "build" / "hot_int.msrt"

DISTURBED = 1.25      # a round this much slower than the best calibration


def _run(args):
    r = subprocess.run(args, capture_output=True, text=True, cwd=str(ROOT))
    if r.returncode != 0:
        sys.exit("failed: %s\n%s%s" % (" ".join(map(str, args)), r.stdout, r.stderr))
    return r.stdout


def run_calib(spins=5):
    m = re.search(r"per-iter=([0-9.]+)", _run([str(CAL), str(spins)]))
    if not m:
        sys.exit("cannot parse calibration")
    return float(m.group(1))


def run_c(iters):
    m = re.search(r"per-iter=([0-9.]+)", _run([str(REF), str(iters)]))
    if not m:
        sys.exit("cannot parse C timing")
    return float(m.group(1))


def run_jms(iters):
    out = _run([str(BIN), "bench", str(IMG), "--engine=native",
                "--iters=%d" % iters, "--warmup=20"])
    m = re.search(r"p50\s+([0-9.]+)\s+us", out)
    if not m:
        sys.exit("cannot parse JMS timing:/n" + out)
    return float(m.group(1)) / 1000.0        # us -> ms


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rounds", type=int, default=4)
    ap.add_argument("--iters", type=int, default=200)
    a = ap.parse_args()

    rows = []
    for i in range(a.rounds):
        cal = run_calib()
        c = run_c(a.iters)
        j = run_jms(a.iters)
        rows.append((cal, c, j))
        print("round %d:  calib %.3f   C %.4f   JMS %.4f" % (i + 1, cal, c, j))

    best_cal = min(r[0] for r in rows)
    print("\nnormalised to the fastest calibration (%.3f ms):" % best_cal)
    best_c = best_j = float("inf")
    for i, (cal, c, j) in enumerate(rows):
        load = cal / best_cal
        cn, jn = c / load, j / load
        best_c, best_j = min(best_c, cn), min(best_j, jn)
        print("  round %d:  load %.2fx   C %.4f   JMS %.4f   %s"
              % (i + 1, load, cn, jn, "!" if load > DISTURBED else ""))

    print("\nbest:  C %.4f ms   JMS %.4f ms   **%.0f%%**"
          % (best_c, best_j, 100.0 * best_c / best_j))
    if any(cal / best_cal > DISTURBED for cal, _, _ in rows):
        print("note: a round marked '!' was pulled by background load;"
              " its numbers are normalised, but a clean run is better.")


if __name__ == "__main__":
    main()
