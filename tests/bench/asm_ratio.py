#!/usr/bin/env python3
"""Assembly-relative speed check (the 84.69% target in docs/ROADMAP.md).

    T_asm / T_jms >= 0.8469     (JMS is at least 84.69% as fast as hand asm)

The two sides run the SAME kernel (tests/bench/hot_int.jms and asm_hot.cpp):
    i = 0; acc = 0;
    while (i < 50000) { acc = acc + i*3 - (i/7); i = i + 1; }

Both are timed in-process, several rounds, and the minimum p50 is used. The
script reports by default; `--gate` makes it fail below the target (P2 turns the
gate on once the inline emitters land).
"""
import argparse
import json
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
BUILD = ROOT / "build"
TARGET = 0.8469


def run(cmd, cwd):
    r = subprocess.run(cmd, cwd=str(cwd), capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit("failed: %s\n%s%s" %
                         (" ".join(str(c) for c in cmd), r.stdout, r.stderr))
    return r


def build_asm(cxx):
    src = ROOT / "tests" / "bench" / "asm_hot.cpp"
    exe = BUILD / ("asm_hot" + (".exe" if cxx.endswith("g++.exe") else ""))
    run([cxx, "-std=c++17", "-O2", str(src), "-o", str(exe)], ROOT)
    return exe


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=str(BUILD / "jms.exe"), help="jms executable")
    ap.add_argument("--cxx", default="g++", help="compiler for the asm baseline")
    # Wall clock on a shared machine swings +-20%; more rounds and min-of-all
    # is the only honest way to compare two implementations.
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--gate", action="store_true",
                    help="fail when T_asm/T_jms is below %.4f" % TARGET)
    args = ap.parse_args()

    if not pathlib.Path(args.bin).exists():
        raise SystemExit("no such binary: %s" % args.bin)

    # JMS side: one image, loaded once, executed repeatedly.
    src = ROOT / "tests" / "bench" / "hot_int.jms"
    msrt = BUILD / "hot_int.msrt"
    run([args.bin, "build", str(src), str(msrt)], ROOT)

    # Interleave the two sides: measuring all of one and then all of the other
    # lets a frequency/load change in between bias the ratio (that is exactly
    # what happened when the two phases were separate).
    exe = build_asm(args.cxx)
    jms_best = None
    asm_best = None
    ratios = []
    for _ in range(args.rounds):
        # PAIRED sampling: one JMS sample and one assembly sample back to back,
        # then one ratio. Machine state (frequency, cache, neighbours) drifts
        # over seconds, so a ratio-of-minimums is biased whenever the two
        # phases land in different states; the median of paired ratios is not.
        out = json.loads(run([args.bin, "bench", str(msrt), "--engine=native",
                             "--iters=15", "--warmup=3", "--json"], ROOT).stdout)
        if jms_best is None or out["min_us"] < jms_best["p50_us"]:
            jms_best = out
        jt = out["min_us"]
        out = json.loads(run([str(exe), "15"], ROOT).stdout)
        if asm_best is None or out["min_us"] < asm_best["p50_us"]:
            asm_best = out
        at = out["min_us"]
        if jt > 0 and at > 0:
            ratios.append(at / jt)

    if asm_best["result"] != jms_best["result"]:
        raise SystemExit("kernels disagree: asm=%s jms=%s"
                         % (asm_best["result"], jms_best["result"]))

    import statistics
    ratio = statistics.median(ratios) if ratios else asm_best["p50_us"] / jms_best["p50_us"]
    print("kernel        hot_int (n=50000, acc=%d)" % jms_best["result"])
    print("baseline      %s" % asm_best["baseline"])
    print("T_asm         %.1f us (p50, min of %d)" % (asm_best["p50_us"], args.rounds))
    print("T_jms         %.1f us (p50, min of %d)" % (jms_best["p50_us"], args.rounds))
    if ratios:
        print("ratio spread  %.3f .. %.3f (paired samples)"
              % (min(ratios), max(ratios)))
    print("slowdown      x%.1f" % (jms_best["p50_us"] / asm_best["p50_us"]))
    print("T_asm/T_jms   %.4f  (median of %d paired ratios, target >= %.4f)"
          % (ratio, len(ratios), TARGET))

    if ratio >= TARGET:
        print("VERDICT       PASS")
        return 0
    print("VERDICT       BELOW TARGET")
    if args.gate:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
