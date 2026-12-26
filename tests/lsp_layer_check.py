#!/usr/bin/env python3
# ---------------------------------------------------------------------------
# LSP Layer + Pipe Layer guard: JLSF v1 short file + cross-platform named pipe.
#
# Verifies:
#   1. jms lsp-gen emits a valid JLSF v1 file (magic, version, body size,
#      independent CRC32, source hash, record count) much smaller than an
#      equivalent JSON index.
#   2. jms lsp-query answers definition / references / hover / completion /
#      documentSymbol / diagnostics / semanticTokens from the short file only.
#   3. Corrupted short files are rejected by CRC32.
#   4. jms lsp-bridge serves LSP JSON-RPC over the JMS Pipe Layer (JMP1 frames
#      with CRC32), including `jms/shortFile.binary` returning the raw JLSF
#      short file as a pipe::kJlsf frame, plus ping/pong.
# ---------------------------------------------------------------------------
import json
import os
import struct
import subprocess
import sys
import tempfile

BIN = sys.argv[1] if len(sys.argv) > 1 else "./build/jms.exe"
SRC = sys.argv[2] if len(sys.argv) > 2 else "examples/lang_change_v2.jms"
PIPE_NAME = "lsp-check-%d" % os.getpid()


def crc32(data):
    c = 0xFFFFFFFF
    for b in data:
        c ^= b
        for _ in range(8):
            c = (c >> 1) ^ (0xEDB88320 & (0 - (c & 1)))
    return (~c) & 0xFFFFFFFF


def run(args, timeout=60):
    p = subprocess.run([BIN] + args, capture_output=True, text=True, timeout=timeout)
    if p.returncode != 0:
        raise AssertionError("command failed: %s\n%s\n%s" %
                             (args, p.stdout[-800:], p.stderr[-800:]))
    return p.stdout


def jmp1(kind, payload):
    return b"JMP1" + struct.pack("<III", kind, len(payload), crc32(payload)) + payload


def lsp_frame(obj):
    body = json.dumps(obj, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    body = ("Content-Length: %d\r\n\r\n" % len(body)).encode("ascii") + body
    return jmp1(1, body)


def read_exact(stream, n):
    out = b""
    while len(out) < n:
        chunk = stream.read(n - len(out))
        if not chunk:
            raise AssertionError("pipe closed (got %d/%d bytes)" % (len(out), n))
        out += chunk
    return out


def read_jmp1(stream):
    head = read_exact(stream, 16)
    assert head[:4] == b"JMP1", "bad JMP1 magic: %r" % head[:4]
    kind, size, want = struct.unpack_from("<III", head, 4)
    payload = read_exact(stream, size)
    assert crc32(payload) == want, "JMP1 CRC32 mismatch"
    return kind, payload


def parse_lsp(body):
    head, rest = body.split(b"\r\n\r\n", 1)
    length = None
    for line in head.decode("ascii").split("\r\n"):
        if line.lower().startswith("content-length:"):
            length = int(line.split(":", 1)[1].strip())
    assert length is not None and len(rest) >= length, "bad LSP Content-Length"
    return json.loads(rest[:length].decode("utf-8"))


def main():
    with tempfile.TemporaryDirectory(prefix="jms-lsp-") as td:
        sf_path = os.path.join(td, "doc.jlsf")
        out = run(["lsp-gen", SRC, sf_path])
        stats = json.loads(out.strip().split("  ", 1)[1])
        data = open(sf_path, "rb").read()
        assert data[:4] == b"JLSF", "bad magic"
        ver, flags, body_size, want_crc, src_hash, recs = struct.unpack_from("<HHIIII", data, 4)
        assert ver == 1 and flags == 0, "bad header"
        assert body_size == len(data) - 24, "body size mismatch"
        assert crc32(data[24:]) == want_crc, "CRC32 mismatch"
        assert stats["symbols"] > 0 and stats["occurrences"] > 0
        assert stats["tokens"] > 0 and stats["records"] == recs
        assert stats["bytes"] == len(data)

        queries = {}
        for kind in ("diagnostics", "documentSymbol", "completion", "semanticTokens"):
            queries[kind] = json.loads(run(["lsp-query", sf_path, kind]))
        assert isinstance(queries["diagnostics"], list)
        assert isinstance(queries["documentSymbol"], list) and queries["documentSymbol"]
        assert isinstance(queries["completion"], list) and len(queries["completion"]) > 10
        assert isinstance(queries["semanticTokens"], list) and queries["semanticTokens"]

        # Compactness: JLSF binary must be smaller than the equivalent JSON index.
        json_equiv = json.dumps(queries, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
        ratio = len(data) / max(1, len(json_equiv))
        assert len(data) < len(json_equiv), \
            "JLSF is not compact: %d vs JSON %d" % (len(data), len(json_equiv))

        sym = next(s for s in queries["documentSymbol"] if len(s["name"]) >= 3)
        line = sym["range"]["start"]["line"] + 1
        col = sym["range"]["start"]["character"] + 1
        defs = json.loads(run(["lsp-query", sf_path, "definition", str(line), str(col)]))
        refs = json.loads(run(["lsp-query", sf_path, "references", str(line), str(col)]))
        hover = json.loads(run(["lsp-query", sf_path, "hover", str(line), str(col)]))
        assert defs and defs[0]["range"]["start"]["line"] == line - 1, \
            "definition mismatch for %s at %d:%d: %s" % (sym["name"], line, col, defs)
        assert refs, "no references for %s" % sym["name"]
        assert hover and sym["name"] in hover["contents"]["value"], "hover mismatch: %s" % hover

        # CRC32 guard on a corrupted short file.
        bad = bytearray(data)
        bad[24 + 2] ^= 0x01
        bad_path = os.path.join(td, "bad.jlsf")
        open(bad_path, "wb").write(bad)
        p = subprocess.run([BIN, "lsp-query", bad_path, "diagnostics"],
                           capture_output=True, text=True)
        assert p.returncode != 0 and "CRC32" in p.stderr, "corrupted file accepted"

        # -------------------------------------------------------------------
        # Cross-platform pipe bridge (JMP1 frames, no TCP / no proxy)
        # -------------------------------------------------------------------
        server = subprocess.Popen(
            [BIN, "lsp-bridge", "--pipe=" + PIPE_NAME, "--once"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        client = subprocess.Popen(
            [BIN, "lsp-bridge", "--client", "--pipe=" + PIPE_NAME],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            def ask(_id, method, params=None, notify=False, want_kind=1):
                if os.environ.get("LSP_VERBOSE"):
                    print("ASK", _id, method, file=sys.stderr, flush=True)
                msg = {"jsonrpc": "2.0", "method": method}
                if not notify:
                    msg["id"] = _id
                if params is not None:
                    msg["params"] = params
                client.stdin.write(lsp_frame(msg))
                client.stdin.flush()
                if notify:
                    return None
                while True:
                    kind, payload = read_jmp1(client.stdout)
                    if os.environ.get("LSP_VERBOSE"):
                        print("  FRAME", kind, len(payload), file=sys.stderr, flush=True)
                    if kind == 1:
                        resp = parse_lsp(payload)
                        if resp.get("method") == "textDocument/publishDiagnostics":
                            continue
                        if want_kind == 1 and resp.get("id") == _id:
                            if os.environ.get("LSP_VERBOSE"):
                                print("  RESP", str(resp)[:300], file=sys.stderr, flush=True)
                            return resp
                        raise AssertionError("unexpected reply: %s" % resp)
                    if kind == want_kind:
                        return payload
                    raise AssertionError("unexpected frame kind %d" % kind)

            # Pipe-level ping/pong.
            client.stdin.write(jmp1(3, b""))
            client.stdin.flush()
            pk, pp = read_jmp1(client.stdout)
            assert pk == 4 and pp == b"", "ping/pong failed"

            init = ask(1, "initialize", {"processId": None, "rootUri": None,
                                         "capabilities": {}})
            assert init["result"]["capabilities"]["definitionProvider"] is True
            assert init["result"]["capabilities"]["experimental"]["jmsPipe"] is True
            ask(None, "initialized", {}, notify=True)

            uri = "file:///" + os.path.abspath(SRC).replace("\\", "/")
            src_text = open(SRC, "r", encoding="utf-8").read()
            ask(None, "textDocument/didOpen",
                {"textDocument": {"uri": uri, "languageId": "jms",
                                  "version": 1, "text": src_text}}, notify=True)

            pos = {"line": line - 1, "character": col - 1}
            td = {"uri": uri}
            p_def = ask(2, "textDocument/definition", {"textDocument": td, "position": pos})
            assert p_def["result"] and p_def["result"][0]["uri"] == uri, p_def
            assert p_def["result"][0]["range"]["start"]["line"] == line - 1, p_def
            p_ref = ask(3, "textDocument/references",
                        {"textDocument": td, "position": pos,
                         "context": {"includeDeclaration": True}})
            assert p_ref["result"] and p_ref["result"][0]["uri"] == uri, p_ref
            p_hover = ask(4, "textDocument/hover", {"textDocument": td, "position": pos})
            assert sym["name"] in p_hover["result"]["contents"]["value"], p_hover
            p_comp = ask(5, "textDocument/completion", {"textDocument": td, "position": pos})
            assert any(c["label"] == sym["name"] for c in p_comp["result"]), p_comp
            p_syms = ask(6, "textDocument/documentSymbol", {"textDocument": td})
            assert p_syms["result"] == queries["documentSymbol"], "documentSymbol mismatch"
            p_tok = ask(7, "textDocument/semanticTokens/full", {"textDocument": td})
            assert p_tok["result"]["data"] == queries["semanticTokens"], "tokens mismatch"
            p_sf = ask(8, "jms/shortFile", {"textDocument": td})
            assert p_sf["result"]["magic"] == "JLSF", p_sf
            assert p_sf["result"]["symbols"] == stats["symbols"], p_sf
            p_unknown = ask(9, "textDocument/formatting", {"textDocument": td})
            assert p_unknown["error"]["code"] == -32601, p_unknown

            # Raw JLSF short file over the pipe (pipe::kJlsf frame).
            raw_jlsf = ask(10, "jms/shortFile.binary", {"textDocument": td}, want_kind=2)
            assert raw_jlsf[:4] == b"JLSF" and crc32(raw_jlsf[24:]) == \
                struct.unpack_from("<I", raw_jlsf, 12)[0], "bad JLSF frame"
            assert struct.unpack_from("<I", raw_jlsf, 20)[0] == stats["records"], \
                "JLSF record count mismatch"
            ask(11, "shutdown")
            ask(None, "exit", notify=True)
            client.stdin.close()
        finally:
            for proc in (client, server):
                try:
                    proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    proc.kill()
        assert server.returncode == 0, "server exit=%s stderr=%s" % (
            server.returncode, server.stderr.read())
        assert client.returncode == 0, "client exit=%s stderr=%s" % (
            client.returncode, client.stderr.read())

    print("  %-24s OK  (JLSF %d B, %.1f%% of JSON, JMP1 pipe)" %
          ("lsp layer + pipe", len(data), ratio * 100))
    return 1


if __name__ == "__main__":
    sys.exit(0 if main() else 1)
