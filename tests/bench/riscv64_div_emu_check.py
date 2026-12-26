#!/usr/bin/env python3
"""Execute RISC-V phase-13 inline dynamic DIV/MOD in Unicorn.

Normal case: dynamic divisor DIV/MOD must execute RV64M div/rem inline with
ZERO service_step calls and match the template engine's result.
Guard cases (--error): divisor 0 or INT64_MIN/-1 must branch to the service
cold arm (one jalr x0 service_step), which reports the precise JMS error.

Usage: python3 tests/bench/riscv64_div_emu_check.py <bin> <image.msrt> [expected|--error]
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
                                     UC_RISCV_REG_X28, UC_RISCV_REG_PC,
                                     UC_RISCV_REG_SP, UC_RISCV_REG_RA)
except ImportError:
    print(json.dumps({"suite": "riscv64-div-emu", "error": "pip install capstone unicorn"}))
    sys.exit(1)

binary, image = sys.argv[1], sys.argv[2]
want_error = len(sys.argv) > 3 and sys.argv[3] == "--error"
no_inline = bool(os.environ.get("JMS_NO_INLINE_DIV"))
expected = int(sys.argv[3]) if len(sys.argv) > 3 and not want_error else None
env = dict(os.environ)
env.update({"JMS_RISCV_EMITTER": "1", "JMS_NO_UMP": "1",
            "JMS_DUMP_CODE": "0", "JMS_PLATFORM": "riscv"})
out = subprocess.run([binary, "native", image, "--platform=riscv"],
                     capture_output=True, text=True, env=env)
code_hex = next((ln[5:] for ln in out.stdout.splitlines()
                 if ln.startswith("code=")), None)
if not code_hex:
    print(json.dumps({"suite": "riscv64-div-emu", "error": "no code emitted",
                      "detail": out.stdout[-200:]}))
    sys.exit(1)
code = bytes.fromhex(code_hex)
md = Cs(CS_ARCH_RISCV, CS_MODE_RISCV64)
insns = list(md.disasm(code, 0))
mnemonics = [i.mnemonic for i in insns]
if not no_inline and "div" not in mnemonics:
    print(json.dumps({"suite": "riscv64-div-emu", "error": "no inline div"}))
    sys.exit(1)

dump = subprocess.run([binary, "dump", image], capture_output=True, text=True)
ir = []
for line in dump.stdout.splitlines():
    m = re.match(r"\s+(\d{4})\s+(\S+)\s+d=(r\d+|-)\s+a=(r\d+|-)\s+b=(r\d+|-)\s+imm=(-?\d+)(?:\s+f=(\d+))?", line)
    if m:
        ir.append({"pc": int(m.group(1)), "op": m.group(2),
                   "d": m.group(3), "a": m.group(4), "b": m.group(5),
                   "imm": int(m.group(6)), "f": int(m.group(7) or 0)})

BASE, STACK, CTX, FRAME = 0x100000, 0x200000, 0x10FC00, 0x300000
kRegOff = 128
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
mu.reg_write(UC_RISCV_REG_X10, CTX)             # a0 = ctx
mu.reg_write(UC_RISCV_REG_X11, FRAME)           # a1 = frame_base
mu.reg_write(UC_RISCV_REG_SP, STACK + 0x8000)
mu.reg_write(UC_RISCV_REG_RA, BASE + 0x1000)

service_calls = []


def hook(uc, addr, size, ud):
    insn = next(md.disasm(bytes(uc.mem_read(addr, 4)), addr), None)
    if not insn or insn.mnemonic not in ("jalr", "jr"):
        return
    self_v = uc.reg_read(UC_RISCV_REG_X10)
    func = uc.reg_read(UC_RISCV_REG_X11) & 0xFFFFFFFF
    pc = uc.reg_read(UC_RISCV_REG_X12) & 0xFFFFFFFF
    slots = uc.reg_read(UC_RISCV_REG_X13)
    step = uc.reg_read(UC_RISCV_REG_X28)
    service_calls.append({"pc": pc, "func": func, "self": self_v == SELF_VAL,
                          "step": step == STEP_VAL,
                          "slots": slots == CTX + kRegOff})
    if want_error:
        # Real service_step sets ctx->error and reports the precise message;
        # returning non-zero makes the cold error block set ctx->error = 2.
        uc.reg_write(UC_RISCV_REG_X10, 1)
    else:
        in_ = ir[pc]
        sa = int(in_["a"][1:]) if in_["a"].startswith("r") else 0
        a = struct.unpack("<q", bytes(uc.mem_read(slots + sa * 8, 8)))[0]
        b = in_["imm"] if in_["f"] else struct.unpack(
            "<q", bytes(uc.mem_read(slots + int(in_["b"][1:]) * 8, 8)))[0]
        q = abs(a) // abs(b)
        if (a < 0) ^ (b < 0):
            q = -q
        val = q if in_["op"] == "DIV" else a - q * b
        sd = int(in_["d"][1:]) if in_["d"].startswith("r") else 0
        uc.mem_write(slots + sd * 8, struct.pack("<q", val))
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
    err = struct.unpack("<i", bytes(mu.mem_read(CTX + 16, 4)))[0]
except Exception as e:
    print(json.dumps({"suite": "riscv64-div-emu", "error": str(e),
                      "calls": service_calls}))
    sys.exit(1)

if want_error:
    ok = (len(service_calls) == 1 and err != 0 and
          all(c["self"] and c["step"] and c["slots"] for c in service_calls))
elif no_inline:
    dyn_divs = sum(1 for i in ir if i["op"] in ("DIV", "MOD") and
                   (not i["f"] or i["imm"] in (0, -1)))
    ok = (expected is not None and result == expected and
          len(service_calls) == dyn_divs)
else:
    ok = (expected is not None and result == expected and
          len(service_calls) == 0)
print(json.dumps({"suite": "riscv64-div-emu", "code_bytes": len(code),
                  "instructions": len(insns), "result": result,
                  "expected": expected, "error": err,
                  "service_calls": service_calls, "ok": ok}))
sys.exit(0 if ok else 1)
