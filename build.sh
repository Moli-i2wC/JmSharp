#!/usr/bin/env bash
# Parallel build for the JMS toolchain.
#
# One-shot `g++ a.cpp b.cpp ... -o jms` compiles every translation unit
# serially. On this machine each file spends most of its wall time waiting on
# I/O (user CPU is ~0.3s for the whole build), so running the units in parallel
# roughly halves the total: ~2m05s instead of ~4m30s.
#
#   ./build.sh            -> build/jms.exe
#   ./build.sh out.exe    -> custom output
#   JOBS=4 ./build.sh     -> limit concurrency
set -e
cd "$(dirname "$0")"

CXX=${CXX:-g++}
FLAGS="-std=c++17 -O2 -I. -I third_party/mingw64/include -I third_party/i2wC"
OUT=${1:-build/jms.exe}
JOBS=${JOBS:-8}

SRCS=(
  jdk/assembler.cpp jdk/lexer.cpp jdk/parser.cpp jdk/codegen.cpp jdk/bundle.cpp
  common/classfile.cpp jer/runtime.cpp jer/ffi.cpp jer/native.cpp jer/filesys.cpp
  jer/backend_registry.cpp jer/backends/rwx.cpp jer/backends/backend_x64.cpp
  jer/backends/backend_arm64.cpp jer/backends/backend_riscv.cpp
  jer/archive.cpp jer/disasm.cpp jdk/superalloc.cpp jdk/recur_opt.cpp jdk/stack_array.cpp jdk/range_opt.cpp
  pipe/pipe.cpp lsp/lsp_short.cpp lsp/lsp_layer.cpp lsp/lsp_bridge.cpp cli/main.cpp
)
OBJDIR=$(mktemp -d)
trap 'rm -rf "$OBJDIR"' EXIT

pids=()
for i in "${!SRCS[@]}"; do
  "$CXX" $FLAGS -c "${SRCS[$i]}" -o "$OBJDIR/$i.o" &
  pids+=($!)
  # Throttle to JOBS concurrent compilers.
  if (( ${#pids[@]} >= JOBS )); then
    wait "${pids[0]}" || exit 1
    pids=("${pids[@]:1}")
  fi
done
for p in "${pids[@]}"; do wait "$p" || exit 1; done

"$CXX" "$OBJDIR"/*.o third_party/mingw64/lib/libffi.dll.a -o "$OUT"
echo "built $OUT"
