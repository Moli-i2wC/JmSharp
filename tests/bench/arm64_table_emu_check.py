#!/usr/bin/env python3
"""Execute ARM64 phase-7 inline dense dispatch in Unicorn.

Checks both TABLE_ADD (PC-relative literal pool + LDR delta + add) and
TABLE_JUMP (ADR + LDR byte delta + ADD + BR), including the out-of-range
default arm, with ZERO service calls (`blr` must never appear).

Usage: python3 tests/bench/arm64_table_emu_check.py <bin> <image.msrt> [expected]
Requires: pip install capstone unicorn
"""
import json
import os
import struct
import subprocess
import sys

try:
    from capstone import Cs, CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN
    from unicorn import (Uc, UC_ARCH_ARM64, UC_MODE_LITTLE_ENDIAN, UC_HOOK_CODE)
    from unicorn.arm64_const import (UC_ARM64_REG_X0, UC_ARM64_REG_X1,
                                     UC_ARM64_REG_SP, UC_ARM64_REG_LR,
                                     UC_ARM64_REG_PC)
except ImportError:
    print(json.dumps({"suite": "arm64-table-emu", "error": "pip install capstone unicorn"}))
    sys.exit(1)

binary, image = sys.argv[1], sys.argv[2]
expected = int(sys.argv[3]) if len(sys.argv) > 3 else 0
env = dict(os.environ)
env.update({"JMS_ARM64_EMITTER": "1", "JMS_NO_UMP": "1",
            "JMS_DUMP_CODE": "0", "JMS_PLATFORM": "arm64"})
out = subprocess.run([binary, "native", image, "--platform=arm64"],
                     capture_output=True, text=True, env=env)
code_hex = next((ln[5:] for ln in out.stdout.splitlines()
                 if ln.startswith("code=")), None)
if not code_hex:
    print(json.dumps({"suite": "arm64-table-emu", "error": "no code emitted",
                      "detail": out.stdout[-200:]}))
    sys.exit(1)
code = bytes.fromhex(code_hex)

md = Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN)
md.skipdata = True   # inline literal pools are data, not instructions
insns = list(md.disasm(code, 0))
text = ["%s %s" % (i.mnemonic, i.op_str) for i in insns]
need = ["adr", "br", "lsl #3"]
for key in need:
    if not any(key in t for t in text):
        print(json.dumps({"suite": "arm64-table-emu",
                          "error": "missing inline dispatch " + key}))
        sys.exit(1)
if any(i.mnemonic == "blr" for i in insns):
    print(json.dumps({"suite": "arm64-table-emu",
                      "error": "unexpected service call (blr)"}))
    sys.exit(1)

BASE, STACK, CTX, FRAME = 0x100000, 0x200000, 0x10FC00, 0x300000
mu = Uc(UC_ARCH_ARM64, UC_MODE_LITTLE_ENDIAN)
mu.mem_map(BASE, 0x10000)
mu.mem_map(STACK, 0x10000)
mu.mem_map(FRAME, 0x10000)
mu.mem_write(BASE, code)
mu.mem_write(CTX, bytes(1024))
mu.mem_write(FRAME, bytes(4096))
mu.reg_write(UC_ARM64_REG_X0, CTX)
mu.reg_write(UC_ARM64_REG_X1, FRAME)
mu.reg_write(UC_ARM64_REG_SP, STACK + 0x8000)
mu.reg_write(UC_ARM64_REG_LR, BASE + 0x1000)

try:
    mu.emu_start(BASE, BASE + 0x1000)
    result = struct.unpack("<q", bytes(mu.mem_read(CTX + 8, 8)))[0]
    error = struct.unpack("<i", bytes(mu.mem_read(CTX + 12, 4)))[0]
except Exception as e:
    print(json.dumps({"suite": "arm64-table-emu", "error": str(e),
                      "pc": hex(mu.reg_read(UC_ARM64_REG_PC))}))
    sys.exit(1)

ok = result == expected and error == 0
print(json.dumps({"suite": "arm64-table-emu", "code_bytes": len(code),
                  "instructions": len(insns), "result": result,
                  "expected": expected, "error": error, "ok": ok}))
sys.exit(0 if ok else 1)
