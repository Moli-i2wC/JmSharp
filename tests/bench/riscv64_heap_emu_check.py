#!/usr/bin/env python3
"""Execute RISC-V phase-14 inline heap LOAD/STORE in Unicorn.

Builds a fake ctx->load_desc (blocks_base) plus MemoryPool::Block array
(stride 56, data@0, state@9, size@32) and runs the emitted RV64 code.
Normal mode: result = 40, only POOL_ALLOC takes the service path, and
Block[0].data holds [0,10,20,30]. `--oob` verifies the service fallback.

Usage: python3 tests/bench/riscv64_heap_emu_check.py <bin> <image.msrt> [expected] [--oob]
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
    from unicorn import (Uc, UC_ARCH_RISCV, UC_MODE_RISCV64, UC_HOOK_CODE)
    from unicorn.riscv_const import (UC_RISCV_REG_X10, UC_RISCV_REG_X11,
                                     UC_RISCV_REG_X12, UC_RISCV_REG_X13,
                                     UC_RISCV_REG_X28, UC_RISCV_REG_RA,
                                     UC_RISCV_REG_SP, UC_RISCV_REG_PC)
except ImportError:
    print(json.dumps({"suite": "riscv64-heap-emu", "error": "pip install capstone unicorn"}))
    sys.exit(1)

args = [a for a in sys.argv[1:] if a != "--oob"]
oob = "--oob" in sys.argv[1:]
binary, image = args[0], args[1]
expected = int(args[2]) if len(args) > 2 else (2 if oob else 40)

env = dict(os.environ)
env.update({"JMS_RISCV_EMITTER": "1", "JMS_NO_UMP": "1",
            "JMS_DUMP_CODE": "0", "JMS_PLATFORM": "riscv"})
out = subprocess.run([binary, "native", image, "--platform=riscv"],
                     capture_output=True, text=True, env=env)
code_hex = next((ln[5:] for ln in out.stdout.splitlines()
                 if ln.startswith("code=")), None)
if not code_hex:
    print(json.dumps({"suite": "riscv64-heap-emu", "error": "no code emitted",
                      "detail": out.stdout[-200:]}))
    sys.exit(1)
code = bytes.fromhex(code_hex)

md = Cs(CS_ARCH_RISCV, CS_MODE_RISCV64)
insns = list(md.disasm(code, 0))
if not any(i.mnemonic == "lbu" and "9(t2)" in i.op_str for i in insns):
    print(json.dumps({"suite": "riscv64-heap-emu",
                      "error": "missing FLASH-state guard lbu t?, 0x9(t2)"}))
    sys.exit(1)
if not any(i.mnemonic == "ld" and "0x38(s0)" in i.op_str for i in insns):
    print(json.dumps({"suite": "riscv64-heap-emu",
                      "error": "missing blocks_base load [s0, #0x38]"}))
    sys.exit(1)

dump = subprocess.run([binary, "dump", image], capture_output=True, text=True)
ir = []
for line in dump.stdout.splitlines():
    m = re.match(r"\s+(\d{4})\s+(\S+)\s+d=(r\d+|-)\s+a=(\S+)\s+b=(\S+)\s+imm=(-?\d+)", line)
    if m:
        ir.append({"pc": int(m.group(1)), "op": m.group(2),
                   "d": m.group(3), "imm": int(m.group(6))})
pool_pcs = {i["pc"] for i in ir if i["op"] == "POOL_ALLOC"}
heap_pcs = {i["pc"] for i in ir if i["op"] in ("LOAD", "STORE")}

LD_BLOCKS_BASE = 56
CTX_RESULT, CTX_ERROR, CTX_REGS = 8, 16, 112
B_DATA, B_STATE, B_SIZE, B_STRIDE = 0, 9, 32, 56
PAGE = 0x10000
BASE, STACK, CTX, ARENA, DATA, FRAME = 0x100000, 0x200000, 0x10FC00, 0x300000, 0x400000, 0x500000
SELF_VAL, STEP_VAL = 0x12340000, 0x12345000

mu = Uc(UC_ARCH_RISCV, UC_MODE_RISCV64)
for addr in (BASE, STACK, ARENA, DATA, FRAME):
    mu.mem_map(addr, PAGE)
mu.mem_write(BASE, code)
mu.mem_write(CTX, bytes(240))
mu.mem_write(CTX + 32, struct.pack("<Q", SELF_VAL))
mu.mem_write(CTX + 40, struct.pack("<Q", STEP_VAL))
mu.mem_write(CTX + LD_BLOCKS_BASE, struct.pack("<Q", ARENA))
mu.mem_write(CTX + 104, struct.pack("<Q", FRAME))  # stack_base (unused here)

NBLOCKS = 4
for k in range(NBLOCKS):
    b = ARENA + k * B_STRIDE
    mu.mem_write(b + B_DATA, struct.pack("<Q", DATA + k * 32))
    mu.mem_write(b + B_STATE, b"\x00")             # RAM
    mu.mem_write(b + B_SIZE, struct.pack("<I", 32))
mu.mem_write(DATA, bytes(NBLOCKS * 32))

mu.reg_write(UC_RISCV_REG_X10, CTX)          # a0 = ctx
mu.reg_write(UC_RISCV_REG_X11, FRAME)        # a1 = frame_base
mu.reg_write(UC_RISCV_REG_SP, STACK + 0x8000)
mu.reg_write(UC_RISCV_REG_RA, BASE + 0x1000)

service_pcs = []
alloc_next = [1]


def hook(uc, addr, size, ud):
    insn = next(md.disasm(bytes(uc.mem_read(addr, 4)), addr), None)
    if not insn or insn.mnemonic not in ("jalr", "jr"):
        return
    pc = uc.reg_read(UC_RISCV_REG_X12) & 0xFFFFFFFF
    slots = uc.reg_read(UC_RISCV_REG_X13)
    service_pcs.append(pc)
    if pc in pool_pcs:
        idx = alloc_next[0]
        alloc_next[0] += 1
        handle = (0xFF << 48) | idx            # HT_RAW, 1-based block index
        dst = int(ir[pc]["d"][1:])
        uc.mem_write(slots + dst * 8, struct.pack("<q", handle))
        uc.reg_write(UC_RISCV_REG_X10, 0)
        uc.reg_write(UC_RISCV_REG_PC, addr + 4)
    else:
        uc.reg_write(UC_RISCV_REG_X10, 1)
        uc.reg_write(UC_RISCV_REG_PC, addr + 4)


steps = [0]


def step_guard(uc, addr, size, ud):
    steps[0] += 1
    if steps[0] > 200000:
        raise RuntimeError("emulation step limit exceeded (infinite loop?)")


mu.hook_add(UC_HOOK_CODE, step_guard)
mu.hook_add(UC_HOOK_CODE, hook)
try:
    mu.emu_start(BASE, BASE + 0x1000)
    result = struct.unpack("<q", bytes(mu.mem_read(CTX + CTX_RESULT, 8)))[0]
    error = struct.unpack("<i", bytes(mu.mem_read(CTX + CTX_ERROR, 4)))[0]
    cells = list(struct.unpack("<4q", bytes(mu.mem_read(DATA, 32))))
except Exception as e:
    print(json.dumps({"suite": "riscv64-heap-emu", "error": str(e),
                      "service_pcs": service_pcs,
                      "pc": hex(mu.reg_read(UC_RISCV_REG_PC))}))
    sys.exit(1)

if oob:
    ok = bool(heap_pcs & set(service_pcs))
    info = {"suite": "riscv64-heap-emu", "mode": "oob", "code_bytes": len(code),
            "service_pcs": service_pcs, "heap_pcs": sorted(heap_pcs),
            "result": result, "error": error, "ok": ok}
else:
    ok = (result == expected and error == 0 and
          set(service_pcs) == pool_pcs and cells == [0, 10, 20, 30])
    info = {"suite": "riscv64-heap-emu", "code_bytes": len(code),
            "instructions": len(insns), "result": result,
            "expected": expected, "error": error, "cells": cells,
            "service_pcs": service_pcs, "ok": ok}
print(json.dumps(info))
sys.exit(0 if ok else 1)
