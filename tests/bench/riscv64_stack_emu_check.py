#!/usr/bin/env python3
"""Execute RISC-V phase-14 inline stack arrays + SHL/SHR in Unicorn.

Checks indexed STACK_STORE / STACK_LOAD through ctx->load_desc.stack_base
with ZERO service calls beyond POOL_ALLOC, and verifies the backing array.

Usage: python3 tests/bench/riscv64_stack_emu_check.py <bin> <image.msrt> [expected]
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
    print(json.dumps({"suite": "riscv64-stack-emu", "error": "pip install capstone unicorn"}))
    sys.exit(1)

binary, image = sys.argv[1], sys.argv[2]
expected = int(sys.argv[3]) if len(sys.argv) > 3 else 168
env = dict(os.environ)
env.update({"JMS_RISCV_EMITTER": "1", "JMS_NO_UMP": "1",
            "JMS_DUMP_CODE": "0", "JMS_PLATFORM": "riscv"})
out = subprocess.run([binary, "native", image, "--platform=riscv"],
                     capture_output=True, text=True, env=env)
code_hex = next((ln[5:] for ln in out.stdout.splitlines()
                 if ln.startswith("code=")), None)
if not code_hex:
    print(json.dumps({"suite": "riscv64-stack-emu", "error": "no code emitted",
                      "detail": out.stdout[-200:]}))
    sys.exit(1)
code = bytes.fromhex(code_hex)

md = Cs(CS_ARCH_RISCV, CS_MODE_RISCV64)
insns = list(md.disasm(code, 0))
mnemonics = [i.mnemonic for i in insns]
for group in (("ld",), ("sd",), ("slli", "sll")):
    if not any(w in mnemonics for w in group):
        print(json.dumps({"suite": "riscv64-stack-emu",
                          "error": "missing any of " + "/".join(group),
                          "mnemonics": sorted(set(mnemonics))}))
        sys.exit(1)
if not any(i.mnemonic == "ld" and "0x70(s0)" in i.op_str for i in insns):
    print(json.dumps({"suite": "riscv64-stack-emu",
                      "error": "missing stack_base load [s0, #0x70]"}))
    sys.exit(1)

dump = subprocess.run([binary, "dump", image], capture_output=True, text=True)
ir = []
for line in dump.stdout.splitlines():
    m = re.match(r"\s+(\d{4})\s+(\S+)\s+d=(r\d+|-)\s+a=(\S+)\s+b=(\S+)\s+imm=(-?\d+)", line)
    if m:
        ir.append({"pc": int(m.group(1)), "op": m.group(2), "d": m.group(3)})
pool_pcs = {i["pc"] for i in ir if i["op"] == "POOL_ALLOC"}

BASE, STACK, CTX, FRAME, ARRAY = 0x100000, 0x200000, 0x10FC00, 0x300000, 0x400000
SELF_VAL, STEP_VAL = 0x12340000, 0x12345000
mu = Uc(UC_ARCH_RISCV, UC_MODE_RISCV64)
for addr in (BASE, STACK, FRAME, ARRAY):
    mu.mem_map(addr, 0x10000)
mu.mem_write(BASE, code)
mu.mem_write(CTX, bytes(1024))
mu.mem_write(FRAME, bytes(4096))
mu.mem_write(ARRAY, bytes(256))
mu.mem_write(CTX + 32, struct.pack("<Q", SELF_VAL))
mu.mem_write(CTX + 40, struct.pack("<Q", STEP_VAL))
mu.mem_write(CTX + 112, struct.pack("<Q", ARRAY))   # load_desc.stack_base
mu.reg_write(UC_RISCV_REG_X10, CTX)          # a0 = ctx
mu.reg_write(UC_RISCV_REG_X11, FRAME)        # a1 = frame_base
mu.reg_write(UC_RISCV_REG_SP, STACK + 0x8000)
mu.reg_write(UC_RISCV_REG_RA, BASE + 0x1000)

service_pcs = []


def hook(uc, addr, size, ud):
    insn = next(md.disasm(bytes(uc.mem_read(addr, 4)), addr), None)
    if not insn or insn.mnemonic not in ("jalr", "jr"):
        return
    pc = uc.reg_read(UC_RISCV_REG_X12) & 0xFFFFFFFF
    slots = uc.reg_read(UC_RISCV_REG_X13)
    service_pcs.append(pc)
    if pc not in pool_pcs:
        return
    dst = int(ir[pc]["d"][1:])
    uc.mem_write(slots + dst * 8, struct.pack("<q", 0x1234))  # dummy handle
    uc.reg_write(UC_RISCV_REG_X10, 0)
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
    result = struct.unpack("<q", bytes(mu.mem_read(CTX + 8, 8)))[0]
    error = struct.unpack("<i", bytes(mu.mem_read(CTX + 16, 4)))[0]
    arr = list(struct.unpack("<8q", bytes(mu.mem_read(ARRAY, 64))))
except Exception as e:
    print(json.dumps({"suite": "riscv64-stack-emu", "error": str(e),
                      "service_pcs": service_pcs,
                      "pc": hex(mu.reg_read(UC_RISCV_REG_PC))}))
    sys.exit(1)

want_arr = [i * 3 for i in range(8)]
ok = (result == expected and error == 0 and arr == want_arr and
      set(service_pcs) == pool_pcs)
print(json.dumps({"suite": "riscv64-stack-emu", "code_bytes": len(code),
                  "instructions": len(insns), "result": result,
                  "expected": expected, "error": error, "array": arr,
                  "service_pcs": service_pcs, "ok": ok}))
sys.exit(0 if ok else 1)
