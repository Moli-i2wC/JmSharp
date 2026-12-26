#!/usr/bin/env python3
"""Execute ARM64 inline-BL CALL code in Unicorn (core_calls.msrt, expect 120).

This checks the whole phase-5 CALL path locally on an x86 host:
  - entry prologue (x19=ctx, x20=frame_base) vs non-entry prologue
  - frame-layer SPILL/RELOAD at [x20 + imm*8]
  - BL word-relative patching across the concatenated code page
  - depth guard (x20 vs ctx->load_desc.frame_limit)
  - x0 return-value propagation from callee to caller

Usage: python3 tests/bench/arm64_call_emu_check.py <bin> <image.msrt> [expected]
Requires: pip install capstone unicorn
"""
import json
import os
import re
import struct
import subprocess
import sys

try:
    from capstone import Cs, CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN
    from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_LITTLE_ENDIAN
    from unicorn.arm64_const import (UC_ARM64_REG_X0, UC_ARM64_REG_X1,
                                     UC_ARM64_REG_SP, UC_ARM64_REG_LR)
except ImportError:
    print(json.dumps({"suite": "arm64-call-emu", "error": "pip install capstone unicorn"}))
    sys.exit(1)

binary, image = sys.argv[1], sys.argv[2]
expected = int(sys.argv[3]) if len(sys.argv) > 3 else 120
env = dict(os.environ)
env.update({"JMS_NO_UMP": "1", "JMS_DUMP_CODE": "0",
            "JMS_PLATFORM": "arm64", "JMS_ARM64_EMITTER": "1"})

# --- parse IR image: entry, function count, spill sizes, CALL targets -------
dump = subprocess.run([binary, "dump", image], capture_output=True, text=True)
if dump.returncode:
    print(json.dumps({"suite": "arm64-call-emu", "error": "dump failed"}))
    sys.exit(1)
m = re.search(r"entry=(\d+)\s+funcs=(\d+)", dump.stdout)
if not m:
    print(json.dumps({"suite": "arm64-call-emu", "error": "no image header"}))
    sys.exit(1)
entry, nfuncs = int(m.group(1)), int(m.group(2))
spills, calls = [], []
cur = -1
for line in dump.stdout.splitlines():
    fm = re.match(r"\[(\d+)\]\s+\S+\s+insts=(\d+)\s+regs=(\d+)\s+spill=(\d+)", line)
    if fm:
        cur = int(fm.group(1))
        spills.append(int(fm.group(4)))
        calls.append([])
        continue
    im = re.match(r"\s+(\d{4})\s+(\S+)\s+.*?imm=(-?\d+)", line)
    if im and cur >= 0 and im.group(2) == "CALL":
        calls[cur].append(int(im.group(3)))
assert len(spills) == nfuncs

# --- collect each function's AArch64 bytes + patch BLs ----------------------
md = Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN)
offsets, fcode = [], []
for i in range(nfuncs):
    e = dict(env, JMS_DUMP_CODE=str(i))
    out = subprocess.run([binary, "native", image, "--platform=arm64",
                          f"--entry-index={entry}"],
                         capture_output=True, text=True, env=e)
    code_hex = next((ln[5:] for ln in out.stdout.splitlines()
                     if ln.startswith("code=")), None)
    if not code_hex:
        print(json.dumps({"suite": "arm64-call-emu", "error": "no ARM64 code",
                          "func": i, "detail": out.stdout[-200:]}))
        sys.exit(1)
    fcode.append(bytes.fromhex(code_hex))
for i, c in enumerate(fcode):
    offsets.append(sum(len(x) for x in fcode[:i]))
code = bytearray(b"".join(fcode))
bl_patches = []
for i, c in enumerate(fcode):
    bls = [ins.address for ins in md.disasm(c, 0) if ins.mnemonic == "bl"]
    if len(bls) != len(calls[i]):
        print(json.dumps({"suite": "arm64-call-emu", "error": "BL count mismatch",
                          "func": i, "bl": len(bls), "ir_calls": len(calls[i])}))
        sys.exit(1)
    for at, callee in zip(bls, calls[i]):
        if callee >= nfuncs:
            print(json.dumps({"suite": "arm64-call-emu", "error": "bad callee"}))
            sys.exit(1)
        words = (offsets[callee] - (offsets[i] + at)) // 4
        insn = 0x94000000 | (words & 0x03FFFFFF)
        struct.pack_into("<I", code, offsets[i] + at, insn)
        bl_patches.append({"from": i, "to": callee, "words": words})

anomalies = [f"{ins.mnemonic} {ins.op_str}" for ins in md.disasm(bytes(code), 0)
             if "!" in ins.op_str or ins.mnemonic in ("ldnp", "stnp", "sttr", "ldtr")]
if anomalies:
    print(json.dumps({"suite": "arm64-call-emu", "anomalies": anomalies}))
    sys.exit(1)
if any(ins.mnemonic == "blr" for ins in md.disasm(bytes(code), 0)):
    print(json.dumps({"suite": "arm64-call-emu",
                      "error": "CALL was not emitted inline (service blr found)"}))
    sys.exit(1)

# NativeContext offsets: frame_limit=96, error=16, result=8, regs=112
CTX_LIMIT_OFF = 104
CTX_ERROR_OFF = 16
CTX_RESULT_OFF = 8
stride = max(max(spills), 1) * 8
FRAME = 0x300000
BASE, STACK, CTX = 0x100000, 0x200000, 0x10FC00
END = BASE + len(code)
mu = Uc(UC_ARCH_ARM64, UC_MODE_LITTLE_ENDIAN)
mu.mem_map(BASE, 0x10000)
mu.mem_map(STACK, 0x10000)
mu.mem_map(FRAME, 0x10000)
mu.mem_write(BASE, bytes(code))
mu.mem_write(CTX, bytes(1024))
mu.mem_write(FRAME, bytes(4096))
mu.mem_write(CTX + CTX_LIMIT_OFF, struct.pack("<Q", FRAME + 63 * stride))
mu.reg_write(UC_ARM64_REG_X0, CTX)
mu.reg_write(UC_ARM64_REG_X1, FRAME)
mu.reg_write(UC_ARM64_REG_SP, STACK + 0x8000)
mu.reg_write(UC_ARM64_REG_LR, END)
try:
    mu.emu_start(BASE + offsets[entry], END)
    result = struct.unpack("<q", bytes(mu.mem_read(CTX + CTX_RESULT_OFF, 8)))[0]
    error = struct.unpack("<i", bytes(mu.mem_read(CTX + CTX_ERROR_OFF, 4)))[0]
except Exception as e:
    print(json.dumps({"suite": "arm64-call-emu", "error": str(e),
                      "calls": bl_patches}))
    sys.exit(1)

# Depth guard: frame_limit == frame_base rejects the first CALL with error=2.
mu2 = Uc(UC_ARCH_ARM64, UC_MODE_LITTLE_ENDIAN)
for addr, size in ((BASE, 0x10000), (STACK, 0x10000), (FRAME, 0x10000)):
    mu2.mem_map(addr, size)
mu2.mem_write(BASE, bytes(code))
mu2.mem_write(CTX, bytes(1024))
mu2.mem_write(FRAME, bytes(4096))
mu2.mem_write(CTX + CTX_LIMIT_OFF, struct.pack("<Q", FRAME))
mu2.reg_write(UC_ARM64_REG_X0, CTX)
mu2.reg_write(UC_ARM64_REG_X1, FRAME)
mu2.reg_write(UC_ARM64_REG_SP, STACK + 0x8000)
mu2.reg_write(UC_ARM64_REG_LR, END)
mu2.emu_start(BASE + offsets[entry], END)
guard_error = struct.unpack("<i", bytes(mu2.mem_read(CTX + CTX_ERROR_OFF, 4)))[0]

ok = (result == expected and error == 0 and guard_error == 2)
print(json.dumps({"suite": "arm64-call-emu", "code_bytes": len(code),
                  "instructions": len(list(md.disasm(bytes(code), 0))),
                  "bl_patches": bl_patches, "result": result,
                  "expected": expected, "guard_error": guard_error, "ok": ok}))
sys.exit(0 if ok else 1)
