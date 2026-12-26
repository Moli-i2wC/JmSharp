#!/usr/bin/env python3
"""Execute RISC-V phase-11 emitted RV64 bytes in Unicorn.

Verifies the RV64I/M instruction encodings with capstone, the frame-resident
slot ABI (s0=ctx, s1=frame_base, LP64D a0..a3 service_step), immediate and
register ALU forms, ICMP + BRANCH + JUMP control flow, and the service call
slow path for opcodes outside the emitted subset.

Usage: python3 tests/bench/riscv64_emu_check.py <bin> <image.msrt> [expected] [--service]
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
    from unicorn.riscv_const import (UC_RISCV_REG_X0, UC_RISCV_REG_X5,
                                     UC_RISCV_REG_X10, UC_RISCV_REG_X11,
                                     UC_RISCV_REG_X12, UC_RISCV_REG_X13,
                                     UC_RISCV_REG_X14, UC_RISCV_REG_X28,
                                     UC_RISCV_REG_RA, UC_RISCV_REG_SP,
                                     UC_RISCV_REG_PC)
except ImportError:
    print(json.dumps({"suite": "riscv64-emu", "error": "pip install capstone unicorn"}))
    sys.exit(1)

binary, image = sys.argv[1], sys.argv[2]
want_service = "--service" in sys.argv[3:]
expected = int(sys.argv[3]) if len(sys.argv) > 3 and not want_service else None
env = dict(os.environ)
env.update({"JMS_RISCV_EMITTER": "1", "JMS_NO_UMP": "1",
            "JMS_DUMP_CODE": "0", "JMS_PLATFORM": "riscv"})
out = subprocess.run([binary, "native", image, "--platform=riscv"],
                     capture_output=True, text=True, env=env)
code_hex = next((ln[5:] for ln in out.stdout.splitlines()
                 if ln.startswith("code=")), None)
if not code_hex:
    print(json.dumps({"suite": "riscv64-emu", "error": "no code emitted",
                      "detail": out.stdout[-300:]}))
    sys.exit(1)
code = bytes.fromhex(code_hex)

md = Cs(CS_ARCH_RISCV, CS_MODE_RISCV64)
insns = list(md.disasm(code, 0))
mnemonics = [i.mnemonic for i in insns]
# capstone emits pseudo-mnemonics (j/jal x0, beqz, mv, neg, sext.w, jr).
groups = [("lui", "addi"), ("addi", "addiw", "sext.w"), ("ld",), ("sd",), ("add", "mv"), ("ret",)]
for group in groups:
    if not any(w in mnemonics for w in group):
        print(json.dumps({"suite": "riscv64-emu",
                          "error": "missing any of " + "/".join(group),
                          "mnemonics": sorted(set(mnemonics))}))
        sys.exit(1)

dump = subprocess.run([binary, "dump", image], capture_output=True, text=True)
ir = []
for line in dump.stdout.splitlines():
    m = re.match(r"\s+(\d{4})\s+(\S+)\s+d=(r\d+|-)\s+a=(r\d+|-)\s+b=(r\d+|-)\s+imm=(-?\d+)(?:\s+f=(\d+))?", line)
    if m:
        ir.append({"pc": int(m.group(1)), "op": m.group(2),
                   "d": m.group(3), "a": m.group(4), "b": m.group(5),
                   "imm": int(m.group(6)), "f": int(m.group(7) or 0)})

ops = {i["op"] for i in ir}
expect_groups = []
if "JUMP" in ops: expect_groups.append(("j", "jal"))
if "BRANCH_TRUE" in ops or "BRANCH_FALSE" in ops:
    expect_groups.append(("beqz", "bnez", "beq", "bne"))
if "SUB" in ops or "NEG" in ops: expect_groups.append(("sub", "neg"))
if "MUL" in ops: expect_groups.append(("mul",))
if "AND" in ops: expect_groups.append(("and",))
if "OR" in ops: expect_groups.append(("or",))
if "XOR" in ops or "NOT" in ops: expect_groups.append(("xor", "not"))
if "ICMP" in ops: expect_groups.append(("slt",))
if "SHL" in ops: expect_groups.append(("slli", "sll"))
if "SHR" in ops: expect_groups.append(("srai", "sra"))
for group in expect_groups:
    if not any(w in mnemonics for w in group):
        print(json.dumps({"suite": "riscv64-emu",
                          "error": "missing any of " + "/".join(group),
                          "mnemonics": sorted(set(mnemonics))}))
        sys.exit(1)

BASE, STACK, CTX, FRAME = 0x100000, 0x200000, 0x10FC00, 0x300000
kRegOff = 112
SELF_VAL, STEP_VAL = 0x12340000, 0x12345000
mu = Uc(UC_ARCH_RISCV, UC_MODE_RISCV64)
mu.mem_map(BASE, 0x10000)
mu.mem_map(STACK, 0x10000)
mu.mem_map(FRAME, 0x10000)
mu.mem_write(BASE, code)
mu.mem_write(CTX, bytes(1024))
mu.mem_write(FRAME, bytes(4096))
mu.mem_write(CTX + 32, struct.pack("<Q", SELF_VAL))
mu.mem_write(CTX + 40, struct.pack("<Q", STEP_VAL))
mu.reg_write(UC_RISCV_REG_X10, CTX)          # a0 = ctx
mu.reg_write(UC_RISCV_REG_X11, FRAME)        # a1 = frame_base
mu.reg_write(UC_RISCV_REG_SP, STACK + 0x8000)
mu.reg_write(UC_RISCV_REG_RA, BASE + 0x1000)   # emu_start end address

service_calls = []


def hook(uc, addr, size, ud):
    insn = next(md.disasm(bytes(uc.mem_read(addr, 4)), addr), None)
    if not insn or insn.mnemonic not in ("jalr", "jr"):
        return
    a0 = uc.reg_read(UC_RISCV_REG_X10)
    a1 = uc.reg_read(UC_RISCV_REG_X11) & 0xFFFFFFFF
    a2 = uc.reg_read(UC_RISCV_REG_X12) & 0xFFFFFFFF
    a3 = uc.reg_read(UC_RISCV_REG_X13)
    step = uc.reg_read(UC_RISCV_REG_X28)
    in_ = ir[a2]
    sa = int(in_["a"][1:]) if in_["a"].startswith("r") else 0
    sb = int(in_["b"][1:]) if in_["b"].startswith("r") else 0
    sd = int(in_["d"][1:]) if in_["d"].startswith("r") else 0
    av = struct.unpack("<q", bytes(uc.mem_read(a3 + sa * 8, 8)))[0]
    bv = in_["imm"] if in_["f"] else struct.unpack(
        "<q", bytes(uc.mem_read(a3 + sb * 8, 8)))[0]
    q = abs(av) // abs(bv)
    if (av < 0) ^ (bv < 0):
        q = -q
    val = q if in_["op"] == "DIV" else av - q * bv
    uc.mem_write(a3 + sd * 8, struct.pack("<q", val))
    uc.reg_write(UC_RISCV_REG_X10, 0)         # a0 = status 0
    uc.reg_write(UC_RISCV_REG_PC, addr + 4)
    service_calls.append({"pc": a2, "func": a1, "op": in_["op"],
                          "self": a0 == SELF_VAL, "step": step == STEP_VAL,
                          "slots": a3 == CTX + kRegOff})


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
    err = struct.unpack("<i", bytes(mu.mem_read(CTX + 16, 4)))[0]
except Exception as e:
    print(json.dumps({"suite": "riscv64-emu", "error": str(e),
                      "calls": service_calls}))
    sys.exit(1)

if want_service:
    divs = sum(1 for i in ir if i["op"] in ("DIV", "MOD"))
    ok = (len(service_calls) == divs and err == 0 and
          all(c["self"] and c["step"] and c["slots"] for c in service_calls))
else:
    ok = (expected is not None and result == expected and
          len(service_calls) == 0)
print(json.dumps({"suite": "riscv64-emu", "code_bytes": len(code),
                  "instructions": len(insns), "result": result,
                  "expected": expected, "error": err,
                  "service_calls": service_calls, "ok": ok}))
sys.exit(0 if ok else 1)
