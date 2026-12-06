"""把远程编译任务排队，等服务可用时再执行（应对 Wandbox 的间歇 504）。

用法：
  python tests/remote/queue.py send  <payload.json>     # 投递一次，失败则入队
  python tests/remote/queue.py drain [--timeout 3600]   # 清空队列，逐个重试
  python tests/remote/queue.py status                   # 看队列里有什么

payload.json 就是 Wandbox 的请求体（code / codes / compiler / options）。结果写到
同目录的 <name>.result.json；成功即出队，失败保留等待下次。

设计取舍：不做后台守护进程，只做「入队 + 显式 drain」。这样它能在 CI 里当一步跑，
也不会在机器上留一个常驻进程。
"""
import argparse
import json
import pathlib
import sys
import time
import urllib.error
import urllib.request

API = "https://wandbox.org/api/compile.json"
UA = "jms-queue/1"
QUEUE = pathlib.Path(__file__).resolve().parents[2] / "build" / "remote_queue"


def _host_down(out):
    """The service answered, but the container never ran.

    Wandbox reports these as status 126 with an OCI/crun message in the
    compiler output. They are infrastructure failures, not results, so the task
    must stay queued.
    """
    blob = " ".join(str(out.get(k, "")) for k in
                    ("compiler_output", "compiler_error", "program_error"))
    return ("OCI runtime error" in blob or "crun:" in blob
            or "Resource temporarily unavailable" in blob
            or str(out.get("status")) == "126")


def _post(payload, timeout=300):
    req = urllib.request.Request(
        API, data=json.dumps(payload).encode("utf-8"),
        headers={"Content-Type": "application/json", "User-Agent": UA})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return json.loads(r.read().decode("utf-8"))


def _transient(err):
    """504 / 502 / 连接重置 / 容器起不来，都算「稍后再试」。"""
    if isinstance(err, urllib.error.HTTPError):
        return err.code in (429, 500, 502, 503, 504)
    return True


def send(payload_path):
    payload = json.loads(pathlib.Path(payload_path).read_text(encoding="utf-8"))
    try:
        out = _post(payload)
        if _host_down(out):
            raise RuntimeError("host down (status=%s)" % out.get("status"))
    except Exception as e:                                   # noqa: BLE001
        if not _transient(e):
            print("queue: permanent failure: %s" % e, file=sys.stderr)
            return 2
        QUEUE.mkdir(parents=True, exist_ok=True)
        name = "task-%d.json" % int(time.time() * 1000)
        (QUEUE / name).write_text(json.dumps(payload, ensure_ascii=False),
                                  encoding="utf-8")
        print("queue: service unavailable (%s) -> queued as %s" % (e, name))
        return 3
    print("queue: done\n%s" % json.dumps(out, ensure_ascii=False)[:2000])
    return 0


def drain(timeout=3600, interval=120):
    if not QUEUE.is_dir():
        print("queue: empty")
        return 0
    tasks = sorted(t for t in QUEUE.glob("task-*.json")
                   if not t.name.endswith(".result.json"))
    if not tasks:
        print("queue: empty")
        return 0
    deadline = time.time() + timeout
    pending = list(tasks)
    while pending and time.time() < deadline:
        still = []
        for t in pending:
            payload = json.loads(t.read_text(encoding="utf-8"))
            try:
                out = _post(payload)
                if _host_down(out):
                    raise RuntimeError("host down (status=%s)" % out.get("status"))
            except Exception as e:                           # noqa: BLE001
                if not _transient(e):
                    print("queue: %s permanent failure: %s" % (t.name, e),
                          file=sys.stderr)
                    continue
                print("queue: %s still waiting (%s)" % (t.name, e))
                still.append(t)
                continue
            res = t.with_suffix(".result.json")
            res.write_text(json.dumps(out, ensure_ascii=False, indent=1),
                           encoding="utf-8")
            t.unlink()
            print("queue: %s -> %s" % (t.name, res.name))
        pending = still
        if pending and time.time() < deadline:
            time.sleep(interval)
    if pending:
        print("queue: %d task(s) still pending after %ds" % (len(pending), timeout))
        return 3
    print("queue: drained")
    return 0


def status():
    if not QUEUE.is_dir():
        print("queue: empty")
        return 0
    tasks = sorted(t for t in QUEUE.glob("task-*.json")
                   if not t.name.endswith(".result.json"))
    for t in tasks:
        print("%s  %d bytes" % (t.name, t.stat().st_size))
    print("queue: %d pending" % len(tasks))
    return 0


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("send"); s.add_argument("payload")
    d = sub.add_parser("drain")
    d.add_argument("--timeout", type=int, default=3600)
    d.add_argument("--interval", type=int, default=120)
    sub.add_parser("status")
    a = ap.parse_args()
    if a.cmd == "send":
        return send(a.payload)
    if a.cmd == "drain":
        return drain(a.timeout, a.interval)
    return status()


if __name__ == "__main__":
    sys.exit(main())
