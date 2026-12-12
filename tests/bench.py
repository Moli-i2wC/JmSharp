#!/usr/bin/env python3
"""In-process benchmark driver (whitepaper 11.4).

`jms run` pays process startup + image load on every invocation (~50 ms), which
swamps small programs, so every number here comes from `jms bench`, which loads
the image ONCE and re-executes it N times.

Usage:
    python tests/bench.py --bin build/jms.exe            # measure, print table
    python tests/bench.py --bin build/jms.exe --check    # compare to baseline
    python tests/bench.py --write-baseline               # refresh docs/benchmarks.json

`--check` compares p50 against docs/benchmarks.json with a wide default
tolerance (3x): wall-clock numbers move with machine load, so the point is to
catch order-of-magnitude regressions, not to police 5%.
"""
import argparse
import json
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
BASELINE = ROOT / "docs" / "benchmarks.json"

# (example image, engines, iters) -- short images get many iterations because
# they are dominated by per-execute setup; the hot kernel gets few.
CASES = [
    # The four JMS-vs-C dimensions (docs/BENCH_VS_C.md). `arith` is the same
    # loop as build/cmp/arith.jms; `branch`/`sparse`/`calls` exercise the
    # branch table, random indexing and per-call frame cost.
    ("branch", ("template", "native"), 3),
    ("sparse", ("template", "native"), 3),
    ("calls", ("template", "native"), 20),
    # arith is NATIVE only: 2M iterations x ~10 IR steps exceeds the template
    # engine's step budget (a measurement, not a bug -- see §9.2).
    ("arith", ("native",), 5),
    ("loop", ("template", "native"), 200),
    ("core_calls", ("template", "native"), 100),
    ("lang_f32", ("template", "native"), 100),
    ("hot_int", ("template", "native"), 5),
]

BIN = None


def invoke(args, expect_ok=True):
    r = subprocess.run([BIN] + args, cwd=str(ROOT),
                       capture_output=True, text=True)
    if expect_ok and r.returncode != 0:
        raise SystemExit("failed: %s\n%s%s" % (" ".join(args), r.stdout, r.stderr))
    return r


def build_image(name):
    """Compile examples/<name>.jms or tests/bench/<name>.jms to build/<name>.msrt."""
    src = ROOT / "examples" / (name + ".jms")
    if not src.exists():
        src = ROOT / "tests" / "bench" / (name + ".jms")
    if not src.exists():
        src = ROOT / "examples" / (name + ".msa")
    if not src.exists():
        raise SystemExit("missing benchmark source for %s" % name)
    out = BUILD / (name + ".msrt")
    invoke(["build", str(src), str(out)])
    return out


def bench(image, engine, iters, rounds=3):
    """Run the loop `rounds` times and keep the FASTEST p50. Wall-clock means
    are dominated by background load on a shared machine; the minimum is the
    most stable estimator of the code's own cost.

    A function outside the deterministic translation subset is a RESULT, not a
    failure: returning None records "native cannot run this" (sparse indexing
    is in that state until register-offset LOAD is emitted)."""
    best = None
    for _ in range(rounds):
        r = subprocess.run([BIN, "bench", str(image), "--engine=" + engine,
                            "--iters=%d" % iters, "--warmup=3", "--json"],
                           cwd=str(ROOT), capture_output=True, text=True)
        if r.returncode != 0:
            if "TRACK_UNRESOLVED" in (r.stdout + r.stderr):
                return None
            raise SystemExit("failed: bench %s --engine=%s\n%s%s"
                             % (image.name, engine, r.stdout, r.stderr))
        cur = json.loads(r.stdout)
        if best is None or cur["p50_us"] < best["p50_us"]:
            best = cur
    return best


def check_linearity(image, engine="native"):
    """Startup cost must NOT be amortised into the loop: 10x the iterations has
    to cost roughly 10x the wall time. If the image were reloaded per iteration
    the ratio would collapse towards 1."""
    small = bench(image, engine, 10)
    big = bench(image, engine, 110)
    ratio = big["total_ms"] / max(small["total_ms"], 1e-9)
    if not (4.0 <= ratio <= 25.0):
        raise AssertionError(
            "bench loop is not linear (10 -> 110 iters cost x%.1f); "
            "per-iteration work is not what is being measured" % ratio)
    return ratio


def main():
    global BIN
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=None, help="jms executable")
    ap.add_argument("--check", action="store_true", help="compare to baseline")
    ap.add_argument("--write-baseline", action="store_true")
    ap.add_argument("--soft", action="store_true",
                    help="with --check: warn instead of failing")
    ap.add_argument("--tolerance", type=float, default=3.0,
                    help="allowed p50 ratio vs baseline (default 3.0)")
    args = ap.parse_args()

    BIN = args.bin or str(ROOT / "build" / "jms.exe")
    if not pathlib.Path(BIN).exists():
        raise SystemExit("no such binary: %s" % BIN)

    rows = []
    for name, engines, iters in CASES:
        image = build_image(name)
        for engine in engines:
            r = bench(image, engine, iters, rounds=1 if iters > 50 else 3)
            if r is None:
                rows.append({"case": name, "engine": engine,
                             "untranslatable": True, "result": None,
                             "steps": 0, "total_ms": 0.0, "p50_us": 0.0,
                             "p95_us": 0.0, "ns_per_step": 0.0,
                             "pool_growth": 0})
                continue
            rows.append({"case": name, "engine": engine, **{k: r[k] for k in
                         ("result", "steps", "total_ms", "p50_us", "p95_us",
                          "ns_per_step", "pool_growth")}})

    ratio = check_linearity(build_image("arith"))
    print("linearity check: 10 -> 110 iterations cost x%.1f (startup excluded)\n"
          % ratio)

    print("%-14s %-9s %10s %10s %10s %10s" %
          ("case", "engine", "p50_us", "p95_us", "steps/op", "ns/step"))
    for r in rows:
        if r.get("untranslatable"):
            print("%-14s %-9s %10s" % (r["case"], r["engine"],
                                       "n/a (not translatable)"))
            continue
        print("%-14s %-9s %10.1f %10.1f %10d %10.1f" %
              (r["case"], r["engine"], r["p50_us"], r["p95_us"],
               r["steps"], r["ns_per_step"]))

    if args.write_baseline:
        BASELINE.write_text(json.dumps(rows, indent=2) + "\n", encoding="utf-8")
        print("\nwrote %s" % BASELINE)
        return 0

    if args.check:
        if not BASELINE.exists():
            print("\nno baseline at %s (run --write-baseline)" % BASELINE,
                  file=sys.stderr)
            return 0
        base = {(b["case"], b["engine"]): b for b in
                json.loads(BASELINE.read_text(encoding="utf-8"))}
        bad = []
        for r in rows:
            b = base.get((r["case"], r["engine"]))
            if not b or b["p50_us"] <= 0:
                continue
            k = r["p50_us"] / b["p50_us"]
            if not (1.0 / args.tolerance <= k <= args.tolerance):
                bad.append((r["case"], r["engine"], b["p50_us"], r["p50_us"], k))
        if bad:
            msg = "\n".join("  %s/%s: baseline %.1f us, now %.1f us (x%.2f)" % b
                            for b in bad)
            if args.soft:
                print("\nWARNING: p50 outside %.1fx baseline:\n%s"
                      % (args.tolerance, msg), file=sys.stderr)
            else:
                print("\nFAILED: p50 outside %.1fx baseline:\n%s"
                      % (args.tolerance, msg), file=sys.stderr)
                return 1
        else:
            print("\nall cases within %.1fx of the baseline" % args.tolerance)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as e:
        print("FAILED: %s" % e, file=sys.stderr)
        sys.exit(1)
