#!/usr/bin/env python3
"""Execute RISC-V phase-15 inline dense dispatch in Unicorn.

Checks both TABLE_ADD (PC-relative literal pool + ld delta + add) and
TABLE_JUMP (auipc + ld byte delta + jalr x0), including the out-of-range
default arm, with ZERO service calls.

Usage: python3 tests/bench/riscv64_table_emu_check.py <bin> <image.msrt> [expected]
Requires: pip install capstone unicorn
"""
import json
import os
import struct
import subprocess
import sys

try:
    from capstone import Cs, CS_ARCH_RISCV, CS_MODE_RISCV64
    from unicorn import (Uc, UC_ARCH_RISCV, UC_MODE_RISCV64, UC_HOOK_CODE)
    from unicorn.riscv_const import (UC_RISCV_REG_X10, UC_RISCV_REG_X11,
                                     UC_RISCV_REG_X28, UC_RISCV_REG_RA,
                                     UC_RISCV_REG_SP, UC_RISCV_REG_PC)
except ImportError:
    print(json.dumps({"suite": "riscv64-table-emu", "error": "pip install capstone unicorn"}))
    sys.exit(1)

binary, image = sys.argv[1], sys.argv[2]
expected = int(sys.argv[3]) if len(sys.argv) > 3 else 200007
env = dict(os.environ)
env.update({"JMS_RISCV_EMITTER": "1", "JMS_NO_UMP": "1",
            "JMS_DUMP_CODE": "0", "JMS_PLATFORM": "riscv"})
out = subprocess.run([binary, "native", image, "--platform=riscv"],
                     capture_output=True, text=True, env=env)
code_hex = next((ln[5:] for ln in out.stdout.splitlines()
                 if ln.startswith("code=")), None)
if not code_hex:
    print(json.dumps({"suite": "riscv64-table-emu", "error": "no code emitted",
                      "detail": out.stdout[-200:]}))
    sys.exit(1)
code = bytes.fromhex(code_hex)

md = Cs(CS_ARCH_RISCV, CS_MODE_RISCV64)
md.skipdata = True   # inline literal pools are data, not instructions
insns = list(md.disasm(code, 0))
text = ["%s %s" % (i.mnemonic, i.op_str) for i in insns]
for key in ("auipc", "slli", "jr"):
    if not any(key in t for t in text):
        print(json.dumps({"suite": "riscv64-table-emu",
                          "error": "missing inline dispatch " + key,
                          "mnemonics": sorted(set(i.mnemonic for i in insns))}))
        sys.exit(1)

BASE, STACK, CTX, FRAME = 0x100000, 0x200000, 0x10FC00, 0x300000
SELF_VAL, STEP_VAL = 0x12340000, 0x12345000
mu = Uc(UC_ARCH_RISCV, UC_MODE_RISCV64)
for addr in (BASE, STACK, FRAME):
    mu.mem_map(addr, 0x10000)
mu.mem_write(BASE, code)
mu.mem_write(CTX, bytes(1024))
mu.mem_write(FRAME, bytes(4096))
mu.mem_write(CTX + 32, struct.pack("<Q", SELF_VAL))
mu.mem_write(CTX + 40, struct.pack("<Q", STEP_VAL))
mu.reg_write(UC_RISCV_REG_X10, CTX)             # a0 = ctx
mu.reg_write(UC_RISCV_REG_X11, FRAME)           # a1 = frame_base
mu.reg_write(UC_RISCV_REG_SP, STACK + 0x8000)
mu.reg_write(UC_RISCV_REG_RA, BASE + 0x1000)

service_calls = []
steps = [0]


def guard(uc, addr, size, ud):
    steps[0] += 1
    if steps[0] > 200000:
        raise RuntimeError("emulation step limit exceeded (infinite loop?)")
    insn = next(md.disasm(bytes(uc.mem_read(addr, 4)), addr), None)
    # TABLE_JUMP also uses jalr x0; only count the LP64D service ABI.
    if (insn and insn.mnemonic in ("jalr", "jr") and
            uc.reg_read(UC_RISCV_REG_X10) == SELF_VAL and
            uc.reg_read(UC_RISCV_REG_X28) == STEP_VAL):
        service_calls.append(addr - BASE)


mu.hook_add(UC_HOOK_CODE, guard)
try:
    mu.emu_start(BASE, BASE + 0x1000)
    result = struct.unpack("<q", bytes(mu.mem_read(CTX + 8, 8)))[0]
    error = struct.unpack("<i", bytes(mu.mem_read(CTX + 16, 4)))[0]
except Exception as e:
    print(json.dumps({"suite": "riscv64-table-emu", "error": str(e),
                      "calls": service_calls,
                      "pc": hex(mu.reg_read(UC_RISCV_REG_PC))}))
    sys.exit(1)

ok = (result == expected and error == 0 and not service_calls)
print(json.dumps({"suite": "riscv64-table-emu", "code_bytes": len(code),
                  "instructions": len(insns), "result": result,
                  "expected": expected, "error": error,
                  "service_calls": service_calls, "ok": ok}))
sys.exit(0 if ok else 1)
