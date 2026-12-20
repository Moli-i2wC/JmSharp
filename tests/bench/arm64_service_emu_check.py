#!/usr/bin/env python3
"""Execute ARM64 code with a simulated service_step to verify the AAPCS64
service-call ABI (x0=self, w1=func, w2=pc, x3=slots, blr, w0=status).

The service stub is emulated in Python: on each `blr` we read the arguments,
apply the DIV/MOD for this program's IR (pc 2 = DIV r9/r0, pc 3 = MOD r9/r0),
write the result into the slots array, set w0=0 and skip the blr instruction.

Usage: python3 tests/bench/arm64_service_emu_check.py <bin> <image.msrt>
Requires: pip install capstone unicorn
"""
import json
import os
import struct
import subprocess
import sys

try:
    from capstone import Cs, CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN
    from unicorn import (Uc, UC_ARCH_ARM64, UC_MODE_LITTLE_ENDIAN,
                         UC_HOOK_CODE)
    from unicorn.arm64_const import (UC_ARM64_REG_X0, UC_ARM64_REG_X1,
                                     UC_ARM64_REG_X2, UC_ARM64_REG_X3,
                                     UC_ARM64_REG_X4, UC_ARM64_REG_SP,
                                     UC_ARM64_REG_LR, UC_ARM64_REG_PC)
except ImportError:
    print(json.dumps({"suite": "arm64-service-emu", "error": "pip install capstone unicorn"}))
    sys.exit(1)

binary, image = sys.argv[1], sys.argv[2]
env = dict(os.environ)
env.update({"JMS_ARM64_EMITTER": "1", "JMS_NO_UMP": "1",
            "JMS_DUMP_CODE": "0", "JMS_PLATFORM": "arm64"})
out = subprocess.run([binary, "native", image], capture_output=True,
                     text=True, env=env)
code_hex = next((line[5:] for line in out.stdout.splitlines()
                 if line.startswith("code=")), None)
if not code_hex:
    print(json.dumps({"suite": "arm64-service-emu", "error": "no code emitted",
                      "detail": out.stdout[-200:]}))
    sys.exit(1)
code = bytes.fromhex(code_hex)

md = Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN)
BASE, STACK, CTX = 0x100000, 0x200000, 0x10FC00
kRegOff = 112
mu = Uc(UC_ARCH_ARM64, UC_MODE_LITTLE_ENDIAN)
mu.mem_map(BASE, 0x10000); mu.mem_map(STACK, 0x10000)
mu.mem_write(BASE, code); mu.mem_write(CTX, bytes(1024))
# Initialize NativeContext's service fields so the emitted `ldr x0,[x19,#32]`
# and `ldr x4,[x19,#40]` load non-zero, identifiable values.
SELF_VAL = 0x12340000
STEP_VAL = 0x12345000
mu.mem_write(CTX + 32, struct.pack("<Q", SELF_VAL))
mu.mem_write(CTX + 40, struct.pack("<Q", STEP_VAL))
mu.reg_write(UC_ARM64_REG_X0, CTX)
mu.reg_write(UC_ARM64_REG_X1, 0)
mu.reg_write(UC_ARM64_REG_SP, STACK + 0x8000)
mu.reg_write(UC_ARM64_REG_LR, BASE + 0x1000)

service_calls = []

def hook(uc, addr, size, ud):
    # Detect `blr x4` (service_step pointer) at this address.
    insn = next(md.disasm(bytes(uc.mem_read(addr, 4)), addr), None)
    if not insn or insn.mnemonic != "blr":
        return
    x0 = uc.reg_read(UC_ARM64_REG_X0)   # self
    w1 = uc.reg_read(UC_ARM64_REG_X1) & 0xFFFFFFFF  # func index
    w2 = uc.reg_read(UC_ARM64_REG_X2) & 0xFFFFFFFF  # pc
    x3 = uc.reg_read(UC_ARM64_REG_X3)   # slots pointer
    x4 = uc.reg_read(UC_ARM64_REG_X4)   # service_step pointer
    # Simulate the service: slots[2]=r9, slots[0]=r0 (dividend held in r0
    # before the call for this program); DIV/MOD by 7.
    dividend = struct.unpack("<q", bytes(uc.mem_read(x3 + 0, 8)))[0]
    # IR: pc4 DIV d=r6 a=r0; pc6 MOD d=r5 a=r0 (divisor 7).
    if w2 == 4:    val, dst = dividend // 7, 6
    elif w2 == 6:  val, dst = dividend % 7, 5
    else:          val, dst = 0, 0
    uc.mem_write(x3 + dst * 8, struct.pack("<q", val))
    uc.reg_write(UC_ARM64_REG_X0, 0)                  # w0 = status 0
    uc.reg_write(UC_ARM64_REG_PC, addr + 4)           # skip blr
    service_calls.append({"pc": w2, "func": w1, "self": x0 == SELF_VAL,
                          "step": x4 == STEP_VAL, "slots": x3 == CTX + kRegOff,
                          "dividend": dividend, "result": val})

mu.hook_add(UC_HOOK_CODE, hook)
try:
    mu.emu_start(BASE, BASE + 0x1000)
    result = struct.unpack("<q", bytes(mu.mem_read(CTX + 8, 8)))[0]
except Exception as e:
    print(json.dumps({"suite": "arm64-service-emu", "error": str(e),
                      "calls": service_calls}))
    sys.exit(1)

ok = (result == 95 and len(service_calls) == 2 and
      all(c["self"] and c["step"] and c["slots"] for c in service_calls))
print(json.dumps({"suite": "arm64-service-emu", "result": result,
                  "service_calls": service_calls, "ok": ok}))
sys.exit(0 if ok else 1)
