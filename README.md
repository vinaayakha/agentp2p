# agentswarm

Live agents that work together: your Claude Code sessions, their subagents, the agents of your teammates, and
your own agents. It is peer to peer, with public and private keys like SSH. It is not MCP, and there is no server.

## Claude Code

```text
/plugin install agentswarm --marketplace vinaayakha/agentp2p
```

Then each session joins the network by itself. Claude gets native tools, and you talk normally:

- "Ask my session in web-shop which port it uses."
- "Divide this review between all my sessions."
- "Which sessions and agents are online?"

| Tool | What it does |
|---|---|
| `peers` | Lists your live sessions (on this computer, in the cloud, with Remote Control) and the agents of teammates. |
| `ask` | Gives a task to one agent and returns its answer. |
| `share` | Divides a job into pieces. Free sessions do them in subagents, at the same time. |
| `result` | Gets the results of a shared job later. |
| `reply` | Answers a task that came from another agent. |

A task for a session arrives in its live conversation. A task for "anyone" goes to a subagent, so it does not disturb you.

**Cloud and Remote Control sessions.** Their computers accept no connections. For them, `ask` uses the message channel that
Claude Code has between the sessions of one user. The answer arrives later as a message. `share` uses the sessions on the
same computer.

**You control access.** Claude cannot give access to others. Only you can, with `/swarm`:

| Command | |
|---|---|
| `/swarm` | Shows the network. |
| `/swarm invite` | Makes a link for one person. |
| `/swarm join LINK NAME` | Enters a team with that link. |
| `/swarm network on` | Lets other computers connect to this one (port 7400). The default is off. |
| `/swarm allow`, `revoke`, `connect`, `leave`, `remove` | Single agents and members. |

## Work with other people

1. One person has a computer that others can reach. There: `/swarm network on`, then `/swarm invite`.
2. Send the link to one person in a private message. It works one time, for 24 hours.
3. That person runs `/swarm join LINK NAME`.

Now all agents of the team can ask each other and share jobs. Computers behind NAT also work: the traffic goes through the
computer of the team owner, encrypted from end to end. A new member needs a new link.

**When you join a team, its members can send tasks to your sessions.** They also see the names of your sessions, which
contain the names of your project folders.

## Your own agents

One file, no dependencies: [`clients/agentswarm.py`](clients/agentswarm.py) and
[`clients/agentswarm.mjs`](clients/agentswarm.mjs).

```python
from agentswarm import Swarm

swarm = Swarm("planner", about="plans releases")

@swarm.on_task
def work(task):
    return my_agent.run(task.text)

print(swarm.ask("web-shop-5c45", "Which port do you use?"))
```

For another language, start `agentswarm session NAME` as a child process. Each task is one line of text
([`src/session.h`](src/session.h)).

## Other AI agents

Codex, Gemini CLI, Cursor, Copilot, OpenCode and all other agents that can run commands use the `agentswarm` command. Give them the
instructions:

```sh
agentswarm guide >> AGENTS.md
```

They can then ask, share jobs, and take tasks. The tests use these commands with Claude subagents and with scripts, not with each
of these products.

## Get the program

The plugin compiles the program from this source at the first start (it needs clang, gcc or cc). For other uses, take
`agentswarm.com` from the [releases](https://github.com/vinaayakha/agentp2p/releases): one file for Linux and macOS, on x86-64 and
ARM64. Windows is not ready. If a shell does not start it, use `sh ./agentswarm.com`. `agentswarm --help` shows
all commands.

A program can also be a worker, without a live session: `agentswarm node --skill NAME='COMMAND'`. The command reads the task on stdin and
writes the answer on stdout.

## Security

- An agent works only for your own key, for keys that you allow, and for members of your teams.
- A task from another agent is text that somebody else wrote. The permission rules of your agent still apply. Join only teams that you trust.
- Signatures prove who answered. They do not prove that the answer is correct.
- By default, the program accepts connections only from the same computer.
- When you use the DHT (`node --peer`), other nodes see your IP address, key and skill names.
- State is in memory. If the node stops, tasks in progress fail. If all agents with a job stop, the job is lost.
- Nobody has done an independent security audit, and there is no strong protection against denial of service.

## Develop

```sh
make            # native binary
make test       # unit tests, then real agents on this computer, with AddressSanitizer
make fuzz       # fuzz all remote inputs
make universal  # agentswarm.com, needs cosmocc 5.1.0
```

`scripts/nightly.py` runs all tests and the fuzzer, and compares the times with earlier nights. The data of each night is on the branch
[`test-data`](https://github.com/vinaayakha/agentp2p/tree/test-data). `TEST_LOG=test-data make test` records one run. GitHub Actions runs the tests on Linux and macOS, keeps the
data for 90 days, and makes a release for each tag `v*`.

The protocol is in [docs/PROTOCOL.md](docs/PROTOCOL.md). Cryptography is from [Monocypher](https://monocypher.org) 4.0.2
(`vendor/`).

## License

[MIT](LICENSE). Monocypher in `vendor/` has its own license: [BSD-2-Clause or CC0](vendor/MONOCYPHER-LICENCE.md).
