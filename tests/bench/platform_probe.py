#!/usr/bin/env python3
"""Platform/ABI matrix probe (current state: emitter presence + refusal).

Usage: platform_probe.py <bin>

Reports which platforms have a deterministic native emitter and verifies that
platforms without one refuse explicitly (TRACK_UNRESOLVED) while the template
stub still runs. This is evidence for the matrix, not a claim of ARM64 codegen.
"""
import json
import os
import pathlib
import subprocess
import sys

exe = pathlib.Path(sys.argv[1])
root = pathlib.Path(__file__).resolve().parents[2]
d = root / "build" / "suites"
d.mkdir(parents=True, exist_ok=True)
img = d / "platform.msrt"
env = dict(os.environ)
env["JMS_UMP_DIR"] = str(d / "ump_platform")

b = subprocess.run([str(exe), "build", str(root / "examples" / "core_calls.jms"),
                    str(img)], capture_output=True, text=True, env=env)
if b.returncode != 0:
    print(json.dumps({"suite": "platform", "error": b.stderr[-300:]}))
    sys.exit(1)

matrix = {}
for plat in ("win64", "sysv", "arm64", "riscv"):
    nat = subprocess.run([str(exe), "native", str(img), "--platform=" + plat],
                         capture_output=True, text=True, env=env)
    out = nat.stdout + nat.stderr
    has_emitter = "code_hash=0x" in out
    matrix[plat] = {"emitter": has_emitter,
                    "unresolved_line": next((l.strip() for l in out.splitlines()
                                             if "unresolved=" in l), None)}

# Only native-capable platforms can run natively; others must refuse while
# template still executes.
run_native = {}
for plat, info in matrix.items():
    if info["emitter"]:
        continue
    r = subprocess.run([str(exe), "run", str(img), "--engine=native",
                        "--platform=" + plat], capture_output=True, text=True, env=env)
    run_native[plat] = {"refused": r.returncode != 0 and
                        "TRACK_UNRESOLVED" in (r.stdout + r.stderr)}

tpl = subprocess.run([str(exe), "run", str(img), "--engine=template"],
                     capture_output=True, text=True, env=env)

# Runtime fallbacks for old/special environments. Each must keep the same
# observable result as the default native path on an emitter platform.
FALLBACKS = ("JMS_NO_INLINE_LOAD", "JMS_NO_INLINE_STORE",
             "JMS_NO_INLINE_DISPATCH", "JMS_NO_DIV32",
             "JMS_NO_CALL_STACK", "JMS_NO_UMP")
fallbacks = {}
for name in FALLBACKS:
    fenv = dict(env)
    fenv[name] = "1"
    r = subprocess.run([str(exe), "run", str(img), "--engine=native"],
                       capture_output=True, text=True, env=fenv)
    out = r.stdout + r.stderr
    fallbacks[name] = {"ok": r.returncode == 0 and "result = 120" in out,
                       "result": next((l.strip() for l in out.splitlines()
                                       if "result =" in l), None)}

print(json.dumps({"suite": "platform", "matrix": matrix,
                  "native_refusal": run_native,
                  "runtime_fallbacks": fallbacks,
                  "known_broken": {
                      "JMS_OLD_ABI": "legacy diagnostic toggle: it re-enables "
                                     "the pre-CALL sync-in that clobbers "
                                     "argument registers; NOT a supported "
                                     "fallback. Use --engine=template instead."
                  },
                  "template_result": tpl.stdout.strip().splitlines()[-1]
                                     if tpl.stdout.strip() else "",
                  "note": "By default only x86-64 win64/sysv have emitters; "
                          "ARM64/RISC-V explicitly refuse native execution "
                          "(INV-1, TRACK_UNRESOLVED). Opt-in emitters "
                          "JMS_ARM64_EMITTER=1 / JMS_RISCV_EMITTER=1 enable "
                          "AArch64/RV64 machine code; see plan_list/P2. "
                          "Build-time fallbacks (JMS_NO_WIDE_REGS / "
                          "JMS_NO_TABLE_ADD / JMS_NO_STACK_ARRAY / "
                          "JMS_NO_RANGE_OPT / JMS_NO_RECUR_OPT / "
                          "JMS_NO_SUPERALLOC) require "
                          "rebuilding the image and are covered by "
                          "tests/run_tests.py."}))
