"""Short test of one binary on any system: access, a direct call, and a job with two agents.

usage: smoke.py COMMAND...      for example: smoke.py ./agentswarm.com   or   smoke.py sh ./agentswarm.com
It uses only Python, so that it also runs on Windows.
"""
import os, re, shutil, subprocess, sys, tempfile, time

if sys.argv[1] == "--skill":                                   # this file is also the agent
    text = sys.stdin.buffer.read()
    sys.stdout.buffer.write(text.upper() if sys.argv[2] == "upper" else b"joined: " + text)
    sys.exit()

CMD = [os.path.abspath(a) if os.path.exists(a) else a for a in sys.argv[1:]]
DIR = tempfile.mkdtemp(prefix="swarm-smoke-")


def run(home, *args, code=0):
    r = subprocess.run([*CMD, "--home", f"{DIR}/{home}", *args], stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=90)
    print(f"$ {home}: {' '.join(args)[:100]}\n{r.stdout}{r.stderr}", flush=True)
    # On Windows, Cosmopolitan puts the exit code in the second byte.
    got = r.returncode >> 8 if os.name == "nt" and r.returncode > 255 else r.returncode
    assert got == code, f"exit {got}, expected {code}"
    return r.stdout + r.stderr


def skill(name):
    return f"{name}='{sys.executable}' '{os.path.abspath(__file__)}' --skill {name}"


def main():
    log = open(f"{DIR}/worker.log", "w")
    key = re.search(r"[0-9a-f]{64}", run("user", "id"))[0]
    run("worker", "id")
    worker = subprocess.Popen([*CMD, "--home", f"{DIR}/worker", "node", "-v", "--listen", "127.0.0.1:0",
                               "--skill", skill("upper"), "--skill", skill("join")], stdin=subprocess.DEVNULL, stderr=log)
    try:
        end = time.time() + 30
        while not os.path.exists(f"{DIR}/worker/node.addr"):
            assert worker.poll() is None and time.time() < end, "the agent did not start"
            time.sleep(0.1)
        time.sleep(0.5)
        uri = run("worker", "id").split()[0]
        assert "permission denied" in run("user", "connect", uri, "bob", code=3)
        run("worker", "allow", key, "alice")
        assert "skills: upper join" in run("user", "connect", uri, "bob")
        assert run("user", "ask", "bob", "upper", "hello").strip() == "HELLO"
        with open(f"{DIR}/job", "w", newline="\n") as f:
            f.write("title: smoke\nlease: 60\n[a] skill=upper\none\n[b] skill=upper\ntwo\n[c] skill=join needs=a,b\nall\n")
        link = re.search(r"swarm://\S+", run("user", "publish", f"{DIR}/job", "--detach"))[0]
        out = run("user", "fetch", link, "--timeout", "60")
        assert "joined: all" in out and "ONE" in out and "TWO" in out
        assert "permission denied" in run("spy", "fetch", link, "--timeout", "3", code=1)
        assert worker.poll() is None, "the agent stopped"
        print("smoke test passed")
    except BaseException:
        print("--- worker log\n" + open(f"{DIR}/worker.log", errors="replace").read()[-6000:], flush=True)
        raise
    finally:
        worker.kill()
        worker.wait()
        log.close()
        shutil.rmtree(DIR, ignore_errors=True)


main()
