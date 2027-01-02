"""Harness tests: the real programs Claude Code, Codex, Gemini CLI and OpenCode use agentswarm together.

usage: harness.py BINARY [NAME ...]     NAME: claude, codex, gemini, opencode. The default is all that are in PATH.

No account and no key is necessary. A fake model on the loopback interface speaks the API of each product. It reads
"RUN:<base64 command>" in the prompt, calls the shell tool of the harness with that command, and returns the output as
the answer. Thus the harness, its shell tool and its sandbox are real. Only the model is not.
"""
import base64, concurrent.futures, http.server, json, os, re, shutil, signal, subprocess, sys, tempfile, threading, time, traceback

BIN = os.path.abspath(sys.argv[1])
VERBOSE = os.environ.get("HARNESS_LOG")
LIMIT = 90


def run_word(command):
    return "RUN:" + base64.b64encode(command.encode()).decode()


# ---------------------------------------------------------------- the fake model

def strings(v):
    """All texts in a JSON value, in order."""
    if isinstance(v, str):
        yield v
    elif isinstance(v, dict):
        for x in v.values():
            yield from strings(x)
    elif isinstance(v, list):
        for x in v:
            yield from strings(x)


def decide(messages, output):
    """The text to say, or the command to run."""
    if output is not None:
        return "say", output
    words = re.findall(r"RUN:([A-Za-z0-9+/]+=*)", "\n".join(strings(messages)))
    return ("run", base64.b64decode(words[-1]).decode()) if words else ("say", "nothing to do")


class Model(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_):
        pass

    def send(self, body, kind="application/json"):
        data = body.encode()
        self.send_response(200)
        self.send_header("content-type", kind)
        self.send_header("content-length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def events(self, rows, named=True, end=""):
        self.send("".join((f"event: {r['type']}\n" if named else "") + f"data: {json.dumps(r)}\n\n" for r in rows) + end, "text/event-stream")

    def do_GET(self):
        self.send(json.dumps({"object": "list", "data": [], "models": []}))

    def do_POST(self):
        size = self.headers.get("content-length")
        q = json.loads(self.rfile.read(int(size)) or b"{}") if size else {}
        path = self.path.split("?")[0]
        if VERBOSE:
            with open(VERBOSE, "a") as f:
                f.write(json.dumps({"path": self.path, "body": q}) + "\n")
        if path.endswith("/messages"):
            self.anthropic(q)
        elif path.endswith("/responses"):
            self.codex(q)
        elif path.endswith("/chat/completions"):
            self.chat(q)
        elif "enerateContent" in path:
            self.gemini(q, "stream" in path)
        else:
            self.send("{}")

    def anthropic(self, q):
        out = [b for m in q["messages"] if isinstance(m["content"], list) for b in m["content"] if b["type"] == "tool_result"]
        has_tool = any(t.get("name") == "Bash" for t in q.get("tools", []))
        what, text = decide(q["messages"], "".join(strings(out[-1]["content"])) if out else None)
        if what == "run" and has_tool:
            block, delta = {"type": "tool_use", "id": f"toolu_{time.time_ns()}", "name": "Bash", "input": {}}, \
                {"type": "input_json_delta", "partial_json": json.dumps({"command": text, "description": "agentswarm"})}
        else:
            block, delta = {"type": "text", "text": ""}, {"type": "text_delta", "text": text}
        stop = "tool_use" if block["type"] == "tool_use" else "end_turn"
        message = {"id": f"msg_{time.time_ns()}", "type": "message", "role": "assistant", "model": q["model"], "content": [],
                   "stop_reason": None, "stop_sequence": None, "usage": {"input_tokens": 1, "output_tokens": 1}}
        if not q.get("stream"):
            full = {**block, "input": json.loads(delta["partial_json"])} if stop == "tool_use" else {"type": "text", "text": text}
            return self.send(json.dumps({**message, "content": [full], "stop_reason": stop}))
        self.events([{"type": "message_start", "message": message},
                     {"type": "content_block_start", "index": 0, "content_block": block},
                     {"type": "content_block_delta", "index": 0, "delta": delta},
                     {"type": "content_block_stop", "index": 0},
                     {"type": "message_delta", "delta": {"stop_reason": stop, "stop_sequence": None}, "usage": {"output_tokens": 1}},
                     {"type": "message_stop"}])

    def codex(self, q):
        out = [i for i in q["input"] if i.get("type") in ("function_call_output", "custom_tool_call_output")]
        text_out = "".join(strings(out[-1]["output"])) if out else None
        what, text = decide(q["input"], text_out)
        tools = {t.get("name"): t for t in q.get("tools", [])}
        if what == "run":
            name = next((t for t in ("exec_command", "shell_command", "shell") if t in tools), None)
            assert name, f"no shell tool in {list(tools)}"
            args = {"exec_command": {"cmd": text, "yield_time_ms": 30000}, "shell_command": {"command": text, "timeout_ms": 60000},
                    "shell": {"command": ["sh", "-c", text], "timeout_ms": 60000}}[name]
            item = {"type": "function_call", "id": f"fc_{time.time_ns()}", "call_id": f"call_{time.time_ns()}", "name": name, "arguments": json.dumps(args)}
        else:
            item = {"type": "message", "id": f"msg_{time.time_ns()}", "role": "assistant", "content": [{"type": "output_text", "text": text, "annotations": []}]}
        usage = {"input_tokens": 1, "input_tokens_details": None, "output_tokens": 1, "output_tokens_details": None, "total_tokens": 2}
        self.events([{"type": "response.created", "response": {"id": "r1"}},
                     {"type": "response.output_item.done", "output_index": 0, "item": item},
                     {"type": "response.completed", "response": {"id": "r1", "output": [item], "usage": usage}}])

    def chat(self, q):
        out = [m for m in q["messages"] if m["role"] == "tool"]
        has_tool = any(t["function"]["name"] == "bash" for t in q.get("tools", []))
        what, text = decide(q["messages"], "".join(strings(out[-1]["content"])) if out else None)
        if what == "run" and has_tool:
            call = {"index": 0, "id": f"call_{time.time_ns()}", "type": "function",
                    "function": {"name": "bash", "arguments": json.dumps({"command": text, "description": "agentswarm"})}}
            delta, stop = {"role": "assistant", "tool_calls": [call]}, "tool_calls"
        else:
            delta, stop = {"role": "assistant", "content": text}, "stop"
        base = {"id": "c1", "object": "chat.completion.chunk", "created": 1, "model": q["model"]}
        self.events([{**base, "choices": [{"index": 0, "delta": delta, "finish_reason": None}]},
                     {**base, "choices": [{"index": 0, "delta": {}, "finish_reason": stop}],
                      "usage": {"prompt_tokens": 1, "completion_tokens": 1, "total_tokens": 2}}], named=False, end="data: [DONE]\n\n")

    def gemini(self, q, is_stream):
        out = [p["functionResponse"] for c in q["contents"] for p in c.get("parts", []) if "functionResponse" in p]
        names = [f["name"] for t in q.get("tools", []) for f in t.get("functionDeclarations", [])]
        what, text = decide(q["contents"], "".join(strings(out[-1]["response"])) if out else None)
        if what == "run" and "run_shell_command" in names:
            part = {"functionCall": {"name": "run_shell_command", "args": {"command": text, "description": "agentswarm"}}}
        else:
            part = {"text": text}
        r = {"candidates": [{"content": {"role": "model", "parts": [part]}, "finishReason": "STOP", "index": 0}],
             "usageMetadata": {"promptTokenCount": 1, "candidatesTokenCount": 1, "totalTokenCount": 2}}
        self.events([r], named=False) if is_stream else self.send(json.dumps(r))


# ---------------------------------------------------------------- the harnesses

class Harness:
    """One user account with one harness. The prompt goes in on stdin and the answer comes out on stdout."""

    def __init__(self, name, dir, port):
        self.name, self.home = name, f"{dir}/{name}"
        self.work, self.swarm = f"{self.home}/project", f"{self.home}/.agentswarm"
        url = f"http://127.0.0.1:{port}"
        os.makedirs(self.work)
        # Nothing of the account or session that runs this test may reach the harness.
        self.env = {"HOME": self.home, "PATH": f"{dir}/bin:{os.environ['PATH']}", "NO_PROXY": "127.0.0.1,localhost", "TERM": "dumb", "CI": "1",
                    "LANG": "C.UTF-8"}
        if name == "claude":
            self.env.update(ANTHROPIC_BASE_URL=url, ANTHROPIC_API_KEY="none", CLAUDE_CODE_DISABLE_NONESSENTIAL_TRAFFIC="1", DISABLE_AUTOUPDATER="1")
            self.cmd = "claude -p --allowedTools Bash"
        elif name == "codex":
            self.write(".codex/config.toml", 'model = "fake"\nmodel_provider = "fake"\n' + CODEX_SANDBOX.format(home=self.home) +
                       f'\n[model_providers.fake]\nname = "fake"\nbase_url = "{url}/v1"\nwire_api = "responses"\n')
            self.cmd = "codex exec --skip-git-repo-check -"
        elif name == "gemini":
            self.env.update(GEMINI_API_KEY="none", GOOGLE_GEMINI_BASE_URL=url, GEMINI_CLI_TRUST_WORKSPACE="true")
            self.write(".gemini/settings.json", json.dumps({"security": {"auth": {"selectedType": "gemini-api-key"}},
                                                            "privacy": {"usageStatisticsEnabled": False}}))
            self.cmd = "gemini --yolo --model gemini-2.5-flash"
        else:
            self.write(".config/opencode/opencode.json", json.dumps({
                "model": "fake/fake", "small_model": "fake/fake", "autoupdate": False, "share": "disabled", "permission": "allow",
                "provider": {"fake": {"npm": "@ai-sdk/openai-compatible", "name": "fake", "options": {"baseURL": f"{url}/v1", "apiKey": "none"},
                                      "models": {"fake": {"name": "fake", "tool_call": True, "limit": {"context": 100000, "output": 10000}}}}}}))
            self.cmd = "opencode run"

    def write(self, path, text):
        path = f"{self.home}/{path}"
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write(text)

    def prompt(self, text, limit=LIMIT):
        """Give the prompt to the harness and return its answer."""
        r = subprocess.run(["sh", "-c", self.cmd], input=text, capture_output=True, text=True, timeout=limit, env=self.env, cwd=self.work)
        assert r.returncode == 0, f"{self.name}: exit {r.returncode}\n{r.stdout[-1500:]}\n{r.stderr[-3000:]}"
        return r.stdout

    def shell(self, *args, stdin="", code=0):
        """The user of this account runs agentswarm in a terminal."""
        r = subprocess.run([BIN, *args], input=stdin, capture_output=True, text=True, timeout=LIMIT, env=self.env, cwd=self.work)
        assert code is None or r.returncode == code, f"{self.name} {args}: exit {r.returncode}\n{r.stdout}\n{r.stderr}"
        return r.stdout


# The sandbox of Codex blocks the network and all files outside the project. These lines are in the README too.
CODEX_SANDBOX = """sandbox_mode = "workspace-write"

[sandbox_workspace_write]
network_access = true
writable_roots = ["{home}/.agentswarm"]
"""


class World:
    def __init__(self, names):
        # Not in /tmp: the sandbox of Codex permits writes there, which would hide a problem with ~/.agentswarm.
        base = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "build")
        os.makedirs(base, exist_ok=True)
        self.dir = tempfile.mkdtemp(prefix="harness-", dir=base)
        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Model)
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        os.makedirs(f"{self.dir}/bin")
        os.symlink(BIN, f"{self.dir}/bin/agentswarm")
        self.h = {n: Harness(n, self.dir, self.server.server_port) for n in names}
        self.children = []

    def start(self, h, *args):
        log = open(f"{self.dir}/{h.name}.log", "a")
        p = subprocess.Popen([BIN, *args], stdin=subprocess.DEVNULL, stdout=log, stderr=log, env=h.env, cwd=h.work, start_new_session=True)
        self.children.append(p)
        return p

    def logs(self):
        return "".join(f"--- {n}\n{open(f'{self.dir}/{n}.log').read()[-2500:]}\n" for n in self.h if os.path.exists(f"{self.dir}/{n}.log"))

    def close(self):
        for p in self.children:
            if p.poll() is None:
                p.send_signal(signal.SIGTERM)
        for p in self.children:
            try:
                p.wait(15)
            except subprocess.TimeoutExpired:
                os.killpg(p.pid, signal.SIGKILL)
        self.server.shutdown()
        shutil.rmtree(self.dir, ignore_errors=True)


def wait(f, what, limit=30):
    end = time.time() + limit
    while time.time() < end:
        if f():
            return
        time.sleep(0.1)
    raise AssertionError(f"time limit: {what}")


# ---------------------------------------------------------------- the tests

def team(w):
    """Each harness has its own key, and only the first one accepts connections. The others reach each other through the relay."""
    hs = list(w.h.values())
    hub = hs[0]
    for i, h in enumerate(hs):
        w.start(h, "node", "-v", "--name", h.name, "--skill", f"{h.name}={h.cmd}", *(["--listen", "127.0.0.1:0"] if i == 0 else ["--no-listen"]))
        if i == 0:
            wait(lambda: os.path.exists(f"{hub.swarm}/node.addr"), "the relay")
        else:
            link = hub.shell("team", "invite", "crew").strip()
            h.shell("team", "join", link, "--name", h.name)
    for h in hs[1:]:
        want = {"owner", *(x.name for x in hs[1:])} - {h.name}
        wait(lambda: want <= {r.split("\t")[1] for r in h.shell("peers", code=None).splitlines() if "\tonline\t" in r}, f"{h.name} to see {want}")
    return {h.name: "owner" if h is hub else h.name for h in hs}


def main():
    names = sys.argv[2:] or ["claude", "codex", "gemini", "opencode"]
    found = [n for n in names if shutil.which(n)]
    for n in names:
        if n not in found:
            print(f"skip {n} (not installed)")
    if sys.argv[2:] and found != names:
        sys.exit("a harness that you named is not installed")
    if not found:
        sys.exit(0)
    w, errors = World(found), []

    def check(name, f, *args):
        start = time.time()
        try:
            f(*args)
        except Exception:
            errors.append(f"===== {name}\n{traceback.format_exc()[-6000:]}")
        print(f"{'FAIL' if errors and errors[-1].startswith(f'===== {name}' + chr(10)) else 'ok  '} {name} ({time.time() - start:.1f} s)", flush=True)

    def sends(h):
        """The harness gives work: to a live session of the same user, and as a job."""
        session = f"echo-{h.name}"
        live = w.start(h, "live", session, "--listen", "127.0.0.1:0")
        wait(lambda: session in h.shell("peers", "--local"), "the session")

        def answer(n):
            for _ in range(n):
                task = re.search(r"task: (\w+)", h.shell("take", session, "--timeout", "60"))[1]
                h.shell("reply", task, stdin=f"{session} did it")

        t = threading.Thread(target=answer, args=(2,))
        t.start()
        out = h.prompt(run_word(f"agentswarm ask me {session} 'hello' 2>&1"))
        assert f"{session} did it" in out, out
        job = f"title: T\n[a] skill={session}\nwork\n"
        out = h.prompt(run_word(f"printf '{job}' | agentswarm publish - 2>&1"))
        assert f"{session} did it" in out, out
        t.join()
        live.terminate(), live.wait(15)

    def receives(h):
        """The harness is a live session: it takes a task and replies, as the guide says."""
        session = f"live-{h.name}"
        live = w.start(h, "live", session, "--listen", "127.0.0.1:0")
        wait(lambda: session in h.shell("peers", "--local"), "the session")
        got = {}
        t = threading.Thread(target=lambda: got.update(out=h.shell("ask", "me", session, "two words")))
        t.start()
        h.prompt(run_word(f"T=$(agentswarm take {session} --timeout 25 2>&1); echo \"$T\"; "
                          "I=$(echo \"$T\" | sed -n 's/^task: //p'); echo \"$T\" | tail -n 1 | tr a-z A-Z | agentswarm reply $I 2>&1"))
        t.join()
        assert got.get("out") == "TWO WORDS\n", got
        live.terminate(), live.wait(15)

    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        list(pool.map(lambda h: (check(f"{h.name}: gives work", sends, h), check(f"{h.name}: takes work", receives, h)), w.h.values()))

    def chain(names_, who):
        """Each harness delegates to the next one, and the last one answers. The prompt of each contains the command for the next."""
        command = "echo end-of-chain"
        for i in range(len(names_) - 1, 0, -1):
            command = f"agentswarm ask {who[names_[i]]} {names_[i]} '{run_word(command)}' 2>&1; echo via-{names_[i - 1]}"
        out = w.h[names_[0]].prompt(run_word(command))
        want = ["end-of-chain", *(f"via-{n}" for n in reversed(names_[:-1]))]
        assert re.findall(r"end-of-chain|via-\w+", out) == want, f"wanted {want}:\n{out}"

    who = {}
    if len(found) > 1:
        check("team through the relay", lambda: who.update(team(w)))
    if who:
        ring = lambda i: found[i:] + found[:i]
        # A worker does one task at a time, so the chains do not run at the same time.
        for i in range(len(found)):
            check("delegate " + " -> ".join(ring(i)), chain, ring(i), who)
    if errors:
        print("\n".join(errors), "\n", w.logs())
    w.close()
    sys.exit(bool(errors))


main()
