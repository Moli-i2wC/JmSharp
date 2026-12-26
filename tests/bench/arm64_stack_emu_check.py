#!/usr/bin/env python3
"""Execute ARM64 phase-8 inline stack arrays in Unicorn.

Checks indexed STACK_STORE / STACK_LOAD through ctx->load_desc.stack_base
with ZERO service calls (`blr` must never appear), and verifies the backing
array contents after execution.

Usage: python3 tests/bench/arm64_stack_emu_check.py <bin> <image.msrt> [expected]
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
    print(json.dumps({"suite": "arm64-stack-emu", "error": "pip install capstone unicorn"}))
    sys.exit(1)

binary, image = sys.argv[1], sys.argv[2]
expected = int(sys.argv[3]) if len(sys.argv) > 3 else 168
env = dict(os.environ)
env.update({"JMS_ARM64_EMITTER": "1", "JMS_NO_UMP": "1",
            "JMS_DUMP_CODE": "0", "JMS_PLATFORM": "arm64"})
out = subprocess.run([binary, "native", image, "--platform=arm64"],
                     capture_output=True, text=True, env=env)
code_hex = next((ln[5:] for ln in out.stdout.splitlines()
                 if ln.startswith("code=")), None)
if not code_hex:
    print(json.dumps({"suite": "arm64-stack-emu", "error": "no code emitted",
                      "detail": out.stdout[-200:]}))
    sys.exit(1)
code = bytes.fromhex(code_hex)

md = Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN)
md.skipdata = True
insns = list(md.disasm(code, 0))
if not any(i.mnemonic == "ldr" and "[x19, #0x70]" in i.op_str for i in insns):
    print(json.dumps({"suite": "arm64-stack-emu",
                      "error": "missing stack_base load [x19, #0x70]"}))
    sys.exit(1)

# Parse IR so the service hook can simulate POOL_ALLOC and prove that no
# STACK_LOAD / STACK_STORE / SHL takes the service slow path.
dump = subprocess.run([binary, "dump", image], capture_output=True, text=True)
ir = []
for line in dump.stdout.splitlines():
    m = re.match(r"\s+(\d{4})\s+(\S+)\s+d=(r\d+|-)\s+a=(\S+)\s+b=(\S+)\s+imm=(-?\d+)", line)
    if m:
        ir.append({"pc": int(m.group(1)), "op": m.group(2), "d": m.group(3)})
pool_pcs = {i["pc"] for i in ir if i["op"] == "POOL_ALLOC"}

BASE, STACK, CTX, FRAME, ARRAY = 0x100000, 0x200000, 0x10FC00, 0x300000, 0x400000
mu = Uc(UC_ARCH_ARM64, UC_MODE_LITTLE_ENDIAN)
for addr in (BASE, STACK, FRAME, ARRAY):
    mu.mem_map(addr, 0x10000)
mu.mem_write(BASE, code)
mu.mem_write(CTX, bytes(1024))
mu.mem_write(FRAME, bytes(4096))
mu.mem_write(ARRAY, bytes(256))
mu.mem_write(CTX + 112, struct.pack("<Q", ARRAY))   # load_desc.stack_base
mu.reg_write(UC_ARM64_REG_X0, CTX)
mu.reg_write(UC_ARM64_REG_X1, FRAME)
mu.reg_write(UC_ARM64_REG_SP, STACK + 0x8000)
mu.reg_write(UC_ARM64_REG_LR, BASE + 0x1000)

service_pcs = []
def hook(uc, addr, size, ud):
    insn = next(md.disasm(bytes(uc.mem_read(addr, 4)), addr), None)
    if not insn or insn.mnemonic != "blr":
        return
    pc = uc.reg_read(UC_ARM64_REG_X2) & 0xFFFFFFFF
    slots = uc.reg_read(UC_ARM64_REG_X3)
    service_pcs.append(pc)
    if pc not in pool_pcs:
        return
    dst = int(ir[pc]["d"][1:])
    uc.mem_write(slots + dst * 8, struct.pack("<q", 0x1234))  # dummy handle
    uc.reg_write(UC_ARM64_REG_X0, 0)
    uc.reg_write(UC_ARM64_REG_PC, addr + 4)

mu.hook_add(UC_HOOK_CODE, hook)
try:
    mu.emu_start(BASE, BASE + 0x1000)
    result = struct.unpack("<q", bytes(mu.mem_read(CTX + 8, 8)))[0]
    error = struct.unpack("<i", bytes(mu.mem_read(CTX + 12, 4)))[0]
    arr = list(struct.unpack("<8q", bytes(mu.mem_read(ARRAY, 64))))
except Exception as e:
    print(json.dumps({"suite": "arm64-stack-emu", "error": str(e),
                      "service_pcs": service_pcs,
                      "pc": hex(mu.reg_read(UC_ARM64_REG_PC))}))
    sys.exit(1)

want_arr = [i * 3 for i in range(8)]
ok = (result == expected and error == 0 and arr == want_arr and
      set(service_pcs) == pool_pcs)
print(json.dumps({"suite": "arm64-stack-emu", "code_bytes": len(code),
                  "instructions": len(insns), "result": result,
                  "expected": expected, "error": error, "array": arr,
                  "service_pcs": service_pcs, "ok": ok}))
sys.exit(0 if ok else 1)
