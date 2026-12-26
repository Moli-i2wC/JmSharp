#!/usr/bin/env python3
"""Execute RISC-V inline IR_DISPATCH in Unicorn (phase 16).

Uses the real emitted RV64 bytes of every function in an .msrt image,
concatenated and JAL-patched exactly like execute_program(), then drives the
function containing IR_DISPATCH with a synthetic JmsDispatchDesc:

  - hot path: desc->flat[owner*256 + di] selects a stub impl via code_addrs,
    jalr ra calls it, and its return value lands in ctx->result (zero service).
  - cold path: flat entry is -1, service_dispatch(self, owner, di) resolves
    the impl and the same jalr ra path produces the same result.
  - error path: service_dispatch returns -1 -> shared error block (error=2).
  - depth guard: s1 > frame_limit -> shared error block (error=2).

Usage: python3 tests/bench/riscv64_dispatch_emu_check.py <bin> <image.msrt> [expect]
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
    from unicorn import (Uc, UC_ARCH_RISCV, UC_MODE_RISCV64,
                         UC_HOOK_CODE)
    from unicorn.riscv_const import (UC_RISCV_REG_X8, UC_RISCV_REG_X9,
                                     UC_RISCV_REG_X10, UC_RISCV_REG_X11,
                                     UC_RISCV_REG_X12, UC_RISCV_REG_X28,
                                     UC_RISCV_REG_X29, UC_RISCV_REG_RA,
                                     UC_RISCV_REG_SP, UC_RISCV_REG_PC)
except ImportError:
    print(json.dumps({"suite": "riscv64-dispatch-emu",
                      "error": "pip install capstone unicorn"}))
    sys.exit(1)

binary, image = sys.argv[1], sys.argv[2]
expect = int(sys.argv[3]) if len(sys.argv) > 3 else 42
env = dict(os.environ)
env.update({"JMS_NO_UMP": "1", "JMS_DUMP_CODE": "0",
            "JMS_PLATFORM": "riscv", "JMS_RISCV_EMITTER": "1"})

# --- parse IR image: entry, spills, CALL targets, DISPATCH owner/di ---------
dump = subprocess.run([binary, "dump", image], capture_output=True, text=True)
if dump.returncode:
    print(json.dumps({"suite": "riscv64-dispatch-emu", "error": "dump failed"}))
    sys.exit(1)
m = re.search(r"entry=(\d+)\s+funcs=(\d+)", dump.stdout)
if not m:
    print(json.dumps({"suite": "riscv64-dispatch-emu", "error": "no image header"}))
    sys.exit(1)
entry, nfuncs = int(m.group(1)), int(m.group(2))
spills, calls, dispatches = [], [], []
cur = -1
for line in dump.stdout.splitlines():
    fm = re.match(r"\[(\d+)\]\s+\S+\s+insts=(\d+)\s+regs=(\d+)\s+spill=(\d+)", line)
    if fm:
        cur = int(fm.group(1))
        spills.append(int(fm.group(4)))
        calls.append([])
        dispatches.append([])
        continue
    im = re.match(r"\s+(\d{4})\s+(\S+)\s+.*?imm=(-?\d+)", line)
    if im and cur >= 0:
        if im.group(2) == "CALL":
            calls[cur].append(int(im.group(3)))
        elif im.group(2) == "DISPATCH":
            dm = re.search(r"a=#(\d+)", line)
            if dm:
                dispatches[cur].append((int(im.group(3)), int(dm.group(1))))
if len(spills) != nfuncs:
    print(json.dumps({"suite": "riscv64-dispatch-emu", "error": "func count mismatch"}))
    sys.exit(1)
owner_funcs = [i for i, ds in enumerate(dispatches) if ds]
if not owner_funcs:
    print(json.dumps({"suite": "riscv64-dispatch-emu", "error": "no IR_DISPATCH"}))
    sys.exit(1)
owner_func = owner_funcs[0]
owner, di = dispatches[owner_func][0]

# --- collect each function's RV64 bytes and patch inline JALs --------------
md = Cs(CS_ARCH_RISCV, CS_MODE_RISCV64)
fcode = []
for i in range(nfuncs):
    e = dict(env, JMS_DUMP_CODE=str(i))
    out = subprocess.run([binary, "native", image, "--platform=riscv",
                          "--entry-index=%d" % entry],
                         capture_output=True, text=True, env=e)
    code_hex = next((ln[5:] for ln in out.stdout.splitlines()
                     if ln.startswith("code=")), None)
    if not code_hex:
        print(json.dumps({"suite": "riscv64-dispatch-emu", "error": "no RV64 code",
                          "func": i, "detail": out.stdout[-200:]}))
        sys.exit(1)
    fcode.append(bytes.fromhex(code_hex))
offsets = []
for i, c in enumerate(fcode):
    offsets.append(sum(len(x) for x in fcode[:i]))
code = bytearray(b"".join(fcode))
for i, c in enumerate(fcode):
    jals = [ins.address for ins in md.disasm(c, 0)
            if ins.mnemonic == "jal"]
    if len(jals) != len(calls[i]):
        print(json.dumps({"suite": "riscv64-dispatch-emu", "error": "JAL count mismatch",
                          "func": i, "jal": len(jals), "ir_calls": len(calls[i])}))
        sys.exit(1)
    for at, callee in zip(jals, calls[i]):
        u = (offsets[callee] - (offsets[i] + at)) & 0x1FFFFF
        insn = (0x000000EF | ((u >> 20) << 31) | (((u >> 1) & 0x3FF) << 21) |
                (((u >> 11) & 1) << 20) | (((u >> 12) & 0xFF) << 12) | (1 << 7))
        struct.pack_into("<I", code, offsets[i] + at, insn)
if not any(ins.mnemonic == "jalr" and "t4" in ins.op_str
           for ins in md.disasm(bytes(code), 0)):
    print(json.dumps({"suite": "riscv64-dispatch-emu",
                      "error": "IR_DISPATCH was not emitted inline (no jalr t4)"}))
    sys.exit(1)

# --- NativeContext / JmsDispatchDesc layout (covered by layout fingerprint) -
kResultOff, kErrorOff = 8, 16
kSelfOff, kStepOff, kDispOff = 32, 40, 48
kLimitOff, kDispatchOff, kRegOff = 104, 120, 128
kFlatOff, kOwnerCntOff, kCodeAddrsOff, kCodeCntOff = 0, 8, 16, 24
DI_LIMIT = 256
BASE, STACK, FRAME, CTX = 0x100000, 0x200000, 0x300000, 0x10FC00
DDESC, FLAT, ADDRESSES, STUB = 0x400000, 0x410000, 0x420000, 0x430000
END = BASE + len(code)
SELF_VAL, STEP_VAL, DISP_VAL = 0x12340000, 0x12345000, 0x12346000
STUB_IMPL = nfuncs                      # code_addrs[nfuncs] -> synthetic stub
stride = max(max(spills), 1) * 8

# addi a0, zero, expect ; ret
stub_code = struct.pack("<II", 0x00000013 | ((expect & 0xFFF) << 20) | (10 << 7),
                        0x00008067)


def make_uc(flat_impl, dispatch_ret, limit):
    mu = Uc(UC_ARCH_RISCV, UC_MODE_RISCV64)
    for addr in (BASE, STACK, FRAME, DDESC, FLAT, ADDRESSES, STUB):
        mu.mem_map(addr, 0x10000)
    mu.mem_write(BASE, bytes(code))
    mu.mem_write(STUB, stub_code)
    mu.mem_write(CTX, bytes(1024))
    mu.mem_write(FLAT, bytes(0x20000))
    mu.mem_write(CTX + kSelfOff, struct.pack("<Q", SELF_VAL))
    mu.mem_write(CTX + kStepOff, struct.pack("<Q", STEP_VAL))
    mu.mem_write(CTX + kDispOff, struct.pack("<Q", DISP_VAL))
    mu.mem_write(CTX + kLimitOff, struct.pack("<Q", limit))
    mu.mem_write(CTX + kDispatchOff, struct.pack("<Q", DDESC))
    mu.mem_write(CTX + kRegOff, struct.pack("<q", 10))  # r0 = object handle
    mu.mem_write(DDESC + kFlatOff, struct.pack("<Q", FLAT))
    mu.mem_write(DDESC + kOwnerCntOff, struct.pack("<I", owner + 1))
    mu.mem_write(DDESC + kCodeAddrsOff, struct.pack("<Q", ADDRESSES))
    mu.mem_write(DDESC + kCodeCntOff, struct.pack("<I", nfuncs + 1))
    slot = (owner * DI_LIMIT + di) * 4
    mu.mem_write(FLAT + slot, struct.pack("<i", flat_impl))
    for i, off in enumerate(offsets):
        mu.mem_write(ADDRESSES + i * 8, struct.pack("<Q", BASE + off))
    mu.mem_write(ADDRESSES + STUB_IMPL * 8, struct.pack("<Q", STUB))
    # Start directly at the DISPATCH-owning function (a non-entry callee), so
    # inherit s0=ctx / s1=frame_base exactly as an inline CALL would.
    mu.reg_write(UC_RISCV_REG_X8, CTX)
    mu.reg_write(UC_RISCV_REG_X9, FRAME)
    mu.reg_write(UC_RISCV_REG_SP, STACK + 0x8000)
    mu.reg_write(UC_RISCV_REG_RA, END)

    calls = []

    def hook(uc, addr, size, ud):
        insn = next(md.disasm(bytes(uc.mem_read(addr, 4)), addr), None)
        if not insn or insn.mnemonic not in ("jalr", "jr"):
            return
        t3 = uc.reg_read(UC_RISCV_REG_X28)
        t4 = uc.reg_read(UC_RISCV_REG_X29)
        if t3 == DISP_VAL:
            o = uc.reg_read(UC_RISCV_REG_X11) & 0xFFFFFFFF
            d = uc.reg_read(UC_RISCV_REG_X12) & 0xFFFFFFFF
            calls.append({"kind": "dispatch", "owner": o, "di": d,
                          "self": uc.reg_read(UC_RISCV_REG_X10) == SELF_VAL})
            uc.reg_write(UC_RISCV_REG_X10, dispatch_ret & 0xFFFFFFFFFFFFFFFF)
            uc.reg_write(UC_RISCV_REG_PC, addr + 4)
        elif t3 == STEP_VAL:
            calls.append({"kind": "step"})
            uc.reg_write(UC_RISCV_REG_X10, 0)
            uc.reg_write(UC_RISCV_REG_PC, addr + 4)
        elif t4 == STUB:
            calls.append({"kind": "stub"})

    mu.hook_add(UC_HOOK_CODE, hook)
    return mu, calls


def run(flat_impl, dispatch_ret, limit):
    mu, calls = make_uc(flat_impl, dispatch_ret, limit)
    mu.emu_start(BASE + offsets[owner_func], END)
    return (struct.unpack("<q", bytes(mu.mem_read(CTX + kResultOff, 8)))[0],
            struct.unpack("<i", bytes(mu.mem_read(CTX + kErrorOff, 4)))[0],
            calls)


try:
    hot = run(STUB_IMPL, -1, FRAME + 63 * stride)
    cold = run(-1, STUB_IMPL, FRAME + 63 * stride)
    err = run(-1, -1, FRAME + 63 * stride)
    guard = run(STUB_IMPL, -1, FRAME - stride)
except Exception as e:
    print(json.dumps({"suite": "riscv64-dispatch-emu", "error": str(e)}))
    sys.exit(1)

ok = (hot[0] == expect and hot[1] == 0 and
      [c["kind"] for c in hot[2]] == ["stub"] and
      cold[0] == expect and cold[1] == 0 and
      [c["kind"] for c in cold[2]] == ["dispatch", "stub"] and
      cold[2][0]["owner"] == owner and cold[2][0]["di"] == di and
      cold[2][0]["self"] and
      err[0] == 0 and err[1] == 2 and
      [c["kind"] for c in err[2]] == ["dispatch"] and
      guard[0] == 0 and guard[1] == 2 and guard[2] == [])
print(json.dumps({"suite": "riscv64-dispatch-emu", "func": owner_func,
                  "owner": owner, "di": di, "code_bytes": len(code),
                  "hot": hot, "cold": cold, "missing_tag": err,
                  "depth_guard": guard, "ok": ok}))
sys.exit(0 if ok else 1)
