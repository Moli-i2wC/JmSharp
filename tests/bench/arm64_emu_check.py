#!/usr/bin/env python3
"""Execute the emitted AArch64 machine code in Unicorn and assert result=42.

This gives a LOCAL, deterministic check of the ARM64 backend without an ARM64
host: the JMS toolchain emits bytes on x86, then Unicorn emulates AArch64 with
a synthetic NativeContext and verifies the result slot. Capstone is used to
assert no pre-index/write-back encodings slipped in (thosewere the original
segfault cause).

Usage: python3 tests/bench/arm64_emu_check.py <bin> <image.msrt>
Requires: pip install capstone unicorn
"""
import json
import os
import struct
import subprocess
import sys

try:
    from capstone import Cs, CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN
    from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_LITTLE_ENDIAN
    from unicorn.arm64_const import (UC_ARM64_REG_X0, UC_ARM64_REG_X1,
                                     UC_ARM64_REG_SP, UC_ARM64_REG_LR)
except ImportError:
    print(json.dumps({"suite": "arm64-emu", "error": "pip install capstone unicorn"}))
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
    print(json.dumps({"suite": "arm64-emu", "error": "no code emitted",
                      "detail": out.stdout[-200:]}))
    sys.exit(1)
code = bytes.fromhex(code_hex)

# Capstone guard: no write-back ('!') or pre/post-index variants.
md = Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN)
anomalies = []
for insn in md.disasm(code, 0):
    if "!" in insn.op_str or insn.mnemonic in ("ldnp", "stnp", "sttr", "ldtr"):
        anomalies.append(f"{insn.mnemonic} {insn.op_str}")
if anomalies:
    print(json.dumps({"suite": "arm64-emu", "anomalies": anomalies}))
    sys.exit(1)

BASE, STACK, CTX, FRAME = 0x100000, 0x200000, 0x10FC00, 0x300000
mu = Uc(UC_ARCH_ARM64, UC_MODE_LITTLE_ENDIAN)
mu.mem_map(BASE, 0x10000)
mu.mem_map(STACK, 0x10000)
mu.mem_map(FRAME, 0x10000)
mu.mem_write(BASE, code)
mu.mem_write(CTX, bytes(1024))
mu.mem_write(FRAME, bytes(4096))
mu.reg_write(UC_ARM64_REG_X0, CTX)         # ctx
mu.reg_write(UC_ARM64_REG_X1, FRAME)       # frame_base
mu.reg_write(UC_ARM64_REG_SP, STACK + 0x8000)
mu.reg_write(UC_ARM64_REG_LR, BASE + 0x1000)
result = None
try:
    mu.emu_start(BASE, BASE + 0x1000)
    result = struct.unpack("<q", bytes(mu.mem_read(CTX + 8, 8)))[0]
except Exception as e:
    print(json.dumps({"suite": "arm64-emu", "error": str(e)}))
    sys.exit(1)

expected = int(sys.argv[3]) if len(sys.argv) > 3 else 42
print(json.dumps({"suite": "arm64-emu", "code_bytes": len(code),
                  "instructions": len(list(md.disasm(code, 0))),
                  "result": result, "expected": expected,
                  "ok": result == expected}))
sys.exit(0 if result == expected else 1)
