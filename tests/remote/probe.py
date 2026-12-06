"""Quick availability probe for the remote Linux compiler.

The full check compiles the whole toolchain (~300 KB of source); this one sends
a two-line program, so it answers "is the service up?" in seconds. Exit code 0
means usable, 1 means the service is down (504, container exhaustion, ...).
"""
import json
import sys
import urllib.request

API = "https://wandbox.org/api/compile.json"
BODY = {
    "code": '#include <cstdio>\nint main(){ std::printf("ok\\n"); return 0; }\n',
    "compiler": "gcc-13.2.0",
    "options": "",
    "compiler-option-raw": "-std=c++17",
}


def main() -> int:
    req = urllib.request.Request(
        API, data=json.dumps(BODY).encode("utf-8"),
        headers={"Content-Type": "application/json",
                 "User-Agent": "jms-probe/1"})
    try:
        with urllib.request.urlopen(req, timeout=120) as r:
            out = json.loads(r.read().decode("utf-8"))
        ok = out.get("status") == "0" and "ok" in (out.get("program_output") or "")
        print("remote: %s (status=%s)" % ("UP" if ok else "ODD", out.get("status")))
        return 0 if ok else 1
    except Exception as e:                      # noqa: BLE001 - report anything
        print("remote: DOWN (%s)" % e)
        return 1


if __name__ == "__main__":
    sys.exit(main())
