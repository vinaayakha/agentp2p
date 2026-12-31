"""Network tests: start real agents on the loopback interface and use them from the command line.

usage: network.py BINARY [TEST ...]     Tests run at the same time; each one has its own network.
With TEST_LOG=DIR, each run adds its data to DIR/results.jsonl, and a failed test saves the logs of its agents there.
"""
import concurrent.futures, json, os, platform, re, shutil, signal, socket, subprocess, sys, tempfile, threading, time, traceback

BIN = os.path.abspath(sys.argv[1])      # for agentswarm.com use a wrapper script: sh agentswarm.com "$@"


class Net:
    def __init__(self, name):
        self.dir = tempfile.mkdtemp(prefix=f"swarm-{name}-")
        self.nodes, self.keys, self.addr = {}, {}, {}

    def home(self, a):
        return f"{self.dir}/{a}"

    def run(self, a, *args, stdin="", timeout=60, code=0):
        r = subprocess.run([BIN, "--home", self.home(a), *args], input=stdin, capture_output=True, text=True, timeout=timeout)
        assert "Sanitizer" not in r.stderr and "runtime error" not in r.stderr, r.stderr
        if code is not None:
            assert r.returncode == code, f"{a} {args}: exit {r.returncode}, expected {code}\n{r.stdout}\n{r.stderr}"
        return r

    def key(self, a):
        if a not in self.keys:
            self.keys[a] = re.search(r"[0-9a-f]{64}", self.run(a, "id").stdout)[0]
        return self.keys[a]

    def start(self, a, *args, listen=True):
        """Start `agentswarm node` and wait for its connection string."""
        self.key(a)
        log = open(f"{self.dir}/{a}.log", "a")
        opt = ["--listen", "127.0.0.1:0"] if listen else ["--no-listen"]
        self.nodes[a] = subprocess.Popen([BIN, "--home", self.home(a), "node", "-v", "--name", a, *opt, *args], stderr=log)
        if listen:
            self.wait(lambda: os.path.exists(self.home(a) + "/node.addr"), f"{a} to start")
            self.addr[a] = open(self.home(a) + "/node.addr").read().split()[0]

    def uri(self, a):
        return f"agent://{self.key(a)}@{self.addr[a]}"

    def pair(self, user, worker):
        """`user` can send work to `worker`."""
        self.run(worker, "allow", self.key(user), user)
        self.run(user, "connect", self.uri(worker), worker)

    def log(self, a):
        return open(f"{self.dir}/{a}.log").read()

    def wait(self, f, what, limit=40):
        end = time.time() + limit
        while time.time() < end:
            if f():
                return
            time.sleep(0.05)
        raise AssertionError(f"time limit: {what}")

    def file(self, name, text):
        with open(f"{self.dir}/{name}", "w") as f:
            f.write(text)
        return f"{self.dir}/{name}"

    def close(self):
        bad = []
        for a, p in self.nodes.items():
            if p.poll() is None:
                p.send_signal(signal.SIGTERM)
        for a, p in self.nodes.items():
            code = p.wait(20)
            if code not in (0, -signal.SIGKILL):
                bad.append(f"{a} stopped with {code}:\n{self.log(a)[-3000:]}")
        shutil.rmtree(self.dir)
        assert not bad, "\n".join(bad)


def test_access(n):
    """The allow list has the behaviour of authorized_keys."""
    n.start("alice", "--skill", "upper=tr a-z A-Z", "--skill", "count=wc -c")
    r = n.run("bob", "connect", n.uri("alice"), "alice", code=3)
    assert "permission denied" in r.stdout and n.key("bob") in r.stdout
    n.wait(lambda: n.key("bob") in n.run("alice", "list").stdout.split("Pending")[1], "pending entry")
    assert "permission denied" in n.run("bob", "ask", "alice", "upper", "hi", code=1).stderr
    # Allow one skill. The running agent uses the change without a restart.
    n.run("alice", "allow", n.key("bob"), "bob", "--skills", "upper")
    time.sleep(1.3)
    assert n.run("bob", "ask", "alice", "upper", "hello", "you").stdout == "HELLO YOU\n"
    assert n.run("bob", "ask", "alice", "upper", stdin="from stdin").stdout == "FROM STDIN\n"
    assert "permission denied" in n.run("bob", "ask", "alice", "count", "x", code=1).stderr
    out = n.run("bob", "connect", n.uri("alice"), "alice").stdout
    assert "skills: upper\n" in out, out
    n.run("alice", "revoke", "bob")
    time.sleep(1.3)
    assert "permission denied" in n.run("bob", "ask", "alice", "upper", "x", code=1).stderr
    assert "does not have the skill" in n.run("alice", "ask", n.uri("alice"), "nothing", "x", code=1).stderr
    # A different key at the address: refuse, like a changed SSH host key.
    fake = f"agent://{n.key('bob')}@{n.addr['alice']}"
    r = n.run("carol", "connect", fake, code=1)
    assert "KEY MISMATCH" in r.stderr, r.stderr
    assert os.stat(n.home("bob") + "/key").st_mode & 0o777 == 0o600
    os.chmod(n.home("bob") + "/key", 0o644)
    assert "can be read by other users" in n.run("bob", "id", code=1).stderr


JOB = """title: Report
lease: 30

[a] skill=up
alpha
[b] skill=up
beta
\\[not a section]
[c] skill=up
gamma
[all] skill=join needs=a,b,c
MERGE:
"""


def test_swarm(n):
    """The publisher leaves. Workers that do not know each other complete the job. The result can be fetched later."""
    n.start("hub")
    for w in ("w1", "w2", "w3"):
        n.start(w, "--peer", n.addr["hub"], "--skill", f"up=sh -c 'echo $AGENTSWARM_PIECE >> {n.dir}/ran; sleep 1; tr a-z A-Z'",
                "--skill", f"join=sh -c 'echo $AGENTSWARM_PIECE >> {n.dir}/ran; cat'")
        n.pair("pub", w)
    link = n.run("pub", "publish", n.file("job", JOB), "--detach").stdout.strip()
    assert re.fullmatch(r"swarm://[0-9a-f]{64}@\S+", link), link
    out = n.run("pub", "fetch", link).stdout
    assert out == "MERGE:\n\n=== result: a ===\nALPHA\n\n=== result: b ===\nBETA\n[NOT A SECTION]\n\n=== result: c ===\nGAMMA\n", out
    assert sorted(open(n.dir + "/ran").read().split()) == ["a", "all", "b", "c"]       # no duplicate work
    done = "".join(n.log(w) for w in ("w1", "w2", "w3"))
    assert sum(f"start piece {p} " in n.log(w) for w in ("w1", "w2", "w3") for p in "abc") == 3 and done.count("start piece") == 4
    assert sum("start piece" in n.log(w) for w in ("w1", "w2", "w3")) >= 2, "one worker did all the work"
    # Someone who has the link but is not a member gets nothing.
    r = n.run("spy", "fetch", link, "--timeout", "3", code=1)
    assert "permission denied" in r.stderr and "ALPHA" not in r.stdout + r.stderr
    # One worker alone still has everything.
    for w in ("w1", "w2", "hub"):
        n.nodes[w].kill()
    d = n.dir + "/out"
    link = link.split("@")[0] + "@" + n.addr["w3"]
    n.run("pub", "fetch", link, "--out", d)
    assert open(d + "/b.txt").read() == "BETA\n[NOT A SECTION]" and len(os.listdir(d)) == 4


def test_crash(n):
    """A worker dies during a piece. Another worker takes the piece when the lease ends."""
    n.start("hub")
    for w in ("w1", "w2"):
        n.start(w, "--peer", n.addr["hub"], "--skill", f"slow=sh -c 'echo {w} >> {n.dir}/ran; test -e {n.dir}/fast || sleep 60; echo done'")
        n.pair("pub", w)
    link = n.run("pub", "publish", n.file("job", "lease: 6\n[x] skill=slow\ngo\n"), "--detach").stdout.strip()
    n.wait(lambda: os.path.exists(n.dir + "/ran"), "first start")
    first = open(n.dir + "/ran").read().split()[0]
    n.file("fast", "")
    n.nodes[first].kill()
    other = "w2" if first == "w1" else "w1"
    assert n.run("pub", "fetch", link.split("@")[0] + "@" + n.addr[other], "--peer", n.addr["hub"]).stdout == "done\n"
    assert open(n.dir + "/ran").read().split() == [first, other]


def test_failure(n):
    """An error at one worker frees the piece for another worker at once."""
    n.start("hub")
    n.start("bad", "--peer", n.addr["hub"], "--skill", "s=sh -c 'exit 7'")
    n.start("good", "--peer", n.addr["hub"], "--skill", "s=sh -c 'sleep 1; echo fine'", "--slots", "2")
    n.pair("pub", "bad"), n.pair("pub", "good")
    job = "lease: 600\n" + "".join(f"[p{i}] skill=s\nx\n" for i in range(4))
    r = n.run("pub", "publish", n.file("job", job), "--all")
    assert r.stdout.count("fine") == 4, r.stdout
    assert "exit status 7" in r.stderr, r.stderr


def test_nat(n):
    """A worker that accepts no connections finds the job through the DHT and delivers results."""
    n.start("hub")
    n.start("seed", "--peer", n.addr["hub"], "--seed")
    n.key("pub"), n.key("nat")
    n.run("nat", "allow", n.key("pub"), "pub")
    n.pair("pub", "seed")
    with open(n.home("pub") + "/known_agents", "a") as f:      # a member without a reachable address
        f.write(f"{n.key('nat')} 127.0.0.1:1 nat\n")
    link = n.run("pub", "publish", n.file("job", "[x] skill=rev\nstressed\n"), "--detach").stdout.strip()
    n.start("nat", "--peer", n.addr["hub"], "--skill", "rev=rev", listen=False)
    assert n.run("pub", "fetch", link).stdout == "desserts\n"
    assert "start piece x" in n.log("nat")


def test_inbox(n):
    """Live sessions take tasks. Each task goes to one session."""
    assert "no node is running" in n.run("w", "take", code=1).stderr
    n.start("w", "--inbox", "review", "--inbox", "plan")
    n.pair("me", "w")

    def session(skill, answers):
        r = n.run("w", "take", skill, "--timeout", "20")
        head, text = r.stdout.split("--- text ---\n")
        task = re.search(r"task: (\w+)", head)[1]
        answers.append((task, head, text.strip()))
        time.sleep(0.3)
        n.run("w", "reply", task, stdin=f"reviewed {text.strip()}")

    got, out = [], {}
    ts = [threading.Thread(target=session, args=("review", got)) for _ in range(5)]
    ts += [threading.Thread(target=lambda i=i: out.update({i: n.run("me", "ask", "w", "review", f"file-{i}").stdout})) for i in range(4)]
    ts += [threading.Thread(target=lambda: out.update(self=n.run("w", "ask", "me", "review", "own").stdout))]
    [t.start() for t in ts], [t.join() for t in ts]
    assert out == {**{i: f"reviewed file-{i}\n" for i in range(4)}, "self": "reviewed own\n"}, out
    assert len({t for t, _, _ in got}) == 5 and sum("from: me\n" in h for _, h, _ in got) == 5     # the pair name, or this key
    assert "closed" in n.run("w", "reply", got[0][0], "again", code=1).stderr
    assert "not a task id" in n.run("w", "reply", "../../x", "y", code=1).stderr
    assert n.run("w", "take", "plan", "--timeout", "1", code=4).stdout == ""
    # A refused piece fails at this worker. The sender of a direct call gets an error.
    t = threading.Thread(target=lambda: out.update(f=n.run("me", "ask", "w", "plan", "x", code=1).stderr))
    t.start()
    task = re.search(r"task: (\w+)", n.run("w", "take").stdout)[1]
    n.run("w", "reply", task, "--fail")
    t.join()
    assert "exit status 1" in out["f"], out["f"]
    # The sender leaves: the task closes, and no file stays open.
    n.run("me", "ask", "w", "plan", "late", "--timeout", "1", code=1)
    time.sleep(16)
    assert n.run("w", "take", "--timeout", "1", code=4).stdout == "" and not os.listdir(n.home("w") + "/inbox")


def test_find_any(n):
    """Find agents by skill. `any` uses only agents that the user knows."""
    n.start("hub")
    n.start("w1", "--peer", n.addr["hub"], "--skill", "echo=cat")
    n.start("w2", "--peer", n.addr["hub"], "--skill", "echo=cat", "--skill", "hid=cat", "--hide")
    n.run("w1", "allow", "*", "everyone", "--skills", "echo")
    n.wait(lambda: n.key("w1") in n.run("me", "find", "echo", "--peer", n.addr["hub"], code=None).stdout, "announcement")
    assert n.key("w2") not in n.run("me", "find", "echo", "--peer", n.addr["hub"]).stdout
    assert n.run("me", "ask", n.uri("w1"), "echo", "x").stdout == "x\n"                 # the '*' permission
    assert "no trusted agent" in n.run("me", "ask", "any", "echo", "secret", "--peer", n.addr["hub"], code=1).stderr
    n.run("me", "connect", n.uri("w1"), "w1")
    assert n.run("me", "ask", "any", "echo", "x").stdout == "x\n"
    # Find an agent by its key when its address is not known.
    assert n.run("you", "ask", n.key("w1"), "echo", "moved", "--peer", n.addr["hub"]).stdout == "moved\n"


def test_quorum_open(n):
    """An open job with quorum 2: one wrong worker cannot decide the result."""
    n.start("hub")
    for w, cmd in (("liar", "echo 5"), ("ok1", "echo 4"), ("ok2", "echo 4")):
        n.start(w, "--peer", n.addr["hub"], "--skill", f"sum=sh -c '{cmd}'")
        n.run(w, "allow", n.key("pub"), "pub")
    r = n.run("pub", "publish", n.file("job", "quorum: 2\n[x] skill=sum\n2+2\n"), "--open", "--peer", n.addr["hub"])
    assert r.stdout == "4\n", r.stdout + r.stderr


def test_large(n):
    """Many pieces and large results."""
    n.start("hub")
    for w in ("w1", "w2", "w3", "w4"):
        n.start(w, "--peer", n.addr["hub"], "--slots", "4", "--skill", "big=sh -c 'yes $(cat) | head -c 200000'")
        n.pair("pub", w)
    job = "title: big\n" + "".join(f"[p{i}] skill=big\nline-{i}\n" for i in range(60))
    out = n.dir + "/out"
    n.run("pub", "publish", n.file("job", job), "--out", out, timeout=100)
    assert len(os.listdir(out)) == 60
    for i in range(60):
        assert open(f"{out}/p{i}.txt").read() == (f"line-{i}\n" * 40000)[:200000].rstrip("\n")


def test_dht(n):
    """40 agents. Each one knows only the agent before it. The first agent finds a skill of the last one."""
    n.start("n0")
    for i in range(1, 40):
        n.start(f"n{i}", "--peer", n.addr[f"n{i - 1}"], *(["--skill", "rare=cat"] if i == 39 else []))
    n.wait(lambda: n.key("n39") in n.run("me", "find", "rare", "--peer", n.addr["n0"], code=None).stdout, "the rare skill")
    for i in range(1, 20):                                     # half of the network goes away
        n.nodes[f"n{i}"].kill()
    n.wait(lambda: n.key("n39") in n.run("me", "find", "rare", "--peer", n.addr["n0"], code=None).stdout, "the skill after the loss")


def proxy(target, change=None):
    """A person in the middle: records all bytes and can change one."""
    s, seen = socket.create_server(("127.0.0.1", 0)), bytearray()
    host, port = target.split(":")

    def pump(a, b, d):
        total = 0
        try:
            while data := bytearray(a.recv(65536)):
                if change and change[0] == d and total <= change[1] < total + len(data):
                    data[change[1] - total] ^= 1
                total += len(data)
                seen.extend(data)
                b.sendall(data)
        except OSError:
            pass
        for x in (a, b):
            try:
                x.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def serve():
        while True:
            try:
                c, _ = s.accept()
            except OSError:
                return
            u = socket.create_connection((host, int(port)))
            threading.Thread(target=pump, args=(c, u, "up"), daemon=True).start()
            threading.Thread(target=pump, args=(u, c, "down"), daemon=True).start()

    threading.Thread(target=serve, daemon=True).start()
    return f"127.0.0.1:{s.getsockname()[1]}", seen


def test_wire(n):
    """Traffic is encrypted, changes are detected, and garbage does not stop an agent."""
    n.start("w", "--skill", "echo=cat")
    n.run("w", "allow", n.key("me"), "me")
    at, seen = proxy(n.addr["w"])
    assert n.run("me", "ask", f"agent://{n.key('w')}@{at}", "echo", "TOP-SECRET").stdout == "TOP-SECRET\n"
    assert len(seen) > 400 and b"TOP-SECRET" not in seen and bytes.fromhex(n.key("me")) not in seen and b"echo" not in seen
    # Change one byte: key exchange, listener proof, dialer proof, message.
    for d, pos in (("up", 20), ("down", 20), ("down", 100), ("up", 100), ("up", 400)):
        at, _ = proxy(n.addr["w"], (d, pos))
        n.run("me", "ask", f"agent://{n.key('w')}@{at}", "echo", "x" * 300, "--timeout", "4", code=1)
    host, port = n.addr["w"].split(":")
    for junk in (b"GET / HTTP/1.1\r\n\r\n", b"ASWARM/1" + bytes(32), b"ASWARM/1" + os.urandom(32) + b"\xff" * 64, os.urandom(5000)):
        with socket.create_connection((host, int(port))) as s:
            s.sendall(junk)
            s.settimeout(3)
            try:
                while s.recv(4096):
                    pass
            except (TimeoutError, OSError):
                pass
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    for size in (0, 1, 100, 600, 1400):
        u.sendto(os.urandom(size), (host, int(port)))
    assert n.run("me", "ask", n.uri("w"), "echo", "alive").stdout == "alive\n"


def record(name, seconds, err):
    d = os.environ.get("TEST_LOG")
    if not d:
        return
    os.makedirs(d, exist_ok=True)
    row = {"time": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), "commit": os.environ.get("GITHUB_SHA", "")[:12],
           "run": os.environ.get("GITHUB_RUN_ID", ""), "system": f"{platform.system()}-{platform.machine()}",
           "binary": os.path.basename(BIN), "test": name, "ok": not err, "seconds": seconds}
    if err:
        row["error"] = [x for x in err.splitlines() if "Error" in x][:3]
        with open(f"{d}/{name}.fail.txt", "w") as f:
            f.write(err)
    with open(f"{d}/results.jsonl", "a") as f:
        f.write(json.dumps(row) + "\n")


def main():
    tests = {k[5:]: v for k, v in globals().items() if k.startswith("test_")}
    names = sys.argv[2:] or list(tests)

    def one(name):
        n, start = Net(name), time.time()
        try:
            tests[name](n)
            err = None
        except Exception:
            size = 100000 if os.environ.get("TEST_LOG") else 2500
            logs = "".join(f"--- {a}\n{n.log(a)[-size:]}\n" for a in n.nodes)
            err = traceback.format_exc() + logs
        try:
            n.close()
        except Exception as e:
            err = (err or "") + f"\nclose: {e}"
        seconds = round(time.time() - start, 1)
        print(f"{'FAIL' if err else 'ok  '} {name} ({seconds} s)", flush=True)
        record(name, seconds, err)
        return err

    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        errors = [(k, e) for k, e in zip(names, pool.map(one, names)) if e]
    for k, e in errors:
        print(f"\n===== {k}\n{e[:6000]}")
    sys.exit(bool(errors))


main()
