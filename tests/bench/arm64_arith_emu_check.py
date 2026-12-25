#!/usr/bin/env python3
"""Execute ARM64 phase-6 arithmetic in Unicorn, simulating service_step only
for variable-divisor DIV/MOD.

Checks: inline SDIV/MSUB for constant AND register divisors (phase 10),
inline AND/ORR/EOR/NEG/MVN, imm12-boundary MOVZ/MOVK materialisation.
The normal path must not call service_step; zero/overflow guards jump to the
service cold arm, which is checked separately by arm64_div_emu_check.py.

Usage: python3 tests/bench/arm64_arith_emu_check.py <bin> <image.msrt> [expected]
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
    from unicorn import (Uc, UC_ARCH_ARM64, UC_MODE_LITTLE_ENDIAN,
                         UC_HOOK_CODE)
    from unicorn.arm64_const import (UC_ARM64_REG_X0, UC_ARM64_REG_X1,
                                     UC_ARM64_REG_X2, UC_ARM64_REG_X3,
                                     UC_ARM64_REG_X4, UC_ARM64_REG_SP,
                                     UC_ARM64_REG_LR, UC_ARM64_REG_PC)
except ImportError:
    print(json.dumps({"suite": "arm64-arith-emu", "error": "pip install capstone unicorn"}))
    sys.exit(1)

binary, image = sys.argv[1], sys.argv[2]
expected = int(sys.argv[3]) if len(sys.argv) > 3 else 70
env = dict(os.environ)
env.update({"JMS_ARM64_EMITTER": "1", "JMS_NO_UMP": "1",
            "JMS_DUMP_CODE": "0", "JMS_PLATFORM": "arm64"})
out = subprocess.run([binary, "native", image, "--platform=arm64"],
                     capture_output=True, text=True, env=env)
code_hex = next((ln[5:] for ln in out.stdout.splitlines()
                 if ln.startswith("code=")), None)
if not code_hex:
    print(json.dumps({"suite": "arm64-arith-emu", "error": "no code emitted",
                      "detail": out.stdout[-200:]}))
    sys.exit(1)
code = bytes.fromhex(code_hex)

md = Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN)
insns = list(md.disasm(code, 0))
mnemonics = [i.mnemonic for i in insns]

# Parse IR for service-call simulation and required inline mnemonics.
dump = subprocess.run([binary, "dump", image], capture_output=True, text=True)
ir = []
for line in dump.stdout.splitlines():
    m = re.match(r"\s+(\d{4})\s+(\S+)\s+d=(r\d+|-)\s+a=(r\d+|-)\s+b=(r\d+|-)\s+imm=(-?\d+)(?:\s+f=(\d+))?", line)
    if m:
        ir.append({"pc": int(m.group(1)), "op": m.group(2),
                   "d": m.group(3), "a": m.group(4), "b": m.group(5),
                   "imm": int(m.group(6)), "f": int(m.group(7) or 0)})
want = set()
expect_service = 0
for i in ir:
    if i["op"] in ("DIV", "MOD") and i["f"] and i["imm"] not in (0, -1):
        want.add("sdiv")
        if i["op"] == "MOD":
            want.add("msub")
    elif i["op"] in ("DIV", "MOD"):
        want.add("sdiv")
    elif i["op"] == "AND": want.add("and")
    elif i["op"] == "OR":  want.add("orr")
    elif i["op"] == "XOR": want.add("eor")
    elif i["op"] == "NEG": want.add("neg")
    elif i["op"] == "NOT": want.add("mvn")
for w in sorted(want):
    if w not in mnemonics:
        print(json.dumps({"suite": "arm64-arith-emu", "error": "missing inline " + w}))
        sys.exit(1)

def slot_idx(r):
    return int(r[1:]) if r.startswith("r") else 0

BASE, STACK, CTX, FRAME = 0x100000, 0x200000, 0x10FC00, 0x300000
kRegOff = 112
SELF_VAL, STEP_VAL = 0x12340000, 0x12345000
mu = Uc(UC_ARCH_ARM64, UC_MODE_LITTLE_ENDIAN)
mu.mem_map(BASE, 0x10000)
mu.mem_map(STACK, 0x10000)
mu.mem_map(FRAME, 0x10000)
mu.mem_write(BASE, code)
mu.mem_write(CTX, bytes(1024))
mu.mem_write(FRAME, bytes(4096))
mu.mem_write(CTX + 32, struct.pack("<Q", SELF_VAL))
mu.mem_write(CTX + 40, struct.pack("<Q", STEP_VAL))
mu.reg_write(UC_ARM64_REG_X0, CTX)
mu.reg_write(UC_ARM64_REG_X1, FRAME)
mu.reg_write(UC_ARM64_REG_SP, STACK + 0x8000)
mu.reg_write(UC_ARM64_REG_LR, BASE + 0x1000)

service_calls = []

def hook(uc, addr, size, ud):
    insn = next(md.disasm(bytes(uc.mem_read(addr, 4)), addr), None)
    if not insn or insn.mnemonic != "blr":
        return
    self_v = uc.reg_read(UC_ARM64_REG_X0)
    func = uc.reg_read(UC_ARM64_REG_X1) & 0xFFFFFFFF
    pc = uc.reg_read(UC_ARM64_REG_X2) & 0xFFFFFFFF
    slots = uc.reg_read(UC_ARM64_REG_X3)
    step = uc.reg_read(UC_ARM64_REG_X4)
    in_ = ir[pc]
    a = struct.unpack("<q", bytes(uc.mem_read(slots + slot_idx(in_["a"]) * 8, 8)))[0]
    b = in_["imm"] if in_["f"] else struct.unpack(
        "<q", bytes(uc.mem_read(slots + slot_idx(in_["b"]) * 8, 8)))[0]
    q = abs(a) // abs(b)
    if (a < 0) ^ (b < 0):
        q = -q
    val = q if in_["op"] == "DIV" else a - q * b
    uc.mem_write(slots + slot_idx(in_["d"]) * 8, struct.pack("<q", val))
    uc.reg_write(UC_ARM64_REG_X0, 0)
    uc.reg_write(UC_ARM64_REG_PC, addr + 4)
    service_calls.append({"pc": pc, "op": in_["op"], "val": val,
                          "self": self_v == SELF_VAL, "step": step == STEP_VAL,
                          "slots": slots == CTX + kRegOff})

mu.hook_add(UC_HOOK_CODE, hook)
try:
    mu.emu_start(BASE, BASE + 0x1000)
    result = struct.unpack("<q", bytes(mu.mem_read(CTX + 8, 8)))[0]
except Exception as e:
    print(json.dumps({"suite": "arm64-arith-emu", "error": str(e),
                      "calls": service_calls}))
    sys.exit(1)

ok = (result == expected and len(service_calls) == expect_service and
      all(c["self"] and c["step"] and c["slots"] for c in service_calls))
print(json.dumps({"suite": "arm64-arith-emu", "code_bytes": len(code),
                  "instructions": len(insns), "result": result,
                  "expected": expected, "service_calls": service_calls,
                  "ok": ok}))
sys.exit(0 if ok else 1)
