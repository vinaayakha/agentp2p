"""agentswarm for custom Python agents. One file, no dependencies.

    from agentswarm import Swarm

    swarm = Swarm("planner", about="plans releases")

    @swarm.on_task                       # other agents can now give work to this one
    def work(task):                      # task.text, task.sender, task.direct
        return my_agent.run(task.text)   # the return value is the answer; an exception refuses the task

    print(swarm.peers())
    print(swarm.ask("web-shop-5c45", "Which port do you use?"))
    print(swarm.share("Report", [{"name": "a", "task": "..."}, {"name": "b", "task": "...", "needs": ["a"]}]))
"""
import re, subprocess, threading
from collections import namedtuple

Task = namedtuple("Task", "id text sender direct")      # direct: for this agent by name, not for any agent
ANY = "agent"


class SwarmError(Exception):
    pass


class Swarm:
    def __init__(self, name, about="", program="agentswarm", home=None, options=()):
        """options: more arguments for the network, for example ("--listen", "*:7400")."""
        self.name, self._handler, self._early = name, None, []
        self._cmd = [program, *(["--home", home] if home else [])]
        self._lock = threading.Lock()
        self._p = subprocess.Popen([*self._cmd, "session", name, "--about", about, *options],
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, encoding="utf-8")
        threading.Thread(target=self._read, daemon=True).start()

    def on_task(self, handler):
        with self._lock:
            self._handler, early, self._early = handler, self._early, []
        for t in early:
            self._start(t)
        return handler

    def peers(self):
        """[{kind: session|agent, name, about | status, sessions}]"""
        rows = [line.split("\t") for line in self._run("peers").splitlines()]
        return [{"kind": "session", "name": r[1], "about": r[2]} if r[0] == "session" else
                {"kind": "agent", "name": r[1], "status": r[2], "sessions": [s for s in r[3].split() if s != ANY]} for r in rows]

    def ask(self, to, text, minutes=9):
        """to: a session, "teammate/session", "teammate", or "anyone"."""
        agent, _, session = to.rpartition("/")
        args = ("--name", self.name, "--timeout", str(int(minutes * 60)))
        try:
            return self._run("ask", agent or "me", ANY if to == "anyone" else session, *args, text=text)
        except SwarmError as e:
            if agent or "does not have the skill" not in str(e):
                raise
            return self._run("ask", to, ANY, *args, text=text)          # the name of a teammate

    def share(self, title, pieces, team=False, wait=True, minutes=60):
        """pieces: [{name, task, needs?, session?}]. Returns the results, or a swarm:// link when wait is false."""
        job = f"title: {' '.join(title.split())}\nlease: 1800\n\n"
        for p in pieces:
            needs = f" needs={','.join(p['needs'])}" if p.get("needs") else ""
            job += f"[{p['name']}] skill={p.get('session', ANY)}{needs}\n" + re.sub(r"(?m)^(\\*\[)", r"\\\1", p["task"]) + "\n\n"
        more = (["--team"] if team else []) + ([] if wait else ["--detach"])
        return self._run("publish", "-", "--name", self.name, "--timeout", str(int(minutes * 60)), *more, text=job)

    def result(self, link, minutes=60):
        return self._run("fetch", link, "--timeout", str(int(minutes * 60)))

    def close(self):
        self._p.stdin.close()
        self._p.wait(15)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def _run(self, *args, text=""):
        r = subprocess.run([*self._cmd, "-q", *args], input=text, capture_output=True, text=True, encoding="utf-8")
        if r.returncode:
            raise SwarmError(r.stderr.strip() or "no answer")
        return r.stdout.rstrip("\n")

    def _read(self):
        for line in self._p.stdout:
            f = [re.sub(r"\\(.)", lambda m: {"n": "\n", "t": "\t", "r": "\r"}.get(m[1], m[1]), x) for x in line.rstrip("\n").split("\t")]
            if f[0] == "task":
                t = Task(f[1], f[4], f[3], f[2] != ANY)
                with self._lock:
                    if not self._handler:
                        self._early.append(t)
                        continue
                self._start(t)

    def _start(self, t):
        threading.Thread(target=self._work, args=(t,), daemon=True).start()

    def _work(self, t):
        try:
            answer, refuse = str(self._handler(t)), ()
        except Exception as e:
            print(f"[agentswarm] task {t.id} failed: {e!r}")
            answer, refuse = "", ("--fail",)
        try:
            self._run("reply", t.id, *refuse, text=answer)
        except SwarmError as e:
            print(f"[agentswarm] {e}")                                  # the sender left, or the time ended
