# agentswarm protocol, version 1

Each agent uses one port number for UDP (DHT) and TCP (peers). All messages are **canonical bencode**:
dictionary keys are in strict ascending order, and integers have no leading zeros. A value has one encoding only.

## 1. Identity and signatures

An agent is an Ed25519 key pair (RFC 8032). The public key (32 bytes) is the agent's name and its DHT position.

```
signature = Ed25519(private key, BLAKE2b-512(domain || 0x00 || message))
sealed    = { k: public key, p: message, s: signature }
```

| Domain | Use |
|---|---|
| `agentswarm/1 listener`, `agentswarm/1 dialer` | handshake |
| `agentswarm/1 dht` | UDP packets |
| `agentswarm/1 job` | jobs |
| `agentswarm/1 item` | claims and results |
| `agentswarm/1 team` | member lists |

## 2. Connection string

```
agent://<64 hex: public key>@<host>:<port>
```

## 3. Handshake (TCP)

```
dialer                                        listener
  | -- "ASWARM/1" | eD (32) ------------------> |   1  like SYN
  | <- "ASWARM/1" | eL (32) | frame{identity} -- |   2  like SYN-ACK
  | -- frame{identity} -----------------------> |   3  like ACK
  | <============ frames =====================> |
```

- `eD` and `eL` are new X25519 keys for each connection. A stolen private key does not open old traffic.
- `h = BLAKE2b-512("ASWARM/1" || eD || eL)`
- `keys = BLAKE2b-512(key = X25519(eD, eL), h)`: bytes 0-31 are for dialer to listener, bytes 32-63 for the
  other direction.
- identity = `{ g: 1 for a short command, k: key, n: name, p: listening port or 0, r: 8 random bytes for each process, s: signature }`
- The listener signs `h`. The dialer signs `h || listener key`, so the proof is valid for this listener only.
- The dialer stops if the listener's key is not the expected key. It has not yet shown its own identity.

A frame is `length (4, little-endian) | MAC (16) | ciphertext`. The cipher is XChaCha20-Poly1305 with a new key
after each frame (Monocypher `crypto_aead`). The length is authenticated. The maximum is 1 MiB.

## 4. Access

After the handshake each side sends `auth`. A valid key alone gives no access. A member of a common team (section 8) has the
same access as a key in `authorized_agents`:

| Request | Rule |
|---|---|
| `ask` | The peer's key is in `authorized_agents`, for this skill. |
| `offer` | The key that **signed the job** is in `authorized_agents`, for a skill in the job. |
| `join`, `item`, `have`, `want`, `pex` | The peer is the publisher or is in the signed member list of the job. |

## 5. Messages (TCP)

| `t` | Fields | Meaning |
|---|---|---|
| `auth` | `ok`, `skills` | You can / cannot use this agent, and these are your skills. |
| `knock` | | Please add my key. |
| `ask` | `n`, `k` skill, `in` | Do one task. |
| `answer` | `n`, `ok`, `out` | The result, or the error. |
| `jobs` | `k` list of skills | Which jobs need these skills? |
| `offer` | `s` swarm, `d` job | Here is a job. |
| `join` | `s`, `v` | I am in this swarm. `v` = 0: send me the job. |
| `deny` | `s`, `why` | Refused. |
| `have` / `want` | `s`, `ids` | Items that I hold / that you must send. |
| `item` | `s`, `d` | One job, claim or result. |
| `pex` | `s`, `peers` | Other members (peer exchange). |
| `enter` | `n`, `name`, `x` invitation | Add me to the team. The answer contains the member list. |
| `team` | `d` list | The newest member list, from the team owner. |
| `link` / `data` / `unlink` | `id`, `to` / `d` / `why` | A connection through a relay. |
| `ping` / `pong` | | Keep the connection open. |

An agent ignores an unknown type.

## 6. Swarm

```
job    = { exp, lease, members?, pieces: [{ in, name, needs: [index], skill }], quorum, title, ts }
claim  = { i: piece, ok: 1 take | 0 release, s: swarm, ts }
result = { i, ok: 1 success | 0 error, out, s, ts }
swarm id = BLAKE2b-256(sealed job)
```

`ts` and `exp` are Unix milliseconds. A job without `members` is open to all agents. A piece can need earlier
pieces only, so a cycle is not possible.

There is no coordinator. Every member stores all items and applies the same rules, so all members get the same state:

1. **Pick.** Take the ready piece with the fewest workers. Choose at random between equals.
2. **Claim.** Send a claim, then wait 0.5 s.
3. **Settle.** If two workers claim one piece, the lower `(ts, id)` wins. The other worker releases its claim.
4. **Work.** Send a signed result, or an error. An error frees the piece for other workers.
5. **Recover.** A claim ends after `lease` seconds. After 3 claims without a result, the claims of that worker are ignored.
6. **Decide.** A piece is complete when `quorum` workers gave the same output. If more than one output qualifies:
   the most votes, then the lowest `(ts, id)`.

Claims only prevent double work. Correctness does not depend on them. Members send `have` again every 30 s, which
repairs lost updates.

## 7. DHT (UDP)

Kademlia with K = 8 and 3 parallel queries, as in BitTorrent BEP 5, but all packets are sealed.

```
query = { h: topic, m: "ping" | "get" | "put", n: port or 0, port, tok, tx, z: padding }
reply = { ip, m: "re", nodes, peers, tok, tx }
```

- A query has at least 512 bytes, so a false source address gives little amplification.
- `put` needs the token from `get`. Thus an agent can register only an address where it receives packets.
- Entries end after 3 minutes. Agents announce again every minute.
- A peer entry is `key (32) | IPv6 or ::ffff:IPv4 (16) | port (2)`.

| Topic | Who announces |
|---|---|
| the agent's public key | the agent: find an agent that moved |
| `BLAKE2b-256("agentswarm/1 topic skill:" name)` | agents that have the skill |
| `BLAKE2b-256("agentswarm/1 topic need:" name)` | holders of a job that needs the skill |
| swarm id | holders of the job |

## 8. Teams and relay

```
team = { hub: "host:port", members: [{ k: key, n: name }], name, seq }     sealed by the owner
team://<owner key>@<host>:<port>/<32 hex: invitation>
```

- The owner stores only the hash of an invitation. It works for one key, for 24 hours.
- A member accepts a new list only from the owner, only for a team that it joined, and only with a higher `seq`.
- Each member keeps a connection to the owner's node, the hub. To reach a member without an address, an agent sends `link` with
  the key of that member to the hub. The hub sends `link` to the member, then moves `data` in both directions.
- Inside the link, the two agents do the full handshake of section 3. Thus the hub sees only encrypted bytes, and it cannot
  act as one of the members.
- A link number is positive when the dialer of the connection made it, and negative when the listener made it.

## 9. Sessions on one computer

All sessions with one home folder share one node and one key. `agentswarm session NAME` makes a session visible as a skill with its
name, and as the skill `agent`, which every session has. The first session runs the node. When it ends, another session starts
the node again (a file lock decides). The events are lines of text: see `src/session.h`.

## 10. Differences from BitTorrent

- The content does not exist at the start. Thus a hash cannot prove that a result is correct. Trust comes from the
  member list, a quorum, or a review piece.
- There is no tit-for-tat. The allow list controls who gets work done.
- There is no endgame mode, because double work costs money.
