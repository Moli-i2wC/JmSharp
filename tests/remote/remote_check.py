"""Run the CORE runtime on a remote Linux compiler (Wandbox, no login).

Why: the developer host is Windows x64, so the x86-64 SysV emitter and the
POSIX RW->RX / read-only mapping branches cannot be executed locally.
Wandbox compiles and runs in an isolated Linux container at no cost.

The cloud image has no libffi development package, so jer/ffi.cpp is replaced
by tests/remote/ffi_stub.cpp and only examples without FFI are exercised.
The real bridge is still covered by the local full regression. No local
compiler is invoked by this script: all compilation happens remotely.

Usage:  python tests/remote/remote_check.py
"""
from __future__ import annotations

import json
import os
import time
import pathlib
import re
import sys
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[2]
API = "https://wandbox.org/api/compile.json"
UA = ("Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
      "(KHTML, like Gecko) Chrome/131.0 Safari/537.36")

SOURCES = [
    "common/jms_core.h", "common/classfile.h", "common/classfile.cpp",
    "jdk/assembler.h", "jdk/assembler.cpp",
    "jdk/jms_lang.h", "jdk/diag.h",
    "jdk/lexer.cpp", "jdk/parser.cpp", "jdk/codegen.cpp",
    # v0.6.0 compile-time passes (stack array / range proof / recursion).
    "jdk/superalloc.h", "jdk/superalloc.cpp",
    "jdk/recur_opt.h", "jdk/recur_opt.cpp",
    "jdk/stack_array.h", "jdk/stack_array.cpp",
    "jdk/range_opt.h", "jdk/range_opt.cpp",
    "jdk/bundle.h", "jdk/bundle.cpp",
    "jer/ffi.h", "jer/runtime.h", "jer/runtime.cpp",
    "jer/filesys.h", "jer/filesys.cpp",
    "jer/platform.h", "jer/native.h", "jer/native.cpp",
    "jer/backend_api.h", "jer/backend_registry.h", "jer/backend_registry.cpp",
    "jer/backends/aarch64.h", "jer/backends/rwx.h", "jer/backends/rwx.cpp",
    "jer/backends/backend_x64.cpp", "jer/backends/backend_arm64.cpp",
    "jer/backends/backend_riscv.cpp",
    "tests/remote/ffi_stub.cpp",
    "lib/mstring.msh",           # uploaded flat: $include finds it in "."
]
# Fast loop: the front end only (`compile_jms` -> image bytes). No runtime, no
# libffi, no execution -- so the payload is ~45% smaller and the compile is a
# fraction of the cost. That keeps the common case off the gateway's timeout.
FAST_SOURCES = [
    "common/jms_core.h", "common/classfile.h",
    "jdk/assembler.h", "jdk/assembler.cpp",
    "jdk/jms_lang.h", "jdk/diag.h",
    "jdk/lexer.cpp", "jdk/parser.cpp", "jdk/codegen.cpp",
    # v0.6.0 compile-time passes codegen.cpp links against.
    "jdk/superalloc.h", "jdk/superalloc.cpp",
    "jdk/recur_opt.h", "jdk/recur_opt.cpp",
    "jdk/stack_array.h", "jdk/stack_array.cpp",
    "jdk/range_opt.h", "jdk/range_opt.cpp",
]

FAST_EXAMPLES = [
    ("arith", "msa"),
    ("lang_change", "jms"),
    ("lang_object", "jms"),
]

EXAMPLES = [
    ("arith", "msa", 42),
    ("loop", "msa", 45),
    ("core_calls", "jms", 120),   # recursive inline CALL + frame layers
    ("core_spill", "jms", 55),    # CALL with explicit spill slots
    ("lang_change", "jms", 11),   # @change folded into direct CALL
    ("lang_lchange", "jms", 102), # @Lchange keeps runtime DISPATCH
    ("lang_array", "jms", 42),    # alloc(n) + constant subscripts
    ("lang_string", "jms", 1),    # backquoted string literal
    ("lang_dynindex", "jms", 32), # register-held LOAD/STORE offset
    ("lang_full", "jms", 1),       # Q64.64 fixed point arithmetic + compares
    ("lang_f64_arith", "jms", 1),  # native FADD/FSUB/FMUL/FDIV/FCMP
    ("lang_interp", "jms", 1),     # ${} string interpolation
    ("lang_interp_scalar", "jms", 1),  # scalar format kinds + packed text
    ("lang_float_params", "jms", 1),   # f32/f64 params + full register pairs
    ("lang_float_spill", "jms", 1),    # 2.7 spill before a nested CALL
    ("lang_full_return", "jms", 1),    # full return via a pool box
    ("lang_convert", "jms", 1),        # to_int/to_f64/to_f32/to_full + else if
    ("lang_scope2", "jms", 1),         # if/while/for block scoping
    ("lang_valt", "jms", 1),           # valt as a first-class value handle
    ("lang_div_live", "jms", 1),       # IDIV liveness: live values survive
    ("lang_print", "jms", 0),          # print/println/len (stdout)
    ("lang_entries", "jms", 7),        # @entry / @main(priority) default entry
    ("lang_str_logic", "jms", 6),      # @logic string operators from .msh
    ("lang_entry_class", "jms", 3),    # @entry class + env list + cout
    ("lang_io", "jms", 0),             # cin + switch (stdin is empty: zero)
    ("lang_str_cat", "jms", 11),       # string + via @logic
    ("lang_argv", "jms", 0),          # argc/argv (empty here)
    ("lang_template", "jms", 11),       # @templete monomorphisation
    ("lang_object", "jms", 24),         # records: new/fields/methods
    ("lang_hooks", "jms", 0),          # @edit/@add hook table (v3)
    ("lang_fold", "jms", 12),         # identical instance folding
    ("lang_scope", "jms", 12),     # nested block shadowing
    # lang_f64 / lang_f32 are excluded: they need the real libffi bridge,
    # which the remote stub intentionally omits. Covered by local regression.
    ("lang_for", "jms", 25),      # for / break / continue
]


def flatten(text: str, rel: str = "") -> str:
    def repl(m: re.Match[str]) -> str:
        return '#include "%s"' % pathlib.PurePosixPath(m.group(1)).name
    text = re.sub(r'#include\s+"(?:common|jdk|jer)/([^"]+)"', repl, text)
    # All implementation files are included into ONE translation unit, so
    # their anonymous-namespace helper types would collide. Give the three
    # Fixup structs unique names; everything else already has distinct names.
    if rel.endswith(("assembler.cpp", "codegen.cpp", "native.cpp")):
        tag = pathlib.PurePosixPath(rel).stem
        text = re.sub(r'\bFixup\b', "Fixup_" + tag, text)
    return text


def make_main(sources=None, fast=False) -> str:
    # Wandbox uploads `codes` as files in the work dir but compiles only the
    # main translation unit, so pull every implementation into it explicitly.
    srcs = sources if sources is not None else SOURCES
    cpp_includes = "\n".join('#include "%s"' % pathlib.PurePosixPath(p).name
                             for p in srcs if p.endswith(".cpp"))
    if fast:
        head = """// Generated by tests/remote/remote_check.py --fast: front end only.
#include "assembler.h"
#include "jms_lang.h"
#include <cstdio>
#include <string>
/*CPP_INCLUDES*/
using namespace jms;
static bool check(const char* name, const char* src, bool jms) {
    Program p = jms ? compile_jms(src) : assemble(src);
    if (p.functions.empty()) {
        std::printf("FAIL %s: no functions emitted\\n", name);
        return false;
    }
    size_t insts = 0;
    for (const auto& f : p.functions) insts += f.insts.size();
    std::printf("PASS %-16s funcs=%zu insts=%zu\\n", name,
                p.functions.size(), insts);
    return true;
}
int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    bool ok = true;
"""
        parts = [head.replace("/*CPP_INCLUDES*/", cpp_includes)]
        for name, ext in FAST_EXAMPLES:
            src = (ROOT / "examples" / ("%s.%s" % (name, ext))).read_text(encoding="utf-8")
            parts.append('    ok &= check("%s.%s", R"JMS(%s)JMS", %s);\n'
                         % (name, ext, src, "true" if ext == "jms" else "false"))
        parts.append('    std::printf(ok ? "REMOTE_FRONTEND_CHECK_PASS\\n" '
                     ': "REMOTE_FRONTEND_CHECK_FAIL\\n");\n'
                     '    return ok ? 0 : 1;\n}\n')
        return "".join(parts)

    parts = ["""// Generated by tests/remote/remote_check.py - remote Linux core check only.
#include "assembler.h"
#include "runtime.h"
#include "jms_lang.h"
#include <cstdio>
#include <string>
/*CPP_INCLUDES*/
using namespace jms;
static bool check(const char* name, const char* src, int64_t expect, bool jms) {
    Program p = jms ? compile_jms(src) : assemble(src);
    write_msrt(p, "remote_case.msrt");
    for (Engine eng : {Engine::NATIVE, Engine::TEMPLATE}) {
        JER jer;
        jer.init("remote_case.msrt");
        RunOptions opt; opt.engine = eng;
        RunResult r = jer.execute(opt);
        if (r.value != expect) {
            std::printf("FAIL %s engine=%s got=%lld want=%lld\\n", name,
                        eng == Engine::NATIVE ? "native" : "template",
                        (long long)r.value, (long long)expect);
            return false;
        }
    }
    std::printf("PASS %-16s = %lld (native == template)\\n", name, (long long)expect);
    return true;
}
int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (!spec_protocol_selftest()) { std::printf("FAIL protocol selftest\\n"); return 1; }
    std::printf("PASS protocol selftest (5.1/5.2/5.5/5.7/7.3)\\n");
    bool ok = true;
""".replace("/*CPP_INCLUDES*/", cpp_includes)]
    ok = True
    for name, ext, expect in EXAMPLES:
        src = (ROOT / "examples" / ("%s.%s" % (name, ext))).read_text(encoding="utf-8")
        parts.append('    ok &= check("%s.%s", R"JMS(%s)JMS", %d, %s);\n'
                     % (name, ext, src, expect, "true" if ext == "jms" else "false"))
    parts.append('    std::printf("platform=%s  budget=%d\\n", current_platform().name,\n'
                 '                current_platform().slot_budget);\n'
                 '    std::printf(ok ? "REMOTE_CORE_CHECK_PASS\\n" : "REMOTE_CORE_CHECK_FAIL\\n");\n'
                 '    return ok ? 0 : 1;\n}\n')
    return "".join(parts)


def main() -> int:
    fast = "--fast" in sys.argv[1:]
    sources = FAST_SOURCES if fast else SOURCES
    codes = []
    for rel in sources:
        text = (ROOT / rel).read_text(encoding="utf-8", errors="replace")
        codes.append({"file": pathlib.PurePosixPath(rel).name,
                      "code": flatten(text, rel)})
    payload = {
        "code": make_main(sources, fast),
        "codes": codes,
        "compiler": "gcc-13.2.0",
        "options": "",
        "compiler-option-raw": "-std=c++17",
        "save": True,
    }
    req = urllib.request.Request(
        API, data=json.dumps(payload).encode("utf-8"),
        headers={"Content-Type": "application/json", "User-Agent": UA})
    print("uploading %d files (%d bytes) to remote Linux compiler..." %
          (len(codes) + 1, len(json.dumps(payload))))
    try:
        with urllib.request.urlopen(req, timeout=300) as r:
            result = json.loads(r.read().decode("utf-8"))
    except Exception as e:
        print("remote request failed: %s" % e, file=sys.stderr)
        # Service flakiness is not a test result: park the payload so it can be
        # re-sent later with `queue.py drain` instead of recompiling everything.
        if os.environ.get("JMS_QUEUE_ON_FAIL", "1") != "0":
            qdir = ROOT / "build" / "remote_queue"
            qdir.mkdir(parents=True, exist_ok=True)
            name = "task-%d.json" % int(time.time() * 1000)
            (qdir / name).write_text(json.dumps(payload, ensure_ascii=False),
                                     encoding="utf-8")
            print("queued as build/remote_queue/%s (drain: "
                  "python tests/remote/queue.py drain)" % name)
        return 2
    # A container that never starts answers 200 with status 126. That is the
    # host being unavailable, not this check failing.
    _blob = " ".join(str(result.get(k, "")) for k in
                     ("compiler_output", "compiler_error", "program_error"))
    if str(result.get("status")) == "126" or "OCI runtime error" in _blob \
            or "crun:" in _blob:
        print("remote host unavailable (status=126, container did not start)",
              file=sys.stderr)
        if os.environ.get("JMS_QUEUE_ON_FAIL", "1") != "0":
            qdir = ROOT / "build" / "remote_queue"
            qdir.mkdir(parents=True, exist_ok=True)
            name = "task-%d.json" % int(time.time() * 1000)
            (qdir / name).write_text(json.dumps(payload, ensure_ascii=False),
                                     encoding="utf-8")
            print("queued as build/remote_queue/%s" % name)
        return 3
    if result.get("compiler_error"):
        print("REMOTE COMPILE ERROR:\n" + result["compiler_error"])
    if result.get("compiler_output"):
        print("compiler output:\n" + result["compiler_output"][:2000])
    print(result.get("program_output", "")[:12000])
    if result.get("program_error"):
        print("program stderr:\n" + result["program_error"][:2000], file=sys.stderr)
    if result.get("permlink"):
        print("remote transcript: https://wandbox.org/permlink/%s" % result["permlink"])
    marker = "REMOTE_FRONTEND_CHECK_PASS" if fast else "REMOTE_CORE_CHECK_PASS"
    if result.get("status") != "0" or marker not in result.get("program_output", ""):
        print("REMOTE %s FAILED (status=%s)"
              % ("FRONTEND CHECK" if fast else "CORE CHECK", result.get("status")))
        return 1
    print("REMOTE %s PASSED on %s"
          % ("FRONTEND CHECK" if fast else "CORE CHECK",
             result.get("compiler", "gcc-head")))
    return 0


if __name__ == "__main__":
    sys.exit(main())
