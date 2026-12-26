#!/usr/bin/env python3
"""Execute RISC-V phase-12 inline-JAL CALL code in Unicorn (core_calls.msrt).

Checks the whole RV64 CALL path on an x86 host:
  - entry prologue (s0=ctx, s1=frame_base) vs non-entry prologue
  - frame-layer SPILL/RELOAD at [s1 + imm*8]
  - JAL ra PC-relative patching across the concatenated code page
  - depth guard (s1 vs ctx->load_desc.frame_limit)
  - a0 return-value propagation from callee to caller

Usage: python3 tests/bench/riscv64_call_emu_check.py <bin> <image.msrt> [expected]
Requires: pip install capstone unicorn
"""
import json
import os
import re
import struct
import subprocess
import sys

try:
    from capstone import Cs, CS_ARCH_RISCV, CS_MODE_RISCV64
    from unicorn import Uc, UC_ARCH_RISCV, UC_MODE_RISCV64
    from unicorn.riscv_const import (UC_RISCV_REG_X10, UC_RISCV_REG_X11,
                                     UC_RISCV_REG_RA, UC_RISCV_REG_SP)
except ImportError:
    print(json.dumps({"suite": "riscv64-call-emu", "error": "pip install capstone unicorn"}))
    sys.exit(1)

binary, image = sys.argv[1], sys.argv[2]
expected = int(sys.argv[3]) if len(sys.argv) > 3 else 120
env = dict(os.environ)
env.update({"JMS_NO_UMP": "1", "JMS_DUMP_CODE": "0",
            "JMS_PLATFORM": "riscv", "JMS_RISCV_EMITTER": "1"})

# --- parse IR image: entry, function count, spill sizes, CALL targets -------
dump = subprocess.run([binary, "dump", image], capture_output=True, text=True)
if dump.returncode:
    print(json.dumps({"suite": "riscv64-call-emu", "error": "dump failed"}))
    sys.exit(1)
m = re.search(r"entry=(\d+)\s+funcs=(\d+)", dump.stdout)
if not m:
    print(json.dumps({"suite": "riscv64-call-emu", "error": "no image header"}))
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

# --- collect each function's RV64 bytes + patch JAL ra placeholders ---------
md = Cs(CS_ARCH_RISCV, CS_MODE_RISCV64)
offsets, fcode = [], []
for i in range(nfuncs):
    e = dict(env, JMS_DUMP_CODE=str(i))
    out = subprocess.run([binary, "native", image, "--platform=riscv",
                          f"--entry-index={entry}"],
                         capture_output=True, text=True, env=e)
    code_hex = next((ln[5:] for ln in out.stdout.splitlines()
                     if ln.startswith("code=")), None)
    if not code_hex:
        print(json.dumps({"suite": "riscv64-call-emu", "error": "no RV64 code",
                          "func": i, "detail": out.stdout[-200:]}))
        sys.exit(1)
    fcode.append(bytes.fromhex(code_hex))
for i, c in enumerate(fcode):
    offsets.append(sum(len(x) for x in fcode[:i]))
code = bytearray(b"".join(fcode))
jal_patches = []
for i, c in enumerate(fcode):
    # capstone prints `jal <target>` for rd=ra and `j <target>` for rd=x0.
    jals = [ins.address for ins in md.disasm(c, 0)
            if ins.mnemonic == "jal"]
    if len(jals) != len(calls[i]):
        print(json.dumps({"suite": "riscv64-call-emu", "error": "JAL count mismatch",
                          "func": i, "jal": len(jals), "ir_calls": len(calls[i]),
                          "mnemonics": [x.mnemonic + " " + x.op_str
                                        for x in md.disasm(c, 0)]}))
        sys.exit(1)
    for at, callee in zip(jals, calls[i]):
        if callee >= nfuncs:
            print(json.dumps({"suite": "riscv64-call-emu", "error": "bad callee"}))
            sys.exit(1)
        rel = offsets[callee] - (offsets[i] + at)
        # J-type: imm[20|10:1|11|19:12] = rel (signed, even, +-1 MiB).
        u = rel & 0x1FFFFF
        insn = (0x000000EF | ((u >> 20) << 31) | (((u >> 1) & 0x3FF) << 21) |
                (((u >> 11) & 1) << 20) | (((u >> 12) & 0xFF) << 12) | (1 << 7))
        struct.pack_into("<I", code, offsets[i] + at, insn)
        jal_patches.append({"from": i, "to": callee, "bytes": rel})

if any(ins.mnemonic == "jalr" and "ra" in ins.op_str
       for ins in md.disasm(bytes(code), 0)):
    print(json.dumps({"suite": "riscv64-call-emu",
                      "error": "CALL was not emitted inline (indirect jalr ra found)"}))
    sys.exit(1)

# NativeContext offsets: frame_limit=96, error=16, result=8, regs=112
CTX_LIMIT_OFF = 104
CTX_ERROR_OFF = 16
CTX_RESULT_OFF = 8
stride = max(max(spills), 1) * 8
FRAME = 0x300000
BASE, STACK, CTX = 0x100000, 0x200000, 0x10FC00
END = BASE + len(code)


def make_uc(limit):
    uc = Uc(UC_ARCH_RISCV, UC_MODE_RISCV64)
    for addr, size in ((BASE, 0x10000), (STACK, 0x10000), (FRAME, 0x10000)):
        uc.mem_map(addr, size)
    uc.mem_write(BASE, bytes(code))
    uc.mem_write(CTX, bytes(1024))
    uc.mem_write(FRAME, bytes(4096))
    uc.mem_write(CTX + CTX_LIMIT_OFF, struct.pack("<Q", limit))
    uc.reg_write(UC_RISCV_REG_X10, CTX)             # a0 = ctx
    uc.reg_write(UC_RISCV_REG_X11, FRAME)           # a1 = frame_base
    uc.reg_write(UC_RISCV_REG_SP, STACK + 0x8000)
    uc.reg_write(UC_RISCV_REG_RA, END)
    return uc


mu = make_uc(FRAME + 63 * stride)
try:
    mu.emu_start(BASE + offsets[entry], END)
    result = struct.unpack("<q", bytes(mu.mem_read(CTX + CTX_RESULT_OFF, 8)))[0]
    error = struct.unpack("<i", bytes(mu.mem_read(CTX + CTX_ERROR_OFF, 4)))[0]
except Exception as e:
    print(json.dumps({"suite": "riscv64-call-emu", "error": str(e),
                      "calls": jal_patches}))
    sys.exit(1)

# Depth guard: frame_limit == frame_base rejects the first CALL with error=2.
mu2 = make_uc(FRAME)
mu2.emu_start(BASE + offsets[entry], END)
guard_error = struct.unpack("<i", bytes(mu2.mem_read(CTX + CTX_ERROR_OFF, 4)))[0]

ok = (result == expected and error == 0 and guard_error == 2)
print(json.dumps({"suite": "riscv64-call-emu", "code_bytes": len(code),
                  "instructions": len(list(md.disasm(bytes(code), 0))),
                  "jal_patches": jal_patches, "result": result,
                  "expected": expected, "guard_error": guard_error, "ok": ok}))
sys.exit(0 if ok else 1)
