#!/usr/bin/env python3
"""Push JmSharp to GitHub and trigger the clean Linux 4-dimension benchmark.

WHY THIS EXISTS
  On this Windows host `git push` pops up the Git Credential Manager ("select
  user"), then fails with "string mismatch"/"hash algorithm" errors. This
  script uses ONLY the GitHub REST API over HTTPS:
    - no git subprocess for authentication (no popup)
    - no shell string interpolation of the token (no "string binding" issues)
    - token is read from git credential store via Python stdin, or passed via
      the JMS_GH_TOKEN environment variable.

WHAT IT DOES
  1. Read the token (env JMS_GH_TOKEN, else git credential fill via stdin).
  2. Upload every tracked file in ONE commit (Git Data API: blobs -> tree ->
     commit -> ref). Empty repos are bootstrapped with a first Contents API
     PUT so the Git Data API becomes usable.
  3. Trigger the `benchmark-4d` workflow_dispatch job (clean ubuntu-24.04).
  4. Poll until the run concludes.
  5. Download the `bench-4d-result` artifact and print bench.txt.

USAGE
  python tests/remote/github_bench.py                 # full push + bench
  python tests/remote/github_bench.py --upload-only   # just push, no trigger
  python tests/remote/github_bench.py --trigger-only  # repo already has code
  JMS_GH_TOKEN=ghp_xxx python tests/remote/github_bench.py
"""
from __future__ import annotations

import argparse
import base64
import json
import os
import pathlib
import subprocess
import sys
import time
import urllib.error
import urllib.request

OWNER = "Moli-i2wC"
REPO = "JmSharp"
BRANCH = "master"
API = "https://api.github.com"
ROOT = pathlib.Path(__file__).resolve().parents[2]
WORKFLOW = "ci.yml"


def read_token() -> str:
    tok = os.environ.get("JMS_GH_TOKEN", "").strip()
    if tok:
        return tok
    # No popup: feed the credential query on stdin, parse stdout in Python.
    try:
        p = subprocess.run(
            ["git", "credential", "fill"],
            input="protocol=https\nhost=github.com\n\n",
            capture_output=True, text=True, timeout=30,
        )
        for line in p.stdout.splitlines():
            if line.startswith("password="):
                return line.split("=", 1)[1].strip()
    except Exception:
        pass
    raise SystemExit(
        "No GitHub token. Set JMS_GH_TOKEN=<token> in the environment "
        "(preferred), or configure git credential manager."
    )


TOKEN = read_token()


def api(method: str, path: str, data=None, timeout: int = 120, raw: bool = False):
    url = API + path
    body = json.dumps(data).encode("utf-8") if data is not None else None
    headers = {
        "Authorization": "Bearer " + TOKEN,
        "Accept": "application/vnd.github+json",
        "X-GitHub-Api-Version": "2022-11-28",
        "User-Agent": "JmSharp-GitHub-Bench",
    }
    if body is not None:
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=body, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            payload = r.read()
            if raw:
                return payload
            return json.loads(payload) if payload else {}
    except urllib.error.HTTPError as e:
        err = e.read().decode("utf-8", "replace")
        raise RuntimeError("%s %s -> HTTP %s: %s" % (method, path, e.code, err[:500]))


def is_empty() -> bool:
    try:
        api("GET", "/repos/%s/%s/contents/" % (OWNER, REPO), timeout=30)
        return False
    except RuntimeError as e:
        return "empty" in str(e).lower() or "404" in str(e)


def bootstrap() -> None:
    """Empty repos reject the Git Data API (409). Create one file via Contents."""
    print("[bootstrap] empty repo -> creating initial commit via Contents API")
    payload = {
        "message": "init: bootstrap JmSharp repository",
        "content": base64.b64encode(b"# JmSharp\n\nBootstrap commit.\n").decode(),
        "branch": BRANCH,
    }
    api("PUT", "/repos/%s/%s/contents/README.md" % (OWNER, REPO), payload, timeout=60)


def tracked_files():
    out = subprocess.check_output(["git", "ls-files"], cwd=ROOT, text=True)
    files = []
    for line in out.splitlines():
        p = ROOT / line
        if p.is_file():
            files.append((line, p))
    return files


def upload_all() -> str:
    """Upload all tracked files as one commit via Git Data API. Returns commit sha."""
    if is_empty():
        bootstrap()

    files = tracked_files()
    print("[upload] %d files -> creating blobs" % len(files))

    # Get current HEAD tree so unchanged files are preserved.
    ref = api("GET", "/repos/%s/%s/git/ref/heads/%s" % (OWNER, REPO, BRANCH), timeout=30)
    head_sha = ref["object"]["sha"]
    commit = api("GET", "/repos/%s/%s/git/commits/%s" % (OWNER, REPO, head_sha), timeout=30)
    base_tree = commit["tree"]["sha"]

    tree = []
    for i, (rel, path) in enumerate(files):
        content = path.read_bytes()
        blob = api("POST", "/repos/%s/%s/git/blobs" % (OWNER, REPO), {
            "content": base64.b64encode(content).decode("utf-8"),
            "encoding": "base64",
        }, timeout=60)
        mode = "100755" if (path.stat().st_mode & 0o111) else "100644"
        tree.append({"path": rel, "mode": mode, "type": "blob", "sha": blob["sha"]})
        if (i + 1) % 50 == 0:
            print("  blobs %d/%d" % (i + 1, len(files)))

    print("[upload] creating tree (%d entries)" % len(tree))
    new_tree = api("POST", "/repos/%s/%s/git/trees" % (OWNER, REPO), {
        "base_tree": base_tree, "tree": tree,
    }, timeout=120)

    print("[upload] creating commit")
    new_commit = api("POST", "/repos/%s/%s/git/commits" % (OWNER, REPO), {
        "message": "v0.6.0: stack-array + branchless TABLE_ADD + range analysis\n\n"
                   "Full local tree pushed for clean Linux benchmark.",
        "tree": new_tree["sha"], "parents": [head_sha],
    }, timeout=60)

    api("PATCH", "/repos/%s/%s/git/refs/heads/%s" % (OWNER, REPO, BRANCH),
        {"sha": new_commit["sha"], "force": False}, timeout=60)
    print("[upload] DONE commit=%s" % new_commit["sha"][:12])
    return new_commit["sha"]


def trigger() -> int:
    print("[trigger] dispatching workflow %s (ref=%s)" % (WORKFLOW, BRANCH))
    api("POST", "/repos/%s/%s/actions/workflows/%s/dispatches" % (OWNER, REPO, WORKFLOW),
        {"ref": BRANCH}, timeout=60)
    # Find the run created by this dispatch.
    deadline = time.time() + 90
    while time.time() < deadline:
        runs = api("GET", "/repos/%s/%s/actions/runs?event=workflow_dispatch&per_page=5"
                   % (OWNER, REPO), timeout=30)
        for run in runs.get("workflow_runs", []):
            if run.get("status") in ("queued", "in_progress", "completed"):
                print("[trigger] run id=%s status=%s url=%s"
                      % (run["id"], run["status"], run["html_url"]))
                return run["id"]
        time.sleep(3)
    raise RuntimeError("could not find dispatched run")


def wait_run(run_id: int) -> dict:
    print("[wait] polling run %s every 15s" % run_id)
    while True:
        run = api("GET", "/repos/%s/%s/actions/runs/%s" % (OWNER, REPO, run_id), timeout=30)
        status = run.get("status")
        conclusion = run.get("conclusion")
        print("  status=%s conclusion=%s" % (status, conclusion))
        if status == "completed":
            return run
        time.sleep(15)


def fetch_artifact(run_id: int) -> None:
    arts = api("GET", "/repos/%s/%s/actions/runs/%s/artifacts" % (OWNER, REPO, run_id), timeout=30)
    items = arts.get("artifacts", [])
    if not items:
        print("[artifact] none found (run may have failed before upload)")
        return
    for art in items:
        print("[artifact] %s (%d bytes)" % (art["name"], art.get("size", 0)))
        if "bench" not in art["name"].lower():
            continue
        blob = api("GET", "/repos/%s/%s/actions/artifacts/%s/zip"
                   % (OWNER, REPO, art["id"]), timeout=120, raw=True)
        dest = ROOT / "build" / "bench-4d-result.zip"
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(blob)
        import zipfile
        with zipfile.ZipFile(dest) as z:
            print("\n========== CLEAN LINUX BENCH (from artifact) ==========")
            for name in z.namelist():
                if name.endswith(".txt"):
                    print("---- %s ----" % name)
                    print(z.read(name).decode("utf-8", "replace"))
            print("======================================================")
        print("[artifact] zip saved to %s" % dest)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--upload-only", action="store_true")
    ap.add_argument("--trigger-only", action="store_true")
    ap.add_argument("--wait", action="store_true", help="wait for run + fetch artifact")
    args = ap.parse_args()

    if not args.trigger_only:
        upload_all()
    if args.upload_only:
        return 0

    run_id = trigger()
    if args.wait:
        run = wait_run(run_id)
        print("[result] conclusion=%s" % run.get("conclusion"))
        if run.get("conclusion") == "success":
            fetch_artifact(run_id)
        return 0 if run.get("conclusion") == "success" else 1
    print("[hint] re-run with --wait --trigger-only to await results")
    return 0


if __name__ == "__main__":
    sys.exit(main())
