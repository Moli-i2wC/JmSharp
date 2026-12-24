#!/usr/bin/env python3
"""I/O demote suite driver: builds and runs the C++ MemoryPool probe.

Usage: io_demote_probe.py <bin> <rounds>

The C++ probe (tests/bench/io_demote_probe.cpp) measures demote/load latency
and asserts nullptr-after-demote, handle stability, idempotency and pin
protection directly against MemoryPool -- no runtime default path is changed.
"""
import json
import os
import pathlib
import shutil
import subprocess
import sys

binpath, rounds = sys.argv[1], int(sys.argv[2])
bdir = pathlib.Path(binpath).parent
root = pathlib.Path(__file__).resolve().parents[2]
probe = bdir / "io_probe.exe" if (bdir / "io_probe.exe").exists() else bdir / "io_probe"

if not probe.exists():
    cc = shutil.which("g++") or shutil.which("clang++")
    if not cc:
        print(json.dumps({"suite": "io-demote", "error": "no C++ compiler"}))
        sys.exit(1)
    inc = ["-I.", "-I", "third_party/i2wC"]
    if (root / "third_party" / "mingw64" / "include" / "ffi.h").exists():
        inc += ["-I", "third_party/mingw64/include"]
    srcs = ["tests/bench/io_demote_probe.cpp",
            "jdk/assembler.cpp", "jdk/lexer.cpp", "jdk/parser.cpp",
            "jdk/codegen.cpp", "jdk/bundle.cpp", "jdk/superalloc.cpp",
            "jdk/recur_opt.cpp", "jdk/stack_array.cpp", "jdk/range_opt.cpp",
            "common/classfile.cpp", "jer/runtime.cpp", "jer/ffi.cpp",
            "jer/native.cpp", "jer/backend_registry.cpp",
            "jer/backends/rwx.cpp", "jer/backends/backend_x64.cpp",
            "jer/backends/backend_arm64.cpp", "jer/backends/backend_riscv.cpp",
            "jer/filesys.cpp", "jer/archive.cpp",
            "jer/disasm.cpp"]
    # The bundled libffi.dll.a is a WINDOWS import library: linking it on
    # Linux produces "dangerous relocation: R_AMD64_IMAGEBASE". Only use it
    # on Windows; POSIX goes through pkg-config below.
    mingw_libffi = root / "third_party" / "mingw64" / "lib" / "libffi.dll.a"
    libffi = (str(mingw_libffi)
              if sys.platform == "win32" and mingw_libffi.exists() else None)
    cmd = [cc, "-std=c++17", "-O2"] + inc + srcs + ["-o", str(probe)]
    if libffi:
        cmd.append(libffi)
    elif sys.platform != "win32":
        # Linux/macOS need the system libffi + libdl explicitly; the probe
        # links the full runtime, not just MemoryPool.
        r = subprocess.run(["pkg-config", "--libs", "libffi"],
                           capture_output=True, text=True)
        cmd.extend((r.stdout.strip() or "-lffi").split())
        if sys.platform == "linux":
            cmd.append("-ldl")
    r = subprocess.run(cmd, cwd=str(root), capture_output=True, text=True)
    if r.returncode != 0:
        print(json.dumps({"suite": "io-demote", "error": "probe build failed",
                          "stderr": r.stderr[-400:]}))
        sys.exit(1)

r = subprocess.run([str(probe), str(rounds)], capture_output=True, text=True)
if r.returncode != 0:
    print(json.dumps({"suite": "io-demote", "error": r.stderr[-300:]}))
    sys.exit(1)
data = json.loads(r.stdout)

# Disk mode has two extra failure contracts: a failed write must leave the
# block in RAM, and a failed read must report an error while keeping the same
# handle. Run each in its own process so no environment mutation is needed.
if data.get("disk_flash"):
    for mode, flag in (("fail-write", "JMS_FLASH_FAIL_WRITE"),
                       ("fail-read", "JMS_FLASH_FAIL_READ")):
        env = dict(os.environ)
        env[flag] = "1"
        fr = subprocess.run([str(probe), "1", mode], capture_output=True,
                            text=True, env=env)
        if fr.returncode == 0:
            data.update(json.loads(fr.stdout))
        else:
            data[mode + "_error"] = fr.stderr[-200:]
print(json.dumps(data))
