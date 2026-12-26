#!/usr/bin/env python3
"""Full linked code-page Unicorn check for ARM64/RISC-V callee-saved holders.

The compiler treats IR slots >= 8 (kHolderBase) as callee-saved: `main` in
lang_change_v2 keeps `loaded` in r9 across two CALLs to Damage$result, which
itself writes r9. On x86 those slots live in callee-saved GPRs / per-call
frame layers; ARM64 and RISC-V keep every IR slot in the single global
ctx->regs[] array, so their prologue/epilogue must save and restore the
holder slots on the hardware stack.

This script links the real emitted bytes of every function exactly like
execute_program(), then runs the whole program from its C++ entry with a
synthetic service_step / pool / flat dispatch table. It catches caller/callee
holder clobbering that a single-function dispatch test cannot see.

Usage: python3 multiarch_holder_emu_check.py <bin> <image.msrt> <arm64|riscv64> [expect]
Requires: pip install capstone unicorn
"""
import json
import os
import re
import struct
import subprocess
import sys

try:
    from capstone import (Cs, CS_ARCH_ARM64, CS_ARCH_RISCV,
                          CS_MODE_ARM, CS_MODE_LITTLE_ENDIAN, CS_MODE_RISCV64)
    from unicorn import (Uc, UC_ARCH_ARM64, UC_ARCH_RISCV,
                         UC_MODE_LITTLE_ENDIAN, UC_MODE_RISCV64, UC_HOOK_CODE)
    from unicorn.arm64_const import (UC_ARM64_REG_X0, UC_ARM64_REG_X1,
                                     UC_ARM64_REG_X2, UC_ARM64_REG_X3,
                                     UC_ARM64_REG_X4, UC_ARM64_REG_X19,
                                     UC_ARM64_REG_X20, UC_ARM64_REG_SP,
                                     UC_ARM64_REG_LR, UC_ARM64_REG_PC)
    from unicorn.riscv_const import (UC_RISCV_REG_A0, UC_RISCV_REG_A1,
                                     UC_RISCV_REG_A2, UC_RISCV_REG_S0,
                                     UC_RISCV_REG_S1, UC_RISCV_REG_T3,
                                     UC_RISCV_REG_T4, UC_RISCV_REG_SP,
                                     UC_RISCV_REG_RA, UC_RISCV_REG_PC)
except ImportError:
    print(json.dumps({"suite": "multiarch-holder-emu",
                      "error": "pip install capstone unicorn"}))
    sys.exit(1)

binary, image, arch = sys.argv[1], sys.argv[2], sys.argv[3]
expect = int(sys.argv[4]) if len(sys.argv) > 4 else 110
if arch not in ("arm64", "riscv64"):
    print(json.dumps({"suite": "multiarch-holder-emu", "error": "bad arch"}))
    sys.exit(1)

platform = "arm64" if arch == "arm64" else "riscv"
env = dict(os.environ, JMS_NO_UMP="1", JMS_DUMP_CODE="0",
           JMS_PLATFORM=platform, JMS_ARM64_EMITTER="1", JMS_RISCV_EMITTER="1")
md = (Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN | CS_MODE_ARM)
      if arch == "arm64" else Cs(CS_ARCH_RISCV, CS_MODE_RISCV64))

# --- parse IR: entry, spills, CALL targets, DISPATCH owner/di ---------------
dump = subprocess.run([binary, "dump", image], capture_output=True, text=True)
if dump.returncode:
    print(json.dumps({"suite": "multiarch-holder-emu", "error": "dump failed"}))
    sys.exit(1)
m = re.search(r"entry=(\d+)\s+funcs=(\d+)", dump.stdout)
if not m:
    print(json.dumps({"suite": "multiarch-holder-emu", "error": "no image header"}))
    sys.exit(1)
entry, nfuncs = int(m.group(1)), int(m.group(2))
spills, calls, dispatches, change_sets, pool_allocs = [], [], [], [], []
cur = -1
for line in dump.stdout.splitlines():
    fm = re.match(r"\[(\d+)\]\s+\S+\s+insts=(\d+)\s+regs=(\d+)\s+spill=(\d+)", line)
    if fm:
        cur = int(fm.group(1))
        spills.append(int(fm.group(4)))
        calls.append([]); dispatches.append([])
        change_sets.append([]); pool_allocs.append([])
        continue
    im = re.match(r"\s+(\d{4})\s+(\S+)\s+.*?imm=(-?\d+)", line)
    if im and cur >= 0:
        op, pc, imm = im.group(2), int(im.group(1)), int(im.group(3))
        if op == "CALL":
            calls[cur].append(imm)
        elif op == "DISPATCH":
            dm = re.search(r"a=#(\d+)", line)
            if dm:
                dispatches[cur].append((imm, int(dm.group(1))))
        elif op == "CHANGE_SET":
            change_sets[cur].append(pc)
        elif op == "POOL_ALLOC":
            pool_allocs[cur].append(pc)
if len(spills) != nfuncs:
    print(json.dumps({"suite": "multiarch-holder-emu", "error": "func count mismatch"}))
    sys.exit(1)
owner_funcs = [i for i, ds in enumerate(dispatches) if ds]
if not owner_funcs or not change_sets[entry] or not pool_allocs[entry]:
    print(json.dumps({"suite": "multiarch-holder-emu", "error": "unexpected IR shape"}))
    sys.exit(1)
owner, di = dispatches[owner_funcs[0]][0]

# --- collect emitted bytes and patch inline BL / JAL exactly like execute_program
fcode = []
for i in range(nfuncs):
    out = subprocess.run([binary, "native", image,
                          "--platform=%s" % platform,
                          "--entry-index=%d" % entry],
                         capture_output=True, text=True,
                         env=dict(env, JMS_DUMP_CODE=str(i)))
    code_hex = next((ln[5:] for ln in out.stdout.splitlines()
                     if ln.startswith("code=")), None)
    if not code_hex:
        print(json.dumps({"suite": "multiarch-holder-emu", "error": "no code",
                          "arch": arch, "func": i, "detail": out.stdout[-200:]}))
        sys.exit(1)
    fcode.append(bytes.fromhex(code_hex))
offsets = [sum(len(x) for x in fcode[:i]) for i in range(nfuncs)]
code = bytearray(b"".join(fcode))
for i, c in enumerate(fcode):
    brs = [ins.address for ins in md.disasm(c, 0)
           if ins.mnemonic == ("bl" if arch == "arm64" else "jal")]
    if len(brs) != len(calls[i]):
        print(json.dumps({"suite": "multiarch-holder-emu", "error": "branch count",
                          "func": i, "got": len(brs), "want": len(calls[i])}))
        sys.exit(1)
    for at, callee in zip(brs, calls[i]):
        if arch == "arm64":
            words = (offsets[callee] - (offsets[i] + at)) // 4
            struct.pack_into("<I", code, offsets[i] + at,
                             0x94000000 | (words & 0x03FFFFFF))
        else:
            delta = offsets[callee] - (offsets[i] + at)
            orig = struct.unpack_from("<I", code, offsets[i] + at)[0]
            word = ((orig & 0xFF) | (((delta >> 20) & 1) << 31) |
                    (((delta >> 1) & 0x3FF) << 21) |
                    (((delta >> 11) & 1) << 20) |
                    (((delta >> 12) & 0xFF) << 12))
            struct.pack_into("<I", code, offsets[i] + at, word)

# --- NativeContext / JmsDispatchDesc layout (covered by layout fingerprint) -
kResultOff, kErrorOff = 8, 16
kSelfOff, kStepOff, kDispOff = 32, 40, 48
kLimitOff, kDispatchOff, kRegOff = 104, 120, 128
kFlatOff, kOwnerCntOff, kCodeAddrsOff, kCodeCntOff = 0, 8, 16, 24
BLOCK_STRIDE, OFF_DATA, OFF_ALIVE, OFF_STATE, OFF_SIZE = 0x38, 0, 8, 9, 32
DI_LIMIT = 256
BASE, STACK, FRAME, CTX = 0x100000, 0x200000, 0x300000, 0x180000
DDESC, FLAT, ADDRESSES, POOL, ARENA = 0x400000, 0x410000, 0x440000, 0x500000, 0x510000
END = BASE + len(code)
SELF_VAL, STEP_VAL, DISP_VAL = 0x12340000, 0x12345000, 0x12346000
stride = max(max(spills), 1) * 8
# lang_change_v2: $load(Damage,"v2") selects impl 4, $unload selects impl 3.
IMPL_LOADED, IMPL_UNLOADED = 4, 3
if not (0 <= IMPL_LOADED < nfuncs and 0 <= IMPL_UNLOADED < nfuncs):
    print(json.dumps({"suite": "multiarch-holder-emu", "error": "impl index"}))
    sys.exit(1)

if arch == "arm64":
    mu = Uc(UC_ARCH_ARM64, UC_MODE_LITTLE_ENDIAN)
else:
    mu = Uc(UC_ARCH_RISCV, UC_MODE_RISCV64)
for addr in (BASE, STACK, FRAME, CTX, DDESC, ADDRESSES, POOL, ARENA):
    mu.mem_map(addr, 0x10000)
mu.mem_map(FLAT, 0x30000)
mu.mem_write(BASE, bytes(code))
mu.mem_write(CTX, bytes(0x400))
mu.mem_write(STACK, bytes(0x10000))
mu.mem_write(FRAME, bytes(0x10000))
mu.mem_write(FLAT, bytes(0x20000))
mu.mem_write(POOL, bytes(0x10000))
mu.mem_write(ARENA, bytes(0x10000))
mu.mem_write(CTX + kSelfOff, struct.pack("<Q", SELF_VAL))
mu.mem_write(CTX + kStepOff, struct.pack("<Q", STEP_VAL))
mu.mem_write(CTX + kDispOff, struct.pack("<Q", DISP_VAL))
mu.mem_write(CTX + kLimitOff, struct.pack("<Q", FRAME + 63 * stride))
mu.mem_write(CTX + kDispatchOff, struct.pack("<Q", DDESC))
mu.mem_write(CTX + 64, struct.pack("<Q", POOL))
mu.mem_write(CTX + 72, struct.pack("<Q", 10))
mu.mem_write(CTX + 80, struct.pack("<I", BLOCK_STRIDE))
mu.mem_write(CTX + 84, struct.pack("<HHHH", OFF_DATA, OFF_ALIVE, OFF_STATE, OFF_SIZE))
mu.mem_write(CTX + 92, struct.pack("<B", 1))
mu.mem_write(DDESC + kFlatOff, struct.pack("<Q", FLAT))
mu.mem_write(DDESC + kOwnerCntOff, struct.pack("<I", owner + 1))
mu.mem_write(DDESC + kCodeAddrsOff, struct.pack("<Q", ADDRESSES))
mu.mem_write(DDESC + kCodeCntOff, struct.pack("<I", nfuncs))
for i, off in enumerate(offsets):
    mu.mem_write(ADDRESSES + i * 8, struct.pack("<Q", BASE + off))

flat_slot = (owner * DI_LIMIT + di) * 4
mu.mem_write(FLAT + flat_slot, struct.pack("<i", IMPL_LOADED))
next_handle = 1
events = []


def make_block(idx, data_addr, size=16):
    b = bytearray(BLOCK_STRIDE)
    struct.pack_into("<Q", b, OFF_DATA, data_addr)
    b[OFF_ALIVE] = 1
    struct.pack_into("<I", b, OFF_SIZE, size)
    mu.mem_write(POOL + (idx - 1) * BLOCK_STRIDE, bytes(b))


def service_step(func, pc):
    global next_handle
    events.append(("step", func, pc))
    if func == entry and pc == change_sets[entry][0]:
        mu.mem_write(FLAT + flat_slot, struct.pack("<i", IMPL_LOADED))
    elif func == entry and pc == change_sets[entry][1]:
        mu.mem_write(FLAT + flat_slot, struct.pack("<i", IMPL_UNLOADED))
    elif func == entry and pc in pool_allocs[entry]:
        h = (3 << 48) | next_handle
        make_block(next_handle, ARENA + (next_handle - 1) * 0x100, 16)
        next_handle += 1
        mu.mem_write(CTX + kRegOff + 8, struct.pack("<q", h))
    return 0


def hook(uc, addr, size, ud):
    insn = next(md.disasm(bytes(uc.mem_read(addr, 4)), addr), None)
    if not insn:
        return
    if arch == "arm64":
        if insn.mnemonic != "blr":
            return
        x4 = uc.reg_read(UC_ARM64_REG_X4)
        if x4 == STEP_VAL:
            w1 = uc.reg_read(UC_ARM64_REG_X1) & 0xFFFFFFFF
            w2 = uc.reg_read(UC_ARM64_REG_X2) & 0xFFFFFFFF
            uc.reg_write(UC_ARM64_REG_X0, service_step(w1, w2))
            uc.reg_write(UC_ARM64_REG_PC, addr + 4)
        elif x4 == DISP_VAL:
            events.append(("dispatch", uc.reg_read(UC_ARM64_REG_X1),
                           uc.reg_read(UC_ARM64_REG_X2)))
            uc.reg_write(UC_ARM64_REG_X0, IMPL_LOADED)
            uc.reg_write(UC_ARM64_REG_PC, addr + 4)
    else:
        if insn.mnemonic not in ("jalr", "jr"):
            return
        # service_step: jalr zero, t3, 0 ; service_dispatch: jalr ra, t3, 0
        # capstone prints offset-0 jalr as `jalr t3`, so decode rd/rs1 directly.
        word = struct.unpack("<I", bytes(uc.mem_read(addr, 4)))[0]
        rd, rs1 = (word >> 7) & 0x1F, (word >> 15) & 0x1F
        if rs1 != 28 or rd not in (0, 1):   # t3 = x28
            return
        t3 = uc.reg_read(UC_RISCV_REG_T3)
        if t3 == STEP_VAL:
            a1 = uc.reg_read(UC_RISCV_REG_A1) & 0xFFFFFFFF
            a2 = uc.reg_read(UC_RISCV_REG_A2) & 0xFFFFFFFF
            uc.reg_write(UC_RISCV_REG_A0, service_step(a1, a2))
            uc.reg_write(UC_RISCV_REG_PC, addr + 4)
        elif t3 == DISP_VAL:
            events.append(("dispatch", uc.reg_read(UC_RISCV_REG_A1),
                           uc.reg_read(UC_RISCV_REG_A2)))
            uc.reg_write(UC_RISCV_REG_A0, IMPL_LOADED)
            uc.reg_write(UC_RISCV_REG_PC, addr + 4)


mu.hook_add(UC_HOOK_CODE, hook)
mu.reg_write(UC_ARM64_REG_SP if arch == "arm64" else UC_RISCV_REG_SP,
             STACK + 0x8000)
mu.reg_write(UC_ARM64_REG_LR if arch == "arm64" else UC_RISCV_REG_RA, END)
# C++ entry receives (ctx, frame_base) in x0/x1 or a0/a1.
if arch == "arm64":
    mu.reg_write(UC_ARM64_REG_X0, CTX)
    mu.reg_write(UC_ARM64_REG_X1, FRAME)
else:
    mu.reg_write(UC_RISCV_REG_A0, CTX)
    mu.reg_write(UC_RISCV_REG_A1, FRAME)
try:
    mu.emu_start(BASE + offsets[entry], END)
except Exception as e:
    print(json.dumps({"suite": "multiarch-holder-emu", "arch": arch,
                      "error": str(e), "pc": hex(mu.reg_read(
                          UC_ARM64_REG_PC if arch == "arm64" else UC_RISCV_REG_PC))}))
    sys.exit(1)
res = struct.unpack("<q", bytes(mu.mem_read(CTX + kResultOff, 8)))[0]
err = struct.unpack("<i", bytes(mu.mem_read(CTX + kErrorOff, 4)))[0]
# Both DISPATCHes must take the hot path (flat table + code_addrs) with zero
# cold resolver calls; the service_step calls are $load/$unload/POOL_ALLOC.
ok = (res == expect and err == 0 and
      [e[0] for e in events].count("dispatch") == 0 and
      [e[0] for e in events].count("step") == 4)
print(json.dumps({"suite": "multiarch-holder-emu", "arch": arch,
                  "code_bytes": len(code), "result": res, "error": err,
                  "events": events, "ok": ok}))
sys.exit(0 if ok else 1)
