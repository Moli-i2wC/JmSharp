#!/usr/bin/env python3
"""Execute ARM64 phase-9 inline heap LOAD/STORE in Unicorn.

Builds a fake `ctx->load_desc` (blocks_base) plus MemoryPool::Block array
(stride 56, data@0, state@9, size@32) and runs the emitted AArch64 code.
The layout constants are printed by an offsetof probe compiled with the same
headers (build/_probe.cpp); the generated code must load `[x19, #56]`,
`ldrb [x2, #9]` and `ldr w3, [x2, #32]`.

Normal mode: result = 40, only POOL_ALLOC takes the service path (no LOAD /
STORE service call), and Block[0].data holds [0,10,20,30].
`--oob`: an out-of-bounds index must jump to the fixed service stub; the
hook reports an error and the check only requires that a LOAD/STORE pc
reached the service path.

Usage: python3 tests/bench/arm64_heap_emu_check.py <bin> <image.msrt> [expected] [--oob]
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
    from unicorn import (Uc, UC_ARCH_ARM64, UC_MODE_LITTLE_ENDIAN, UC_HOOK_CODE)
    from unicorn.arm64_const import (UC_ARM64_REG_X0, UC_ARM64_REG_X1,
                                     UC_ARM64_REG_X2, UC_ARM64_REG_X3,
                                     UC_ARM64_REG_SP, UC_ARM64_REG_LR,
                                     UC_ARM64_REG_PC)
except ImportError:
    print(json.dumps({"suite": "arm64-heap-emu",
                      "error": "pip install capstone unicorn"}))
    sys.exit(1)

args = [a for a in sys.argv[1:] if a != "--oob"]
oob = "--oob" in sys.argv[1:]
binary, image = args[0], args[1]
expected = int(args[2]) if len(args) > 2 else (2 if oob else 40)

env = dict(os.environ)
env.update({"JMS_ARM64_EMITTER": "1", "JMS_NO_UMP": "1",
            "JMS_DUMP_CODE": "0", "JMS_PLATFORM": "arm64"})
out = subprocess.run([binary, "native", image, "--platform=arm64"],
                     capture_output=True, text=True, env=env)
code_hex = next((ln[5:] for ln in out.stdout.splitlines()
                 if ln.startswith("code=")), None)
if not code_hex:
    print(json.dumps({"suite": "arm64-heap-emu", "error": "no code emitted",
                      "detail": out.stdout[-200:]}))
    sys.exit(1)
code = bytes.fromhex(code_hex)

md = Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN)
md.skipdata = True
insns = list(md.disasm(code, 0))
if not any(i.mnemonic == "ldrb" and "[x2, #9]" in i.op_str for i in insns):
    print(json.dumps({"suite": "arm64-heap-emu",
                      "error": "missing FLASH-state guard ldrb w?, [x2, #9]"}))
    sys.exit(1)
if not any(i.mnemonic == "ldr" and "[x19, #0x38]" in i.op_str for i in insns):
    print(json.dumps({"suite": "arm64-heap-emu",
                      "error": "missing blocks_base load [x19, #0x38]"}))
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

# Layout (x86-64 MinGW / Itanium ABI from build/_probe.exe, same POD layout
# under Linux GCC): ctx.load_desc.blocks_base @56, result @8, error @16,
# regs @112; Block { data@0, state@9 (byte), size@32 (u32), stride 56 }.
LD_BLOCKS_BASE = 56
CTX_RESULT, CTX_ERROR, CTX_REGS = 8, 16, 112
B_DATA, B_STATE, B_SIZE, B_STRIDE = 0, 9, 32, 56
PAGE = 0x10000
BASE, STACK, CTX, ARENA, DATA, FRAME = 0x100000, 0x200000, 0x10FC00, 0x300000, 0x400000, 0x500000

mu = Uc(UC_ARCH_ARM64, UC_MODE_LITTLE_ENDIAN)
# CTX sits inside the BASE page at +0xFC00 (same layout as the other emu
# checks); it is not mapped separately.
for addr in (BASE, STACK, ARENA, DATA, FRAME):
    mu.mem_map(addr, PAGE)
mu.mem_write(BASE, code)
mu.mem_write(CTX, bytes(240))
mu.mem_write(CTX + LD_BLOCKS_BASE, struct.pack("<Q", ARENA))
mu.mem_write(CTX + 104, struct.pack("<Q", FRAME))  # stack_base (unused here)

NBLOCKS = 4
for k in range(NBLOCKS):
    b = ARENA + k * B_STRIDE
    mu.mem_write(b + B_DATA, struct.pack("<Q", DATA + k * 32))
    mu.mem_write(b + B_STATE, b"\x00")             # RAM
    mu.mem_write(b + B_SIZE, struct.pack("<I", 32))
mu.mem_write(DATA, bytes(NBLOCKS * 32))

mu.reg_write(UC_ARM64_REG_X0, CTX)
mu.reg_write(UC_ARM64_REG_X1, FRAME)
mu.reg_write(UC_ARM64_REG_SP, STACK + 0x8000)
mu.reg_write(UC_ARM64_REG_LR, BASE + 0x1000)

service_pcs = []
alloc_next = [1]


def hook(uc, addr, size, ud):
    insn = next(md.disasm(bytes(uc.mem_read(addr, 4)), addr), None)
    if not insn or insn.mnemonic != "blr":
        return
    pc = uc.reg_read(UC_ARM64_REG_X2) & 0xFFFFFFFF
    slots = uc.reg_read(UC_ARM64_REG_X3)
    service_pcs.append(pc)
    if pc in pool_pcs:
        idx = alloc_next[0]
        alloc_next[0] += 1
        handle = (0xFF << 48) | idx            # HT_RAW, 1-based block index
        dst = int(ir[pc]["d"][1:])
        uc.mem_write(slots + dst * 8, struct.pack("<q", handle))
        uc.reg_write(UC_ARM64_REG_X0, 0)
        uc.reg_write(UC_ARM64_REG_PC, addr + 4)
    else:
        # Any non-POOL service call is a slow-path fallback (expected in --oob).
        uc.reg_write(UC_ARM64_REG_X0, 1)
        uc.reg_write(UC_ARM64_REG_PC, addr + 4)


mu.hook_add(UC_HOOK_CODE, hook)
try:
    mu.emu_start(BASE, BASE + 0x1000)
    result = struct.unpack("<q", bytes(mu.mem_read(CTX + CTX_RESULT, 8)))[0]
    error = struct.unpack("<i", bytes(mu.mem_read(CTX + CTX_ERROR, 4)))[0]
    cells = list(struct.unpack("<4q", bytes(mu.mem_read(DATA, 32))))
except Exception as e:
    print(json.dumps({"suite": "arm64-heap-emu", "error": str(e),
                      "service_pcs": service_pcs,
                      "pc": hex(mu.reg_read(UC_ARM64_REG_PC))}))
    sys.exit(1)

if oob:
    ok = bool(heap_pcs & set(service_pcs))
    info = {"suite": "arm64-heap-emu", "mode": "oob", "code_bytes": len(code),
            "service_pcs": service_pcs, "heap_pcs": sorted(heap_pcs),
            "result": result, "error": error, "ok": ok}
else:
    ok = (result == expected and error == 0 and
          set(service_pcs) == pool_pcs and cells == [0, 10, 20, 30])
    info = {"suite": "arm64-heap-emu", "code_bytes": len(code),
            "instructions": len(insns), "result": result,
            "expected": expected, "error": error, "cells": cells,
            "service_pcs": service_pcs, "ok": ok}
print(json.dumps(info))
sys.exit(0 if ok else 1)
