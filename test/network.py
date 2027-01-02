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
        start = time.time()
        r = subprocess.run([BIN, "--home", self.home(a), *args], input=stdin, capture_output=True, text=True, timeout=timeout)
        if time.time() - start > 8 and os.environ.get("SLOW"):
            print(f"slow: {time.time() - start:.1f} s {a} {str(args)[:150]}\n{r.stderr[-1500:]}", flush=True)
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

    def uri_of(self, home):
        return f"agent://{self.key(home)}@" + open(self.home(home) + "/node.addr").read().split()[0]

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
    assert len({t for t, _, _ in got}) == 5 and sum("from: me/" in h for _, h, _ in got) == 4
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


def test_sandbox(n):
    """An agent in a sandbox gets a clear error in time, and does not hang."""
    n.start("w", "--inbox", "review")
    n.pair("me", "w")
    out = {}
    t = threading.Thread(target=lambda: out.update(r=n.run("me", "ask", "w", "review", "x", "--timeout", "12", code=None)))
    t.start()
    inbox = n.home("w") + "/inbox"
    n.wait(lambda: os.path.isdir(inbox) and any(f.endswith(".task") for f in os.listdir(inbox)), "the task")
    task = next(f for f in os.listdir(inbox) if f.endswith(".task"))
    os.mkdir(f"{inbox}/{task[:-5]}.busy")                                    # nobody can take the task, not even root
    start = time.time()
    n.run("w", "take", "review", "--timeout", "1", code=4, timeout=10)
    assert time.time() - start < 5
    os.rmdir(f"{inbox}/{task[:-5]}.busy")
    if os.geteuid():                                                         # root can write everywhere
        os.chmod(n.home("w"), 0o500)
        err = n.run("w", "take", "review", "--timeout", "1", code=1, timeout=10).stderr
        os.chmod(n.home("w"), 0o700)
        assert "cannot write to" in err and "sandbox" in err, err
    n.run("w", "reply", re.search(r"task: (\w+)", n.run("w", "take", "review").stdout)[1], "fine")
    t.join()
    assert out["r"].stdout == "fine\n", out


class Session:
    """A live agent host: reads the lines of `agentswarm session` and answers the tasks."""

    def __init__(self, n, home, name, work, listen=True):
        self.name, self.lines, self.n, self.home = name, [], n, home
        n.key(home)
        self.p = subprocess.Popen([BIN, "--home", n.home(home), "session", name, "--about", f"about {name}",
                                   *(["--listen", "127.0.0.1:0"] if listen else ["--no-listen"])],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        threading.Thread(target=self.read, args=(work,), daemon=True).start()

    def read(self, work):
        for line in self.p.stdout:
            f = [re.sub(r"\\(.)", lambda m: {"n": "\n", "t": "\t", "r": "\r"}.get(m[1], m[1]), x) for x in line.rstrip("\n").split("\t")]
            self.lines.append(f)
            if f[0] == "task":
                out = work(self.name, f[2], f[3], f[4])
                if out is not None:
                    self.n.run(self.home, "reply", f[1], stdin=out)

    def stop(self):
        self.p.stdin.close()
        self.p.wait(15)


def test_session(n):
    """Live sessions of one user find each other, share jobs, and keep the network when one of them ends."""
    def work(me, skill, sender, text):
        time.sleep(0.4)
        return f"{me} did {skill} for {sender}: {text}"

    a, b, c = (Session(n, "pc", x, work) for x in ("web-1a", "api-2b", "doc-3c"))
    n.wait(lambda: n.run("pc", "peers").stdout.count("session\t") == 3, "three sessions")
    assert "session\tapi-2b\tabout api-2b\n" in n.run("pc", "peers").stdout
    ask = lambda to, text, **k: n.run("pc", "ask", "me", to, text, "--name", "web-1a", **k).stdout
    assert ask("api-2b", "tab\there\nline 2 \\n") == "api-2b did api-2b for web-1a: tab\there\nline 2 \\n\n"
    # A job for all sessions: more than one of them works.
    job = "".join(f"[p{i}] skill=agent\ntext {i}\n" for i in range(8)) + "[end] skill=doc-3c needs=p0,p1,p2,p3,p4,p5,p6,p7\nmerge\n"
    out = n.run("pc", "publish", n.file("job", job), "--all").stdout
    workers = set(re.findall(r"(\S+) did agent", out))
    assert len(workers) >= 2 and "doc-3c did doc-3c" in out and all(f"text {i}" in out for i in range(8)), out
    # The session that runs the node ends. Another one takes over.
    first = next(s for s in (a, b, c) if subprocess.run(["pgrep", "-P", str(s.p.pid)], capture_output=True).stdout)
    first.p.kill()
    time.sleep(0.3)                                                          # the old node stops
    others = [s for s in (a, b, c) if s is not first]
    assert ask(others[0].name, "again").startswith(others[0].name + " did")
    assert "does not have the skill" in n.run("pc", "ask", "me", "nobody", "x", code=1).stderr
    # A session on another computer needs permission, then it is the same.
    n.run("pc", "allow", n.key("remote"), "laptop")
    uri = n.run("pc", "id").stdout.strip()
    assert others[1].name in n.run("remote", "connect", uri, "desk").stdout
    assert re.search(r" did agent for laptop/agent-\w+: hi\n$", n.run("remote", "ask", "desk", "agent", "hi").stdout)
    assert re.search(r"agent\tdesk\tonline\t.*" + others[1].name, n.run("remote", "peers").stdout)
    for s in others:
        s.stop()
    n.wait(lambda: "session\t" not in n.run("pc", "peers").stdout or time.sleep(1), "all sessions to end")
    assert not subprocess.run(["pgrep", "-f", n.home("pc")], capture_output=True).stdout, "a process stays"


def test_team(n):
    """One invitation link for each person. Members without a reachable port work together through the relay."""
    def work(me, skill, sender, text):
        return f"{me} for {sender}: {text}"

    hub = Session(n, "hub", "desk-1", work)
    n.wait(lambda: "desk-1" in n.run("hub", "peers").stdout, "the hub")
    invite = lambda: n.run("hub", "team", "invite", "crew").stdout.strip()
    first = invite()
    n.run("ann", "team", "join", first, "--name", "ann")
    assert "not valid, or it was used" in n.run("eve", "team", "join", first, "--name", "eve", code=1).stderr
    n.run("ben", "team", "join", invite(), "--name", "ann")                # the same name: the owner makes it unique
    assert "ann-2\tme" in n.run("ben", "team", "list").stdout
    ann, ben = (Session(n, h, s, work, listen=False) for h, s in (("ann", "laptop-a"), ("ben", "cloud-b")))
    peers = lambda who: n.run(who, "peers", code=None).stdout
    n.wait(lambda: re.search(r"agent\tann-2\tonline\t.*cloud-b", peers("ann")), "ann sees ben")
    assert re.search(r"agent\towner\tonline\t.*desk-1", peers("ann")) and "agent\tann\tonline" in peers("ben")
    ask = lambda who, to, s, text, **k: n.run(who, "ask", to, s, "--name", "x-9", stdin=text, **k)
    assert ask("ann", "ann-2", "cloud-b", "through the relay").stdout == "cloud-b for ann/x-9: through the relay\n"
    assert ask("ann", "owner", "desk-1", "to the hub").stdout == "desk-1 for ann/x-9: to the hub\n"
    assert ask("hub", "ann", "laptop-a", "from the hub").stdout == "laptop-a for owner/x-9: from the hub\n"
    big = "z" * 150000                                                       # more than one message on the link
    assert big in ask("ben", "ann", "laptop-a", big).stdout
    # A job: the text goes to the team, and members far apart deliver pieces.
    job = "".join(f"[p{i}] skill=agent\ntext {i}\n" for i in range(9)) + "[x] skill=laptop-a needs=p0\nend\n"
    out = n.run("ben", "publish", n.file("job", job), "--team", "--all").stdout
    assert len(set(re.findall(r"^(\S+) for ann-2", out, re.M))) >= 2 and "laptop-a for ann-2: end" in out, out
    # The publisher leaves, and another member gets the result.
    link = n.run("ben", "publish", n.file("job", "[y] skill=laptop-a\nlater\n"), "--team", "--detach").stdout.strip()
    assert n.run("hub", "fetch", link).stdout == "laptop-a for ann-2: later\n"
    # The owner removes a member. The change reaches all members at once.
    n.run("hub", "team", "remove", "crew", "ann-2")
    n.wait(lambda: "crew" not in n.run("ben", "team", "list").stdout, "ben to be removed")
    n.wait(lambda: "ann-2" not in n.run("ann", "team", "list").stdout, "ann to get the new list")
    assert "unknown agent" in ask("ann", "ann-2", "cloud-b", "x", code=1).stderr
    r = n.run("ben", "ask", n.uri_of("hub"), "desk-1", "x", code=1)
    assert "permission denied" in r.stderr, r.stderr
    for s in (ann, ben, hub):
        s.stop()


def test_clients(n):
    """Custom agents in Python and JavaScript, and an agent that has only a shell, work together."""
    here = os.path.dirname(os.path.abspath(__file__))
    sys.path.insert(0, here + "/../clients")
    from agentswarm import Swarm, SwarmError

    n.key("pc")
    local = ("--listen", "127.0.0.1:0")
    js = n.file("agent.mjs", f"""
        import {{ Swarm }} from {json.dumps("file://" + here + "/../clients/agentswarm.mjs")}
        const s = new Swarm('js-agent', {{ program: {json.dumps(BIN)}, home: {json.dumps(n.home("pc"))}, options: {json.dumps(local)} }})
        s.onTask(async t => {{
          if (t.text === 'refuse') throw new Error('no')
          if (t.text === 'relay') return 'js got: ' + (await s.ask('py-agent', 'from js\\n[x]\\ttab'))
          return `js(${{t.isDirect}}): ${{t.text}}`
        }})
        process.stdin.resume().on('end', () => s.close())
    """)
    with Swarm("py-agent", about="python", program=BIN, home=n.home("pc"), options=local) as py:
        node = subprocess.Popen(["node", js], stdin=subprocess.PIPE, stderr=subprocess.DEVNULL)
        shell = subprocess.Popen([BIN, "--home", n.home("pc"), "live", "shell-agent", *local], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
        py.on_task(lambda t: f"py({t.direct}) for {t.sender}: {t.text}")
        n.wait(lambda: {p["name"] for p in py.peers()} == {"py-agent", "js-agent", "shell-agent"}, "three agents")
        assert py.ask("js-agent", "hello") == "js(true): hello"
        assert py.ask("js-agent", "relay") == "js got: py(True) for js-agent: from js\n[x]\ttab"
        try:
            raise AssertionError(py.ask("js-agent", "refuse"))
        except SwarmError as e:
            assert "exit status 1" in str(e)

        def shell_agent():
            task = re.search(r"task: (\w+)", n.run("pc", "take", "shell-agent").stdout)[1]
            n.run("pc", "reply", task, stdin="shell did it")

        t = threading.Thread(target=shell_agent)
        t.start()
        assert py.ask("shell-agent", "x") == "shell did it"
        t.join()
        out = py.share("Mixed job", [{"name": "a", "task": "[one]\n\\[two]"}, {"name": "b", "task": "end", "needs": ["a"], "session": "js-agent"}])
        assert out.startswith("js(true): end") and "[one]\n\\[two]" in out, out
        link = py.share("Later", [{"name": "a", "task": "z"}], wait=False)
        assert py.result(link).endswith(": z")
        shell.terminate(), node.stdin.close(), shell.wait(15), node.wait(15)
    assert "agentswarm take NAME" in n.run("pc", "guide").stdout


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
