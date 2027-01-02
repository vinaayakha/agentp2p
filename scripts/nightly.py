#!/usr/bin/env python3
"""Run all tests, record the data, and show what is wrong.

    scripts/nightly.py             run the tests and print the summary
    scripts/nightly.py --push      also add the data to the branch `test-data` on GitHub

Exit status: 0 all tests pass, 1 a test failed, 2 the program does not build, 3 the data was not pushed.
The logs of failed tests are in build/nightly/.
"""
import glob, json, os, platform, shutil, statistics, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = f"{ROOT}/build/nightly"
BRANCH = "test-data"
FUZZ_SECONDS = 45


def sh(*cmd, **k):
    return subprocess.run(cmd, cwd=k.pop("cwd", ROOT), text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **k)


def main():
    shutil.rmtree(OUT, ignore_errors=True)
    os.makedirs(OUT)
    os.makedirs(f"{ROOT}/build/corpus", exist_ok=True)
    commit = sh("git", "rev-parse", "HEAD").stdout.strip()
    now = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    b = sh("make", "-j4", "build/unit", "build/agentswarm-asan", "build/fuzz")
    if b.returncode:
        print(b.stdout[-3000:])
        print("BUILD FAILED. If the sanitizer library is missing: apt-get install -y libclang-rt-18-dev")
        return 2

    # The parts do not depend on each other, so they run at the same time.
    env = {**os.environ, "TEST_LOG": OUT, "GITHUB_SHA": commit}
    parts = {
        "unit": ["./build/unit"],
        "network": [sys.executable, "test/network.py", "build/agentswarm-asan"],
        "fuzz": ["./build/fuzz", f"-max_total_time={FUZZ_SECONDS}", "-max_len=2048", f"-artifact_prefix={OUT}/", "build/corpus", "test/seeds"],
    }
    if any(shutil.which(x) for x in ("claude", "codex", "gemini", "opencode")):
        parts["harness"] = [sys.executable, "test/harness.py", "build/agentswarm-asan"]
    started = time.time()
    run = {k: subprocess.Popen(c, cwd=ROOT, env=env, stdout=open(f"{OUT}/{k}.log", "w"), stderr=subprocess.STDOUT) for k, c in parts.items()}
    took = {}
    while len(took) < len(run) and time.time() - started < 900:
        for k, p in run.items():
            if k not in took and p.poll() is not None:
                took[k] = round(time.time() - started, 1)
        time.sleep(0.2)
    for p in run.values():
        if p.poll() is None:
            p.kill()
            p.wait()

    path = f"{OUT}/results.jsonl"
    rows = [json.loads(x) for x in open(path)] if os.path.exists(path) else []
    for k in [k for k in parts if k != "network"]:
        rows.append({"test": k, "ok": run[k].returncode == 0, "seconds": took.get(k, 900)})
    if run["network"].returncode and all(r["ok"] for r in rows):
        rows.append({"test": "network", "ok": False, "seconds": took.get("network", 900)})
    for r in rows:
        r.update(time=now, commit=commit[:12], system=f"{platform.system()}-{platform.machine()}", kind="nightly")
        r.pop("run", None), r.pop("binary", None)

    status = 3 if "--push" in sys.argv and not publish(rows) else 0
    old = history()
    bad = [r for r in rows if not r["ok"]]
    print(f"{len(rows) - len(bad)} of {len(rows)} tests pass at {commit[:12]}")
    for r in sorted(rows, key=lambda r: r["ok"]):
        usual = [x["seconds"] for x in old if x["test"] == r["test"] and x["ok"] and x["time"] != now]
        slow = r["test"] != "fuzz" and len(usual) >= 3 and r["seconds"] > 5 + 2 * statistics.median(usual)
        mark = "FAIL" if not r["ok"] else "slow" if slow else "ok"
        print(f"  {mark:4} {r['test']} {r['seconds']} s" + (f" (usually {statistics.median(usual)} s)" if slow else ""))
    if bad:
        print("logs:", ", ".join(os.path.relpath(f, ROOT) for f in sorted(glob.glob(f"{OUT}/*")) if not f.endswith("results.jsonl")))
    return 1 if bad else status


def history():
    r = sh("git", "show", f"origin/{BRANCH}:results.jsonl")
    return [json.loads(x) for x in r.stdout.splitlines()] if r.returncode == 0 else []


def table(rows):
    """One line for each of the last 30 nights."""
    nights = {}
    for r in rows:
        nights.setdefault((r["time"], r["commit"]), []).append(r)
    text = "# Test data\n\n`results.jsonl` has one line for each test of each night.\n\n| night (UTC) | commit | pass | failed | seconds |\n|---|---|---|---|---|\n"
    for (t, c), rs in sorted(nights.items(), reverse=True)[:30]:
        bad = ", ".join(r["test"] for r in rs if not r["ok"]) or "-"
        text += f"| {t[:16].replace('T', ' ')} | {c[:7]} | {sum(r['ok'] for r in rs)} of {len(rs)} | {bad} | {sum(r['seconds'] for r in rs):.0f} |\n"
    return text


def publish(rows):
    """Add the rows to the branch. It has no common history with main and holds only data."""
    for attempt in range(3):
        sh("git", "fetch", "-q", "origin", f"+refs/heads/{BRANCH}:refs/remotes/origin/{BRANCH}")
        exists = sh("git", "rev-parse", "-q", "--verify", f"origin/{BRANCH}").returncode == 0
        tree = tempfile.mkdtemp(prefix="test-data-")
        try:
            sh("git", "worktree", "add", "-q", "--detach", "--force", tree, f"origin/{BRANCH}" if exists else "HEAD")
            if not exists:
                sh("git", "checkout", "-q", "--orphan", "test-data-new", cwd=tree)
                sh("git", "rm", "-rfq", ".", cwd=tree)
            with open(f"{tree}/results.jsonl", "a") as f:
                f.writelines(json.dumps(r) + "\n" for r in rows)
            with open(f"{tree}/README.md", "w") as f:
                f.write(table([json.loads(x) for x in open(f"{tree}/results.jsonl")]))
            sh("git", "add", "results.jsonl", "README.md", cwd=tree)
            sh("git", "commit", "-qm", f"Test data {rows[0]['time'][:10]}", cwd=tree)
            r = sh("git", "push", "-q", "origin", f"HEAD:refs/heads/{BRANCH}", cwd=tree)
        finally:
            sh("git", "worktree", "remove", "--force", tree)
            sh("git", "branch", "-qD", "test-data-new")
        if r.returncode == 0:
            sh("git", "fetch", "-q", "origin", f"+refs/heads/{BRANCH}:refs/remotes/origin/{BRANCH}")
            return True
        print(f"push of the data failed: {r.stdout.strip()[-300:]}")
        time.sleep(2 + 3 * attempt)
    return False


sys.exit(main())
