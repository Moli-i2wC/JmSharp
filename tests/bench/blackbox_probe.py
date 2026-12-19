#!/usr/bin/env python3
"""Measure COLD vs WARM of a real FFI call in ONE JER instance.

Usage: blackbox_probe.py <img.msrt> <bin_dir>

The JER is created once by `jms bench --warmup=0 --phases --iters=N`; phase[0]
is the first execute() (cold: dlopen/dlsym/ffi_prep_cif + translation), the
remaining phases are warm (cached). Prints JSON: {cold_us, warm_us}.
"""
import json
import os
import statistics
import subprocess
import sys

img, bin_dir = sys.argv[1], sys.argv[2]
exe = os.path.join(bin_dir, "jms.exe" if os.name == "nt" else "jms")
env = dict(os.environ)
env["JMS_UMP_DIR"] = os.path.join(bin_dir, "ump_blackbox")
r = subprocess.run([exe, "bench", img, "--json", "--phases",
                    "--warmup=0", "--iters=6", "--engine=native"],
                   capture_output=True, text=True, env=env)
if r.returncode != 0:
    print("bench failed: " + r.stdout + r.stderr, file=sys.stderr)
    sys.exit(1)
d = json.loads(r.stdout)
phases = d["phases_us"]
if len(phases) < 2:
    print("need >=2 phases for cold/warm", file=sys.stderr)
    sys.exit(1)
print(json.dumps({"cold_us": round(phases[0], 3),
                  "warm_us": round(statistics.median(phases[1:]), 3),
                  # Amortised over the whole measured window: this is the
                  # honest number for a "slow first call, fast afterwards"
                  # design -- the one-time setup is spread over N calls.
                  "amortized_us": round(statistics.mean(phases), 3),
                  "phases_us": [round(x, 3) for x in phases],
                  "result": d["result"]}))
