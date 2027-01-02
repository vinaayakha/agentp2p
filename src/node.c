#include "node.h"
#include "conn.h"
#include "inbox.h"
#include "proc.h"
#include "session.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAX_CONNS 256
#define MAX_SWARMS 256
#define MAX_SPOTS 128
#define MESH 10                 // connections for each swarm
#define TICK 50
#define SETTLE 500              // time for a claim to reach the other workers
#define ANNOUNCE 60000          // the DHT keeps an entry for 3 minutes
#define KEEPALIVE 10000
#define SILENCE 40000           // more than the KEEPALIVE of older versions, 25 s
#define SMALL 600               // small items are sent immediately, large ones on request
#define MAX_QUEUED_ASKS 16
#define MAX_RELAYS 1024
#define CHUNK 65536              // bytes of a link in one message

typedef struct { peer p; bool has_id; int64_t next; int fails; } spot;
typedef struct { key32 id; int64_t at; } asked;
typedef struct {
  swarm *s;
  bool chosen, mine, told_done; // chosen: the user joined it by name
  spot *spots;
  int nspots;
  asked *asks;
  int nasks;
  char refused[160];
  int64_t start, next_find, next_announce, next_offer, next_team;
  int announced;
} sw;

typedef struct { char *name; char **argv; bool live; } skill;   // argv NULL: the inbox. live: a session has it
typedef struct { key32 sid; int piece; int64_t settle; proc *p; } work;
typedef struct { uint64_t conn; int64_t number; char *skill, from[SENDER_LEN]; key32 who; buf input; proc *p; } serve;
typedef struct { addr a; key32 id; bool has_id; } boot;
typedef struct { uint64_t a, b; int64_t ida, idb; } relay;     // link ida on connection a = link idb on connection b

struct node {
  node_opts o;
  keyring *k;
  conn_env env;
  int family, tcp, udp;
  uint16_t port;
  dht *d;
  conn **c;
  int nc;
  sw **sws;
  int nsw;
  skill *skills;
  int nskills;
  work *works;
  int nworks;
  serve *serves;
  int nserves;
  call **calls;
  int ncalls;
  boot *boots;
  int nboots;
  relay *relays;
  int nrelays;
  int64_t links, next_hub, team_state;
  addr selves[8];
  int nselves;
  int64_t next_announce, next_hunt, next_reload, last_tick, calls_made;
  int announced;
};

static volatile sig_atomic_t stop;
static void on_signal(int s) { (void)s; stop = 1; }
bool node_stopped(const node *n) { (void)n; return stop; }

// --- setup ---
static int nonblock(int fd) {
  fcntl(fd, F_SETFD, FD_CLOEXEC);
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
  return fd;
}
static int new_socket(const node *n, int type) {
  int fd = socket(n->family, type, 0), off = 0;
  // Windows needs this also for outgoing connections to IPv4 addresses.
  if (fd >= 0 && n->family == AF_INET6) setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof off);
  return fd;
}
static int open_socket(node *n, int type, addr *a) {
  int fd = new_socket(n, type), on = 1;
  if (fd < 0) return -1;
  if (type == SOCK_STREAM) setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
  struct sockaddr_storage ss;
  socklen_t len = addr_to_sa(a, n->family, &ss);
  if (bind(fd, (void *)&ss, len) || (type == SOCK_STREAM && listen(fd, 64))) {
    int e = errno;
    close(fd);
    errno = e;
    return -1;
  }
  len = sizeof ss;
  addr real;
  if (!getsockname(fd, (void *)&ss, &len) && addr_from_sa(&real, (void *)&ss)) a->port = real.port;
  return nonblock(fd);
}
static void udp_send(void *ctx, const addr *to, slice p) {
  node *n = ctx;
  struct sockaddr_storage ss;
  socklen_t len = addr_to_sa(to, n->family, &ss);
  sendto(n->udp, p.p, p.n, 0, (void *)&ss, len);    // UDP: a lost packet is normal
}

static void on_ready(void *ctx, conn *c);
static void on_message(void *ctx, conn *c, slice m);

node *node_new(const node_opts *o) {
  node *n = xmalloc(sizeof *n);
  n->o = *o;
  n->k = o->keys;
  n->tcp = n->udp = -1;
  if (n->o.slots < 1) n->o.slots = 1;
  stop = 0;
  signal(SIGPIPE, SIG_IGN);
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
  int probe = socket(AF_INET6, SOCK_DGRAM, 0);      // dual stack when the system has IPv6
  n->family = probe >= 0 ? AF_INET6 : AF_INET;
  if (probe >= 0) close(probe);

  // TCP and UDP use the same port number.
  for (int i = 0; i < 20 && n->udp < 0; i++) {
    addr a = o->listen;
    if (!o->no_listen && (n->tcp = open_socket(n, SOCK_STREAM, &a)) < 0)
      die("cannot listen on %s: %s%s", addr_str(&a), strerror(errno), errno == EPERM || errno == EACCES ? SANDBOX_HINT : "");
    n->udp = open_socket(n, SOCK_DGRAM, &a);
    n->port = o->no_listen ? 0 : a.port;
    if (n->udp >= 0) break;
    if (o->listen.port) die("cannot use UDP port %u: %s", o->listen.port, strerror(errno));
    if (n->tcp >= 0) close(n->tcp);
  }
  if (n->udp < 0) die("cannot open a UDP socket: %s%s", strerror(errno), errno == EPERM || errno == EACCES ? SANDBOX_HINT : "");
  n->d = dht_new(&n->k->me, n->port, o->guest, udp_send, n);
  n->env = (conn_env){.me = &n->k->me, .name = o->name, .port = n->port, .guest = o->guest, .ctx = n, .ready = on_ready, .message = on_message};
  rnd(n->env.run, 8);
  return n;
}

uint16_t node_port(const node *n) { return n->port; }
int node_contacts(const node *n) { return dht_size(n->d); }

void node_skill(node *n, const char *name, const char *command) {
  *PUSH(n->skills, n->nskills) = (skill){xstrdup(name), command ? split_command(command) : NULL, false};
}
static const skill *find_skill(const node *n, const char *name) {
  for (int i = 0; i < n->nskills; i++)
    if (!strcmp(n->skills[i].name, name)) return &n->skills[i];
  return NULL;
}
// Give each live session on this computer a skill with its name, and the skill ANY_SESSION for all.
static void sync_sessions(node *n) {
  char **names;
  int count = sessions_live(n->k->dir, &names);
  if (count) *PUSH(names, count) = xstrdup(ANY_SESSION);
  for (int i = 0; i < n->nskills;) {
    bool keep = !n->skills[i].live;
    for (int k = 0; k < count && !keep; k++) keep = !strcmp(names[k], n->skills[i].name);
    if (keep) { i++; continue; }
    info("session skill %s ended", n->skills[i].name);
    free(n->skills[i].name);
    n->skills[i] = n->skills[--n->nskills];
  }
  for (int k = 0; k < count; k++) {
    if (!find_skill(n, names[k])) {
      node_skill(n, names[k], NULL);
      n->skills[n->nskills - 1].live = true;
      n->next_announce = n->next_hunt = 0;
      info("session skill %s started", names[k]);
    }
    free(names[k]);
  }
  free(names);
}

void node_peer(node *n, const addr *a, const key32 *id) {
  boot b = {.a = *a, .has_id = id != NULL};
  if (id) b.id = *id;
  *PUSH(n->boots, n->nboots) = b;
  dht_bootstrap(n->d, a);
}

// Agents that the user chose to send work to (known_agents).
static bool trusted(const node *n, const key32 *who) {
  for (int i = 0; i < n->nboots; i++)
    if (n->boots[i].has_id && key_eq(&n->boots[i].id, who)) return true;
  return keys_teammate(n->k, who, NULL) != NULL;
}

// Read the file again before a refusal: a new `allow` applies at once, as with SSH.
static bool allowed(node *n, const key32 *who, const char *name) {
  if (keys_allowed(n->k, who, name)) return true;
  keys_reload(n->k);
  return keys_allowed(n->k, who, name);
}

void node_address(node *n, addr *out) {
  addr a;
  char t[300];
  *out = (addr){0};
  if (n->o.advertise) {
    snprintf(t, sizeof t, strchr(n->o.advertise, ':') ? "[%s]:%u" : "%s:%u", n->o.advertise, n->port);
    if (addr_parse(t, out)) return;
  }
  if (dht_public_ip(n->d, &a) && !addr_is_loopback(&a)) { *out = a; out->port = n->port; return; }
  addr far, fixed = n->o.listen;
  fixed.port = n->port;
  if (addr_usable(&fixed, NULL)) { *out = fixed; return; }
  // Ask the system which source address it uses for the internet. This sends no packet.
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_storage ss;
  socklen_t len;
  if (addr_parse("192.0.2.1:9", &far)) {
    len = addr_to_sa(&far, AF_INET, &ss);
    if (fd >= 0 && !connect(fd, (void *)&ss, len) && (len = sizeof ss, !getsockname(fd, (void *)&ss, &len)))
      addr_from_sa(out, (void *)&ss);
  }
  if (fd >= 0) close(fd);
  if (!out->port) addr_parse("127.0.0.1:1", out);
  out->port = n->port;
}

// --- messages: bencoded dictionaries; "t" is the type; keys are in ascending order ---
static buf open_msg(void) {
  buf b = {0};
  buf_c(&b, 'd');
  return b;
}
static void send_msg(conn *c, buf *m) {
  buf_c(m, 'e');
  conn_send(c, m);
}
static void send_plain(conn *c, const char *type) {
  buf m = open_msg();
  put_kz(&m, "t", type);
  send_msg(c, &m);
}
static void send_deny(conn *c, const key32 *sid, const char *why) {
  buf m = open_msg();
  if (sid) put_ks(&m, "s", sid->b, 32);
  put_kz(&m, "t", "deny");
  put_kz(&m, "why", why);
  send_msg(c, &m);
}
static void send_raw(conn *c, const char *type, const key32 *sid, slice raw) {
  buf m = open_msg();
  put_ks(&m, "d", raw.p, raw.n);
  put_ks(&m, "s", sid->b, 32);
  put_kz(&m, "t", type);
  send_msg(c, &m);
}
static void send_ids(conn *c, const char *type, const key32 *sid, const buf *ids) {
  buf m = open_msg();
  put_ks(&m, "ids", ids->p, ids->n);
  put_ks(&m, "s", sid->b, 32);
  put_kz(&m, "t", type);
  send_msg(c, &m);
}

// Text from another agent goes to our terminal: remove control codes.
static const char *clean(slice s) {
  static char t[256];
  size_t n = s.n < sizeof t - 1 ? s.n : sizeof t - 1;
  for (size_t i = 0; i < n; i++) t[i] = (char)(s.p[i] < 32 || s.p[i] == 127 ? ' ' : s.p[i]);
  t[n] = 0;
  return t;
}

// --- connections ---
static conn *by_serial(const node *n, uint64_t serial) {
  for (int i = 0; i < n->nc; i++)
    if (n->c[i]->serial == serial && !n->c[i]->dead) return n->c[i];
  return NULL;
}
static bool is_own_address(const node *n, const addr *a) {
  for (int i = 0; i < n->nselves; i++)
    if (addr_eq(&n->selves[i], a)) return true;
  return n->port == a->port && addr_is_loopback(a);
}

// Return a connection to this address (and to this key, when given). Messages can be queued at
// once: they are sent only after the handshake proves the key.
static conn *dial(node *n, const addr *a, const key32 *id) {
  bool self = id && key_eq(id, &n->k->me.pk);
  for (int i = 0; i < n->nc; i++) {
    conn *c = n->c[i];
    if (c->dead) continue;
    bool same_key = id && !self && !c->guest && key_eq(&c->peer, id) && (c->st == READY || c->pinned);
    bool same_addr = c->dialer && addr_eq(&c->a, a) && (!id || ((c->st == READY || c->pinned) && key_eq(&c->peer, id)));
    if (same_key || same_addr) return c;
  }
  if (n->nc >= MAX_CONNS || is_own_address(n, a) || !addr_usable(a, NULL)) return NULL;
  int fd = new_socket(n, SOCK_STREAM), on = 1;
  if (fd < 0) return NULL;
  nonblock(fd);
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
  struct sockaddr_storage ss;
  socklen_t len = addr_to_sa(a, n->family, &ss);
  if (connect(fd, (void *)&ss, len) && errno != EINPROGRESS) { close(fd); return NULL; }
  conn *c = conn_new(fd, true, a, id);
  *PUSH(n->c, n->nc) = c;
  debug("dial %s", addr_str(a));
  return c;
}

// Reach a teammate without an address: through the node of the team owner.
static conn *reach(node *n, const key32 *id) {
  const team *t;
  addr hub;
  if (key_eq(id, &n->k->me.pk)) return NULL;
  for (int i = 0; i < n->nc; i++) {
    conn *c = n->c[i];
    if (!c->dead && !c->guest && key_eq(&c->peer, id) && (c->st == READY || c->pinned)) return c;
  }
  if (!keys_teammate(n->k, id, &t)) return NULL;
  conn *h = NULL;
  if (key_eq(&t->owner, &n->k->me.pk)) {            // we are the owner: our own node has the connections
    for (int i = 0; i < n->nboots && !h && n->o.guest; i++)
      if (n->boots[i].has_id && key_eq(&n->boots[i].id, &n->k->me.pk)) h = dial(n, &n->boots[i].a, &n->boots[i].id);
  } else if (addr_parse(t->hub, &hub)) {
    h = dial(n, &hub, &t->owner);
  }
  if (!h || key_eq(&t->owner, id)) return h;
  if (n->nc >= MAX_CONNS) return NULL;
  int64_t link = h->dialer ? ++n->links : -++n->links;      // the sign tells which side made the number
  buf m = open_msg();
  put_ki(&m, "id", link);
  put_kz(&m, "t", "link");
  put_ks(&m, "to", id->b, 32);
  send_msg(h, &m);
  conn *c = conn_link(h->serial, link, true, id);
  *PUSH(n->c, n->nc) = c;
  return c;
}
static void send_unlink(conn *c, int64_t link, const char *why) {
  buf m = open_msg();
  put_ki(&m, "id", link);
  put_kz(&m, "t", "unlink");
  put_kz(&m, "why", why);
  send_msg(c, &m);
}
static void send_data(conn *c, int64_t link, slice bytes) {
  buf m = open_msg();
  put_ks(&m, "d", bytes.p, bytes.n);
  put_ki(&m, "id", link);
  put_kz(&m, "t", "data");
  send_msg(c, &m);
}
// Move the bytes of a link into messages on the connection to the relay.
static void carry(node *n, conn *c) {
  conn *h = by_serial(n, c->via);
  if (!h) { c->dead = "the relay closed"; return; }
  while (c->out_at < c->out.n && h->out.n - h->out_at < 2 * MAX_FRAME && h->queue.n < 2 * MAX_FRAME) {
    size_t k = c->out.n - c->out_at < CHUNK ? c->out.n - c->out_at : CHUNK;
    send_data(h, c->link, sl(c->out.p + c->out_at, k));
    c->out_at += k;
  }
  if (c->out_at == c->out.n) c->out.n = c->out_at = 0;
}

static membership *member_of(conn *c, const key32 *sid, bool create) {
  for (int i = 0; i < c->nm; i++)
    if (key_eq(&c->m[i].sid, sid)) return &c->m[i];
  if (!create || c->nm >= MAX_SWARMS) return NULL;
  membership *m = PUSH(c->m, c->nm);
  *m = (membership){.sid = *sid};
  return m;
}
static void member_drop(conn *c, const key32 *sid) {
  for (int i = 0; i < c->nm; i++)
    if (key_eq(&c->m[i].sid, sid)) { c->m[i] = c->m[--c->nm]; return; }
}

// --- swarms ---
static sw *find_sw(const node *n, const key32 *id) {
  for (int i = 0; i < n->nsw; i++)
    if (key_eq(&n->sws[i]->s->id, id)) return n->sws[i];
  return NULL;
}
static sw *add_sw(node *n, swarm *s) {
  sw *x = xmalloc(sizeof *x);
  x->s = s;
  x->start = mono_ms() + 1000;                      // first learn what other workers do
  *PUSH(n->sws, n->nsw) = x;
  return x;
}
static void drop_sw(node *n, int i) {
  sw *x = n->sws[i];
  for (int k = 0; k < n->nc; k++) member_drop(n->c[k], &x->s->id);
  for (int k = 0; k < n->nworks;)
    if (key_eq(&n->works[k].sid, &x->s->id)) {
      if (n->works[k].p) proc_free(n->works[k].p);
      n->works[k] = n->works[--n->nworks];
    } else k++;
  swarm_free(x->s);
  free(x->spots);
  free(x->asks);
  free(x);
  n->sws[i] = n->sws[--n->nsw];
}
static void add_spot(sw *x, const addr *a, const key32 *id) {
  for (int i = 0; i < x->nspots; i++)
    if (addr_eq(&x->spots[i].p.a, a)) {
      if (id) x->spots[i].p.id = *id, x->spots[i].has_id = true;
      return;
    }
  if (x->nspots == MAX_SPOTS) x->spots[rnd_u32(MAX_SPOTS)] = x->spots[--x->nspots];
  spot s = {.p.a = *a, .has_id = id != NULL};
  if (id) s.p.id = *id;
  *PUSH(x->spots, x->nspots) = s;
}

static void send_join(conn *c, const sw *x) {
  membership *m = member_of(c, &x->s->id, true);
  if (!m) return;
  m->sent = true;
  buf b = open_msg();
  put_ks(&b, "s", x->s->id.b, 32);
  put_kz(&b, "t", "join");
  put_ki(&b, "v", x->s->have_job);                  // 0: send me the job
  send_msg(c, &b);
}
static void send_have(conn *c, const sw *x) {
  buf ids = {0};
  for (int i = 0; i < x->s->nitems; i++) buf_add(&ids, x->s->items[i]->id.b, 32);
  send_ids(c, "have", &x->s->id, &ids);
  buf_free(&ids);
}
// Tell a member which other members we are connected to (BitTorrent: peer exchange).
static void send_pex(node *n, conn *c, const sw *x) {
  buf list = {0};
  for (int i = 0; i < n->nc && list.n < 32 * PEER_WIRE; i++) {
    conn *o = n->c[i];
    membership *m = member_of(o, &x->s->id, false);
    if (o == c || o->dead || o->st != READY || !o->port || !m || !m->got) continue;
    peer p = {.id = o->peer, .a = o->a};
    p.a.port = o->port;
    if (addr_usable(&p.a, &c->a)) put_peer(&list, &p);
  }
  if (list.n) {
    buf b = open_msg();
    put_ks(&b, "peers", list.p, list.n);
    put_ks(&b, "s", x->s->id.b, 32);
    put_kz(&b, "t", "pex");
    send_msg(c, &b);
  }
  buf_free(&list);
}
// Offer a job. Job text goes to members only, so wait until the key is proven.
static void offer(conn *c, const sw *x) {
  membership *m = member_of(c, &x->s->id, true);
  int64_t now = mono_ms();
  if (!m || m->got || (m->offered && now - m->offered < 30000)) return;
  if (c->st != READY) { m->offer = true; return; }
  m->offer = false;
  if (!swarm_member(x->s, &c->peer)) return;
  m->offered = now;
  send_raw(c, "offer", &x->s->id, bsl(&x->s->raw));
}

static void spread(node *n, const sw *x, const item *it, const conn *except) {
  buf id = {0};
  buf_add(&id, it->id.b, 32);
  for (int i = 0; i < n->nc; i++) {
    conn *c = n->c[i];
    membership *m = member_of(c, &x->s->id, false);
    if (c == except || c->dead || !m || !m->got) continue;
    if (it->raw.n < SMALL) send_raw(c, "item", &x->s->id, bsl(&it->raw));
    else send_ids(c, "have", &x->s->id, &id);
  }
  buf_free(&id);
}

static void log_item(node *n, sw *x, const item *it) {
  const piece *q = &x->s->pieces[it->piece];
  if (!it->is_result) return;
  if (!it->ok) info("piece %s failed at %s: %s", q->name, keys_name(n->k, &it->by), clean(it->out));
  else info("piece %s: result from %s (%d of %d complete)", q->name, keys_name(n->k, &it->by), x->s->ndone, x->s->npieces);
  if (swarm_done(x->s) && !x->told_done) {
    x->told_done = true;
    info("swarm %s is complete", key_short(&x->s->id));
  }
}
static void add_own(node *n, sw *x, buf *raw) {
  const item *it;
  if (swarm_add(x->s, bsl(raw), wall_ms(), &it) == ADD_NEW) {
    log_item(n, x, it);
    spread(n, x, it, NULL);
  }
  buf_free(raw);
}

// Announce often at first: a new agent knows few others, so its first entries can be at bad places.
static int64_t announce_wait(int *count) {
  static const int64_t early[] = {3000, 8000, 20000};
  return *count < COUNT(early) ? early[(*count)++] : ANNOUNCE;
}

static bool may_run(const node *n, const sw *x, const char *name) {
  return find_skill(n, name) && (x->chosen || keys_allowed(n->k, &x->s->owner, name));
}

// After the job arrives: check the peers that joined before we could read the member list.
static void job_loaded(node *n, sw *x) {
  info("job \"%s\" from %s: %d pieces (swarm %s)", x->s->title, keys_name(n->k, &x->s->owner), x->s->npieces, key_short(&x->s->id));
  x->next_find = x->next_announce = 0;
  for (int i = 0; i < n->nc; i++) {
    conn *c = n->c[i];
    membership *m = member_of(c, &x->s->id, false);
    if (!m || c->st != READY || c->dead) continue;
    if (!swarm_member(x->s, &c->peer)) { member_drop(c, &x->s->id); continue; }
    if (m->got) send_have(c, x);
  }
}

// --- message handlers ---
static void on_join(node *n, conn *c, const key32 *sid, slice b) {
  sw *x = find_sw(n, sid);
  int64_t v = 0;
  get_int(b, "v", &v);
  if (!x) { send_deny(c, sid, "unknown swarm"); return; }
  if (x->s->have_job && !swarm_member(x->s, &c->peer)) {
    send_deny(c, sid, "permission denied: this key is not a member of the job");
    member_drop(c, sid);
    return;
  }
  membership *m = member_of(c, sid, true);
  if (!m) return;
  bool first = !m->got;
  m->got = true;
  m->has |= v != 0;
  if (!m->sent) send_join(c, x);
  if (!x->s->have_job) return;
  if (!v) send_raw(c, "item", sid, bsl(&x->s->raw));
  if (first) send_have(c, x), send_pex(n, c, x);
}

static void on_item(node *n, conn *c, const key32 *sid, slice b) {
  sw *x = find_sw(n, sid);
  membership *m = member_of(c, sid, false);
  slice raw;
  if (!x || !m || !m->sent || !get_str(b, "d", &raw)) return;
  int64_t now = wall_ms();
  if (!x->s->have_job) {
    const char *err = swarm_load(x->s, raw, now);
    if (err) snprintf(x->refused, sizeof x->refused, "%s", err), c->bad++;
    else job_loaded(n, x);
    return;
  }
  const item *it;
  add_result r = swarm_add(x->s, raw, now, &it);
  if (r == ADD_BAD && ++c->bad > 20) c->dead = "too many bad items";
  if (r != ADD_NEW) return;
  log_item(n, x, it);
  spread(n, x, it, c);
}

static void on_have(node *n, conn *c, const key32 *sid, slice b) {
  sw *x = find_sw(n, sid);
  membership *m = member_of(c, sid, false);
  slice ids;
  if (!x || !m || !m->got || !get_str(b, "ids", &ids)) return;
  m->has = true;
  if (!x->s->have_job) return;
  int64_t now = mono_ms();
  for (int i = 0; i < x->nasks;)
    if (now - x->asks[i].at > 10000) x->asks[i] = x->asks[--x->nasks]; else i++;
  buf need = {0};
  for (size_t i = 0; i + 32 <= ids.n; i += 32) {
    key32 id;
    memcpy(id.b, ids.p + i, 32);
    bool wait = swarm_find(x->s, &id) != NULL || x->nasks >= 8192;
    for (int k = 0; k < x->nasks && !wait; k++) wait = key_eq(&x->asks[k].id, &id);
    if (wait) continue;                             // another peer already sends it
    *PUSH(x->asks, x->nasks) = (asked){id, now};
    buf_add(&need, id.b, 32);
  }
  if (need.n) send_ids(c, "want", sid, &need);
  buf_free(&need);
}

static void on_want(node *n, conn *c, const key32 *sid, slice b) {
  sw *x = find_sw(n, sid);
  membership *m = member_of(c, sid, false);
  slice ids;
  if (!x || !m || !m->got || !swarm_member(x->s, &c->peer) || !get_str(b, "ids", &ids)) return;
  for (size_t i = 0; i + 32 <= ids.n && c->nwants < 65536; i += 32) {
    want *w = PUSH(c->wants, c->nwants);
    w->sid = *sid;
    memcpy(w->id.b, ids.p + i, 32);
  }
}
// Send wanted items only while the send buffer is small.
static void pump(node *n, conn *c) {
  int i = 0;
  for (; i < c->nwants && c->out.n - c->out_at < MAX_FRAME && !c->dead; i++) {
    sw *x = find_sw(n, &c->wants[i].sid);
    const item *it = x ? swarm_find(x->s, &c->wants[i].id) : NULL;
    if (it) send_raw(c, "item", &x->s->id, bsl(&it->raw));
  }
  if (!i) return;
  c->active = mono_ms();
  memmove(c->wants, c->wants + i, (size_t)(c->nwants - i) * sizeof *c->wants);
  c->nwants -= i;
}

static void on_pex(node *n, conn *c, const key32 *sid, slice b) {
  sw *x = find_sw(n, sid);
  membership *m = member_of(c, sid, false);
  slice s;
  if (!x || !m || !m->got || !get_str(b, "peers", &s)) return;
  for (size_t i = 0; i + PEER_WIRE <= s.n && i < 32 * PEER_WIRE; i += PEER_WIRE) {
    peer p;
    read_peer(s.p + i, &p);
    if (addr_usable(&p.a, &c->a)) add_spot(x, &p.a, &p.id);
  }
}

static void on_offer(node *n, conn *c, const key32 *sid, slice b) {
  slice raw;
  sw *x = find_sw(n, sid);
  if (!get_str(b, "d", &raw)) return;
  if (x && x->s->have_job) {
    membership *m = member_of(c, sid, false);
    if (swarm_member(x->s, &c->peer) && !(m && m->sent)) send_join(c, x);
    return;
  }
  if (!x) {
    swarm *s = swarm_new(sid);
    const char *why = swarm_load(s, raw, wall_ms());
    bool use = false;
    if (!why) {
      for (int i = 0; i < s->npieces && !use; i++)
        use = find_skill(n, s->pieces[i].skill) && allowed(n, &s->owner, s->pieces[i].skill);
      use |= n->o.seed && allowed(n, &s->owner, NULL);
      if (!allowed(n, &s->owner, NULL)) {
        why = "permission denied (publickey)";
        if (key_eq(&s->owner, &c->peer)) keys_pending(n->k, &c->peer, c->name, addr_str(&c->a));
      } else if (!use) why = "no permitted skill for this job";
      else if (!swarm_member(s, &n->k->me.pk)) why = "this agent is not a member of the job";
      else if (n->nsw >= MAX_SWARMS) why = "too many jobs";
    }
    if (why) {
      send_deny(c, sid, why);
      swarm_free(s);
      return;
    }
    x = add_sw(n, s);
    job_loaded(n, x);
  } else if (!swarm_load(x->s, raw, wall_ms())) {
    job_loaded(n, x);
  }
  if (x->s->have_job && swarm_member(x->s, &c->peer)) send_join(c, x);
}

// A worker asks: which jobs need these skills?
static void on_jobs(node *n, conn *c, slice b) {
  slice v, k;
  for (int i = 0; i < n->nsw; i++) {
    sw *x = n->sws[i];
    if (!x->s->have_job || swarm_done(x->s) || !swarm_member(x->s, &c->peer)) continue;
    bool match = false;
    slice it = be_items(be_get(b, "k"));
    while (!match && be_next(&it, &v) && be_str(v, &k))
      for (int p = 0; p < x->s->npieces && !match; p++)
        match = !x->s->pieces[p].done && sl_eq(k, x->s->pieces[p].skill);
    if (match) offer(c, x);
  }
}

static void send_answer(conn *c, int64_t number, bool ok, slice out) {
  buf m = open_msg();
  put_ki(&m, "n", number);
  put_ki(&m, "ok", ok);
  put_ks(&m, "out", out.p, out.n);
  put_kz(&m, "t", "answer");
  send_msg(c, &m);
}
static void answer_error(conn *c, int64_t number, const char *why) {
  send_answer(c, number, false, sl(why, strlen(why)));
}
static void on_ask(node *n, conn *c, slice b) {
  slice in, k;
  int64_t number;
  if (!get_str(b, "in", &in) || !get_str(b, "k", &k) || !get_int(b, "n", &number) || !name_ok(k)) return;
  char *name = sl_dup(k);
  int waiting = 0;
  for (int i = 0; i < n->nserves; i++) waiting += !n->serves[i].p;
  if (!find_skill(n, name)) sync_sessions(n);       // possibly a session that started now
  if (!allowed(n, &c->peer, name)) {
    keys_pending(n->k, &c->peer, c->name, addr_str(&c->a));
    answer_error(c, number, "permission denied (publickey)");
  } else if (!find_skill(n, name)) {
    answer_error(c, number, "this agent does not have the skill");
  } else if (waiting >= MAX_QUEUED_ASKS) {
    answer_error(c, number, "this agent is busy");
  } else {
    serve s = {.conn = c->serial, .number = number, .skill = name, .who = c->peer};
    // Sessions of one owner share a key. Thus the name in the handshake tells them apart.
    bool own = key_eq(&c->peer, &n->k->me.pk);
    snprintf(s.from, sizeof s.from, own ? "%s" : "%s/%s", own ? c->name : keys_name(n->k, &c->peer), c->name);
    buf_add(&s.input, in.p, in.n);
    *PUSH(n->serves, n->nserves) = s;
    return;
  }
  free(name);
}

static void call_end(call *k, bool ok, const char *err) {
  k->st = ok ? CALL_OK : CALL_FAILED;
  if (!ok && err != k->err) snprintf(k->err, sizeof k->err, "%s", err);
}
static void on_answer(node *n, conn *c, slice b) {
  int64_t number, ok;
  slice out;
  if (!get_int(b, "n", &number) || !get_int(b, "ok", &ok) || !get_str(b, "out", &out)) return;
  for (int i = 0; i < n->ncalls; i++) {
    call *k = n->calls[i];
    if (k->st != CALL_BUSY || k->number != number || k->conn != c->serial) continue;
    k->by = c->peer;
    if (ok) {
      buf_add(&k->output, out.p, out.n);
      call_end(k, true, NULL);
      continue;
    }
    snprintf(k->err, sizeof k->err, "%s: %s", c->name, clean(out));
    if (!k->any) k->st = CALL_FAILED;               // the target answered: this is final
    k->conn = 0;                                    // any agent: try the next candidate
  }
}

// The peer tells us whether its authorized_agents file contains our key.
static void on_auth(node *n, conn *c, slice b) {
  int64_t ok = 0;
  slice v, s;
  get_int(b, "ok", &ok);
  for (int i = 0; i < n->ncalls; i++) {
    call *k = n->calls[i];
    if (k->st != CALL_BUSY || k->skill || k->secret || k->conn != c->serial) continue;
    buf list = {0};
    for (slice it = be_items(be_get(b, "skills")); be_next(&it, &v) && be_str(v, &s);)
      if (name_ok(s) && list.n < 2000) {
        if (list.n) buf_c(&list, ' ');
        buf_add(&list, s.p, s.n);
      }
    buf_c(&list, 0);
    k->skills = (char *)list.p;
    k->allowed = ok != 0;
    k->by = c->peer;
    snprintf(k->name, sizeof k->name, "%s", c->name);
    if (!ok) send_plain(c, "knock");                // ask the owner of that agent for access
    call_end(k, true, NULL);
  }
}

static bool own_team_has(const node *n, const key32 *who);
static void send_teams(node *n, conn *c);

static void on_ready(void *ctx, conn *c) {
  node *n = ctx;
  if (!n->o.guest && !c->guest && own_team_has(n, &c->peer)) c->keep = true, send_teams(n, c);
  bool ok = allowed(n, &c->peer, NULL);
  debug("connected: %s %s %s", c->name, key_short(&c->peer), addr_str(&c->a));
  buf m = open_msg();
  put_ki(&m, "ok", ok);
  put_str(&m, "skills", 6);
  buf_c(&m, 'l');
  for (int i = 0; i < n->nskills && ok; i++)
    if (allowed(n, &c->peer, n->skills[i].name)) put_str(&m, n->skills[i].name, strlen(n->skills[i].name));
  buf_c(&m, 'e');
  put_kz(&m, "t", "auth");
  send_msg(c, &m);
  for (int i = 0; i < c->nm; i++) {
    sw *x = c->m[i].offer ? find_sw(n, &c->m[i].sid) : NULL;
    if (x) offer(c, x);
  }
}

static void on_data(node *n, conn *c, slice b, bool end);
static void on_link(node *n, conn *c, slice b);
static void on_team(node *n, conn *c, slice b);
static void on_enter(node *n, conn *c, slice b);
static bool own_team_has(const node *n, const key32 *who);
static void send_teams(node *n, conn *c);

static void on_message(void *ctx, conn *c, slice b) {
  node *n = ctx;
  slice t, why;
  key32 sid;
  if (!get_str(b, "t", &t)) { c->dead = "bad message"; return; }
  if (!sl_eq(t, "ping") && !sl_eq(t, "pong") && !sl_eq(t, "have") && !sl_eq(t, "pex")) c->active = mono_ms();
  if (sl_eq(t, "ping")) { send_plain(c, "pong"); return; }
  if (sl_eq(t, "pong")) return;
  if (sl_eq(t, "auth")) { on_auth(n, c, b); return; }
  if (sl_eq(t, "ask")) { on_ask(n, c, b); return; }
  if (sl_eq(t, "answer")) { on_answer(n, c, b); return; }
  if (sl_eq(t, "jobs")) { on_jobs(n, c, b); return; }
  if (sl_eq(t, "data") || sl_eq(t, "unlink")) { on_data(n, c, b, *t.p == 'u'); return; }
  if (sl_eq(t, "link")) { on_link(n, c, b); return; }
  if (sl_eq(t, "team")) { on_team(n, c, b); return; }
  if (sl_eq(t, "enter")) { on_enter(n, c, b); return; }
  if (sl_eq(t, "knock")) {
    if (!allowed(n, &c->peer, NULL)) keys_pending(n->k, &c->peer, c->name, addr_str(&c->a));
    return;
  }
  if (!get_key(b, "s", &sid)) return;               // unknown types are ignored: later versions can add some
  if (sl_eq(t, "join")) on_join(n, c, &sid, b);
  else if (sl_eq(t, "item")) on_item(n, c, &sid, b);
  else if (sl_eq(t, "have")) on_have(n, c, &sid, b);
  else if (sl_eq(t, "want")) on_want(n, c, &sid, b);
  else if (sl_eq(t, "pex")) on_pex(n, c, &sid, b);
  else if (sl_eq(t, "offer")) on_offer(n, c, &sid, b);
  else if (sl_eq(t, "deny") && get_str(b, "why", &why)) {
    sw *x = find_sw(n, &sid);
    membership *m = member_of(c, &sid, false);
    if (!x || !m) return;
    if (m->offered) info("%s refused the job: %s", c->name, clean(why));
    else member_drop(c, &sid);
    snprintf(x->refused, sizeof x->refused, "%s", clean(why));
  }
}

// --- teams and links ---
static bool own_team_has(const node *n, const key32 *who) {
  for (int i = 0; i < n->k->nteams; i++)
    if (key_eq(&n->k->teams[i].owner, &n->k->me.pk) && team_find(&n->k->teams[i], who)) return true;
  return false;
}
static void send_teams(node *n, conn *c) {          // the owner gives members the newest lists
  for (int i = 0; i < n->k->nteams; i++) {
    const team *t = &n->k->teams[i];
    if (!key_eq(&t->owner, &n->k->me.pk) || (!team_find(t, &c->peer) && !c->keep)) continue;
    buf m = open_msg();
    put_ks(&m, "d", t->raw.p, t->raw.n);
    put_kz(&m, "t", "team");
    send_msg(c, &m);
  }
}
static void on_team(node *n, conn *c, slice b) {
  slice raw;
  team t;
  if (!get_str(b, "d", &raw) || !team_parse(raw, &t)) return;
  bool have = false;                                // only the owner can send it, and only for a team that we joined
  for (int i = 0; i < n->k->nteams; i++) have |= key_eq(&n->k->teams[i].owner, &t.owner) && !strcmp(n->k->teams[i].name, t.name);
  if (have && key_eq(&t.owner, &c->peer) && team_save(n->k->dir, &n->k->me.pk, raw)) {
    info("team %s: %s", t.name, team_find(&t, &n->k->me.pk) ? "new member list" : "the owner removed this agent");
    keys_reload(n->k);
  }
  free(t.m);
  buf_free(&t.raw);
}
static void on_enter(node *n, conn *c, slice b) {
  slice secret, name;
  int64_t number;
  char team_name[NAME_MAX_LEN + 1], label[NAME_MAX_LEN + 1];
  if (!get_str(b, "x", &secret) || !get_str(b, "name", &name) || !name_ok(name) || !get_int(b, "n", &number)) return;
  if (!invite_use(n->k->dir, secret, team_name)) { answer_error(c, number, "this invitation is not valid, or it was used"); return; }
  snprintf(label, sizeof label, "%.*s", (int)name.n, (const char *)name.p);
  team_update(n->k->dir, &n->k->me, team_name, NULL, &c->peer, label, false);
  keys_reload(n->k);
  for (int i = 0; i < n->k->nteams; i++) {
    const team *t = &n->k->teams[i];
    if (strcmp(t->name, team_name) || !key_eq(&t->owner, &n->k->me.pk)) continue;
    info("%s joined the team %s", team_find(t, &c->peer)->name, team_name);
    send_answer(c, number, true, bsl(&t->raw));
  }
}

static relay *find_relay(node *n, const conn *c, int64_t id, bool *is_a) {
  for (int i = 0; i < n->nrelays; i++) {
    relay *r = &n->relays[i];
    if ((*is_a = r->a == c->serial && r->ida == id) || (r->b == c->serial && r->idb == id)) return r;
  }
  return NULL;
}
static void on_link(node *n, conn *c, slice b) {
  int64_t id;
  key32 to;
  const team *t;
  if (!get_int(b, "id", &id) || !id) return;
  if (!get_key(b, "to", &to)) {                     // a relay brings a teammate to us
    if (!c->dialer || !keys_teammate(n->k, &c->peer, &t) || n->nc >= MAX_CONNS) { send_unlink(c, id, "refused"); return; }
    *PUSH(n->c, n->nc) = conn_link(c->serial, id, false, NULL);
    return;
  }
  if (!own_team_has(n, &c->peer) || !own_team_has(n, &to)) { send_unlink(c, id, "permission denied: not in the same team"); return; }
  conn *o = NULL;                                   // the newest: an older one can be dead after a change of network
  for (int i = 0; i < n->nc; i++) {
    conn *x = n->c[i];
    if (x != c && !x->dead && x->st == READY && !x->guest && !x->via && key_eq(&x->peer, &to) && (!o || x->serial > o->serial)) o = x;
  }
  if (!o || n->nrelays >= MAX_RELAYS) { send_unlink(c, id, o ? "the relay is busy" : "this agent is offline"); return; }
  relay r = {.a = c->serial, .b = o->serial, .ida = id, .idb = o->dialer ? ++n->links : -++n->links};
  *PUSH(n->relays, n->nrelays) = r;
  buf m = open_msg();
  put_ki(&m, "id", r.idb);
  put_kz(&m, "t", "link");
  send_msg(o, &m);
}
static conn *find_link(const node *n, const conn *c, int64_t id) {
  for (int i = 0; i < n->nc; i++)
    if (n->c[i]->via == c->serial && n->c[i]->link == id && !n->c[i]->dead) return n->c[i];
  return NULL;
}
static void on_data(node *n, conn *c, slice b, bool end) {
  int64_t id;
  slice d;
  bool is_a;
  if (!get_int(b, "id", &id) || !get_str(b, end ? "why" : "d", &d)) return;
  relay *r = find_relay(n, c, id, &is_a);
  if (r) {
    conn *o = by_serial(n, is_a ? r->b : r->a);
    int64_t to = is_a ? r->idb : r->ida;
    if (o && !end && o->out.n - o->out_at < 16 * MAX_FRAME) { send_data(o, to, d); return; }
    if (o) send_unlink(o, to, end ? clean(d) : "the relay is busy");
    if (!end) send_unlink(c, id, "the relay cannot deliver");
    *r = n->relays[--n->nrelays];
    return;
  }
  conn *v = find_link(n, c, id);
  if (!v) return;
  if (!end) { conn_feed(v, &n->env, d); return; }
  static const char *known[] = {"this agent is offline", "permission denied: not in the same team", "the relay is busy"};
  v->dead = "the link closed";
  for (int i = 0; i < COUNT(known); i++) if (sl_eq(d, known[i])) v->dead = known[i];
}

// --- DHT results ---
enum { SEEK_SWARM, SEEK_WORK, SEEK_WORKERS, SEEK_CALL, SEEK_USER, SEEK_NOTHING };
typedef struct { node *n; int kind; key32 sid; int64_t number; found_fn f; void *ctx; } seek;

static void hunt(node *n, conn *c) {                // ask a peer for work
  buf m = open_msg();
  put_str(&m, "k", 1);
  buf_c(&m, 'l');
  for (int i = 0; i < n->nskills; i++) put_str(&m, n->skills[i].name, strlen(n->skills[i].name));
  buf_c(&m, 'e');
  put_kz(&m, "t", "jobs");
  send_msg(c, &m);
}

static void on_found(void *ctx, const peer *p, int count) {
  seek *q = ctx;
  node *n = q->n;
  sw *x = find_sw(n, &q->sid);
  if (q->kind == SEEK_USER) q->f(q->ctx, p, count);
  for (int i = 0; i < n->ncalls && q->kind == SEEK_CALL; i++)
    if (n->calls[i]->number == q->number) n->calls[i]->looking = false;
  for (int i = 0; i < count; i++) {
    bool self = key_eq(&p[i].id, &n->k->me.pk);
    conn *c;
    switch (q->kind) {
    case SEEK_SWARM:
      if (x) add_spot(x, &p[i].a, &p[i].id);
      break;
    case SEEK_WORK:                                 // any holder can tell us; the job signature decides
      if ((c = dial(n, &p[i].a, &p[i].id))) hunt(n, c);
      break;
    case SEEK_WORKERS:
      if (x && swarm_member(x->s, &p[i].id) && (c = dial(n, &p[i].a, &p[i].id))) offer(c, x);
      break;
    case SEEK_CALL:
      for (int k = 0; k < n->ncalls; k++) {
        call *z = n->calls[k];
        if (z->number != q->number || z->st != CALL_BUSY) continue;
        if (z->any ? !self && trusted(n, &p[i].id) : key_eq(&p[i].id, &z->who)) *PUSH(z->cands, z->ncands) = p[i];
      }
      break;
    default: break;
    }
  }
  free(q);
}
static void start_seek(node *n, int kind, const key32 *topic, bool announce, const key32 *sid, int64_t number) {
  seek *q = xmalloc(sizeof *q);
  *q = (seek){.n = n, .kind = kind, .number = number};
  if (sid) q->sid = *sid;
  dht_lookup(n->d, topic, announce, on_found, q);
}
void node_find(node *n, const char *name, found_fn f, void *ctx) {
  seek *q = xmalloc(sizeof *q);
  *q = (seek){.n = n, .kind = SEEK_USER, .f = f, .ctx = ctx};
  key32 t = topic_key("skill", name);
  dht_lookup(n->d, &t, false, on_found, q);
}

// --- periodic work ---
static void tick_swarm(node *n, sw *x, int64_t now) {
  swarm *s = x->s;
  bool dht = dht_size(n->d) > 0, open = s->have_job && !swarm_done(s);
  if (s->have_job) swarm_expire(s, wall_ms());
  int joined = 0;
  for (int i = 0; i < n->nc; i++) {
    membership *m = member_of(n->c[i], &s->id, false);
    joined += !n->c[i]->dead && m && m->sent;
  }
  if (now >= x->next_find) {
    x->next_find = now + (!dht ? 500 : joined < 3 && !swarm_done(s) ? 4000 : 30000);
    bool announce = s->have_job && n->port && now >= x->next_announce;
    if (dht) start_seek(n, SEEK_SWARM, &s->id, announce, &s->id, 0);
    if (dht && announce) {
      x->next_announce = now + announce_wait(&x->announced);
      const char *told[16];
      int nt = 0;
      for (int i = 0; i < s->npieces && open && nt < COUNT(told); i++) {
        bool dup = s->pieces[i].done != NULL;
        for (int k = 0; k < nt && !dup; k++) dup = !strcmp(told[k], s->pieces[i].skill);
        if (dup) continue;
        told[nt++] = s->pieces[i].skill;
        key32 t = topic_key("need", s->pieces[i].skill);
        start_seek(n, SEEK_NOTHING, &t, true, NULL, 0);
      }
    }
  }
  for (int i = 0; i < x->nspots && joined < MESH && !swarm_done(s); i++) {
    spot *p = &x->spots[i];
    if (p->next > now) continue;
    p->next = now + (5000LL << (p->fails < 6 ? p->fails++ : 6));
    conn *c = dial(n, &p->p.a, p->has_id ? &p->p.id : NULL);
    if (!c) continue;
    membership *m = member_of(c, &s->id, false);
    if (m && m->sent) { p->fails = 0; continue; }
    send_join(c, x);
    joined++;
  }
  if (now >= x->next_team && joined < MESH && !swarm_done(s)) {     // teammates, also without an address
    x->next_team = now + 8000;
    for (int i = 0; i < n->k->nteams; i++)
      for (int k = 0; k < n->k->teams[i].n; k++) {
        key32 id = n->k->teams[i].m[k].key;
        if (key_eq(&id, &n->k->me.pk) || (s->have_job && !swarm_member(s, &id))) continue;
        conn *c = reach(n, &id);
        membership *m = c ? member_of(c, &s->id, false) : NULL;
        if (!c || (m && (m->sent || m->offer))) continue;
        if (x->mine) offer(c, x); else send_join(c, x);
      }
  }
  if (x->mine && open && now >= x->next_offer) {    // bring the job to the workers
    x->next_offer = now + (dht ? 10000 : 1000);
    for (int i = 0; i < n->nboots; i++) {
      boot *b = &n->boots[i];
      if (b->has_id && !swarm_member(s, &b->id)) continue;
      conn *c = dial(n, &b->a, b->has_id ? &b->id : NULL);
      if (c) offer(c, x);
    }
    for (int i = 0; i < s->npieces && dht; i++) {
      bool dup = s->pieces[i].done != NULL;
      for (int k = 0; k < i && !dup; k++) dup = !strcmp(s->pieces[k].skill, s->pieces[i].skill);
      if (dup) continue;
      key32 t = topic_key("skill", s->pieces[i].skill);
      start_seek(n, SEEK_WORKERS, &t, false, &s->id, 0);
    }
  }
}

typedef struct { node *n; sw *x; } run_ctx;
static bool can_do(void *ctx, const char *name) {
  run_ctx *r = ctx;
  return may_run(r->n, r->x, name);
}
static int hold(const void *ctx) { return inbox_hold(ctx); }
static proc *run_skill(node *n, const char *name, const key32 *from, const char *sender, const char *piece_name, buf *in, int64_t limit) {
  char hex[65], dir[600];
  key_hex(from, hex);
  keys_path(n->k, "inbox", dir);
  char **argv = find_skill(n, name)->argv;
  inbox b = {dir, name, sender};
  return proc_start(argv, argv ? NULL : hold, &b, in, &(proc_env){name, hex, piece_name}, limit);
}
static slice trimmed(const buf *b) {                // no final newlines, like $(command)
  slice s = bsl(b);
  while (s.n && (s.p[s.n - 1] == '\n' || s.p[s.n - 1] == '\r')) s.n--;
  return s;
}

static void tick_work(node *n, int64_t now) {
  int64_t wall = wall_ms();
  const key32 *me = &n->k->me.pk;
  for (int i = 0; i < n->nworks;) {
    work *w = &n->works[i];
    sw *x = find_sw(n, &w->sid);
    buf raw = {0};
    bool end = false;
    if (w->p) {
      bool lost = x->s->pieces[w->piece].done != NULL;  // other workers completed the quorum
      if (!lost && proc_finished(w->p)) {
        slice out = w->p->err[0] ? sl(w->p->err, strlen(w->p->err)) : trimmed(&w->p->output);
        make_result(x->s, &n->k->me, w->piece, !w->p->err[0], out, wall, &raw);
        add_own(n, x, &raw);
        end = true;
      }
      if (lost || end) proc_free(w->p), end = true;
    } else if (now >= w->settle) {
      const piece *q = &x->s->pieces[w->piece];
      int64_t left = swarm_claim_ends(x->s, me, w->piece) - wall;
      if (swarm_claim_wins(x->s, me, w->piece, wall) && may_run(n, x, q->skill) && left > 0) {
        buf in = {0};
        swarm_input(x->s, w->piece, &in);
        info("start piece %s (skill %s) for %s", q->name, q->skill, keys_name(n->k, &x->s->owner));
        w->p = run_skill(n, q->skill, &x->s->owner, keys_name(n->k, &x->s->owner), q->name, &in, left);
      } else {
        make_claim(x->s, &n->k->me, w->piece, false, wall + 1, &raw);
        add_own(n, x, &raw);
        end = true;
      }
    }
    if (end) n->works[i] = n->works[--n->nworks]; else i++;
  }
  int busy = n->nworks;
  for (int i = 0; i < n->nserves; i++) {            // direct calls
    serve *s = &n->serves[i];
    conn *c = by_serial(n, s->conn);
    bool end = !c;                                  // the caller went away
    if (!end && !s->p && !find_skill(n, s->skill)) {
      answer_error(c, s->number, "this session ended");
      end = true;
    }
    if (!end && !s->p && busy < n->o.slots) {
      info("start skill %s for %s", s->skill, keys_name(n->k, &s->who));
      s->p = run_skill(n, s->skill, &s->who, s->from, "", &s->input, 3600000);
    }
    if (!end && s->p && proc_finished(s->p)) {
      if (s->p->err[0]) answer_error(c, s->number, s->p->err);
      else send_answer(c, s->number, true, trimmed(&s->p->output));
      end = true;
    }
    busy += s->p && !end;
    if (!end) continue;
    if (s->p) proc_free(s->p);
    buf_free(&s->input);
    free(s->skill);
    n->serves[i--] = n->serves[--n->nserves];
  }
  int first = (int)rnd_u32((uint32_t)n->nsw);
  for (int k = 0; k < n->nsw && busy < n->o.slots; k++) {
    sw *x = n->sws[(first + k) % n->nsw];
    if (now < x->start) continue;
    run_ctx r = {n, x};
    for (int i; busy < n->o.slots && (i = swarm_pick(x->s, me, wall, can_do, &r)) >= 0; busy++) {
      buf raw = {0};
      make_claim(x->s, &n->k->me, i, true, wall, &raw);
      const item *it;
      add_result a = swarm_add(x->s, bsl(&raw), wall, &it);
      buf_free(&raw);
      if (a != ADD_NEW) break;
      spread(n, x, it, NULL);
      *PUSH(n->works, n->nworks) = (work){.sid = x->s->id, .piece = i, .settle = now + SETTLE + rnd_u32(100)};
    }
  }
}

static void tick_call(node *n, call *k, int64_t now) {
  if (k->st != CALL_BUSY) return;
  if (now > k->limit) { call_end(k, false, k->err[0] ? k->err : "no answer: time limit reached"); return; }
  if (k->conn && by_serial(n, k->conn)) return;
  k->conn = 0;
  while (k->at < k->ncands) {
    peer *p = &k->cands[k->at++];
    conn *c = p->a.port ? dial(n, &p->a, &p->id) : reach(n, &p->id);
    if (!c) continue;
    k->conn = c->serial;
    if (k->secret) {
      buf m = open_msg();
      put_ki(&m, "n", k->number);
      put_kz(&m, "name", n->env.name);
      put_kz(&m, "t", "enter");
      put_kz(&m, "x", k->secret);
      send_msg(c, &m);
    } else if (k->skill) {
      buf m = open_msg();
      put_ks(&m, "in", k->input.p, k->input.n);
      put_kz(&m, "k", k->skill);
      put_ki(&m, "n", k->number);
      put_kz(&m, "t", "ask");
      send_msg(c, &m);
    }
    return;
  }
  if (k->looking || now < k->next_look) return;
  if (k->looks >= 3 || (k->looks && k->err[0])) {
    call_end(k, false, k->err[0] ? k->err : k->any ? "no trusted agent with this skill is online" : "cannot reach the agent");
    return;
  }
  k->looks++;
  k->next_look = now + 1500;
  if (!dht_size(n->d)) return;
  key32 t = k->any ? topic_key("skill", k->skill) : k->who;
  k->looking = true;
  start_seek(n, SEEK_CALL, &t, false, NULL, k->number);
}

static void tick(node *n) {
  int64_t now = mono_ms();
  if (now - n->last_tick < TICK) return;
  n->last_tick = now;
  if (now >= n->next_reload) {                      // `allow` and `revoke` work without a restart
    n->next_reload = now + 1000;
    keys_reload(n->k);
    if (!n->o.guest) sync_sessions(n);
  }
  dht_tick(n->d);
  if (now >= n->next_hub && !n->o.guest) {          // stay connected to each team, so that others can reach us
    n->next_hub = now + 3000;
    int64_t state = 0;
    for (int i = 0; i < n->k->nteams; i++) {
      const team *t = &n->k->teams[i];
      addr hub;
      if (key_eq(&t->owner, &n->k->me.pk)) { state += t->seq; continue; }
      conn *c = addr_parse(t->hub, &hub) ? dial(n, &hub, &t->owner) : NULL;
      if (c) c->keep = true;
    }
    if (state != n->team_state)
      for (int i = 0; i < n->nc; i++)
        if (n->c[i]->st == READY && !n->c[i]->dead && n->c[i]->keep && !n->c[i]->dialer) {
          send_teams(n, n->c[i]);                   // a removed member also gets the list, one time
          n->c[i]->keep = own_team_has(n, &n->c[i]->peer);
        }
    n->team_state = state;
  }
  if (now >= n->next_announce && dht_size(n->d) && n->port) {
    n->next_announce = now + announce_wait(&n->announced);
    if (!n->o.guest) start_seek(n, SEEK_NOTHING, &n->k->me.pk, true, NULL, 0);
    for (int i = 0; i < n->nskills && !n->o.hide; i++) {
      key32 t = topic_key("skill", n->skills[i].name);
      start_seek(n, SEEK_NOTHING, &t, true, NULL, 0);
    }
  }
  if (now >= n->next_hunt && dht_size(n->d) && n->nskills && !n->o.guest) {
    n->next_hunt = now + 8000;
    for (int i = 0; i < n->nskills; i++) {
      key32 t = topic_key("need", n->skills[i].name);
      start_seek(n, SEEK_WORK, &t, false, NULL, 0);
    }
  }
  for (int i = 0; i < n->nsw;) {
    if (n->sws[i]->s->have_job && n->sws[i]->s->exp < wall_ms()) { drop_sw(n, i); continue; }
    tick_swarm(n, n->sws[i++], now);
  }
  for (int i = 0; i < n->ncalls; i++) tick_call(n, n->calls[i], now);
  tick_work(n, now);
  for (int i = 0; i < n->nc; i++) {
    conn *c = n->c[i];
    if (c->st != READY) {
      if (now - c->born > 10000) c->dead = "handshake time limit";
      continue;
    }
    bool used = c->keep;
    for (int k = 0; k < n->nc && !used; k++) used = n->c[k]->via == c->serial;
    for (int k = 0; k < c->nm; k++) {
      sw *x = find_sw(n, &c->m[k].sid);
      used |= x && !swarm_done(x->s);
    }
    for (int k = 0; k < n->ncalls; k++) used |= n->calls[k]->st == CALL_BUSY && n->calls[k]->conn == c->serial;
    for (int k = 0; k < n->nserves; k++) used |= n->serves[k].conn == c->serial;
    if (now - c->heard > SILENCE) c->dead = "no data from peer";
    else if (!used && now - c->active > 60000) c->dead = "idle";
    else if (now - c->said > KEEPALIVE) send_plain(c, "ping");
    if (now < c->next_have) continue;
    if (c->next_have)                               // repairs all lost updates
      for (int k = 0; k < c->nm; k++) {
        sw *x = c->m[k].got ? find_sw(n, &c->m[k].sid) : NULL;
        if (x && x->s->have_job) send_have(c, x), send_pex(n, c, x);
      }
    c->next_have = now + 30000;
  }
}

// --- event loop ---
static void accept_all(node *n) {
  struct sockaddr_storage ss;
  for (;;) {
    socklen_t len = sizeof ss;
    int fd = accept(n->tcp, (void *)&ss, &len), on = 1;
    if (fd < 0) return;
    addr a;
    if (n->nc >= MAX_CONNS || !addr_from_sa(&a, (void *)&ss)) { close(fd); continue; }
    nonblock(fd);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
    *PUSH(n->c, n->nc) = conn_new(fd, false, &a, NULL);
  }
}
static void read_udp(node *n) {
  uint8_t p[2048];
  struct sockaddr_storage ss;
  for (int i = 0; i < 64; i++) {
    socklen_t len = sizeof ss;
    ssize_t k = recvfrom(n->udp, p, sizeof p, 0, (void *)&ss, &len);
    addr a;
    if (k < 0) {
      if (errno == ECONNREFUSED || errno == EINTR) continue;  // ICMP error for an earlier packet
      return;
    }
    if (addr_from_sa(&a, (void *)&ss)) dht_packet(n->d, &a, sl(p, (size_t)k));
  }
}

static void sweep(node *n) {
  for (int i = 0; i < n->nc;) {
    conn *c = n->c[i];
    if (!c->dead) { i++; continue; }
    if (!strcmp(c->dead, "connected to self") && c->dialer && n->nselves < COUNT(n->selves)) n->selves[n->nselves++] = c->a;
    if (!strncmp(c->dead, "KEY", 3)) info("WARNING: %s: %s. The connection is refused", addr_str(&c->a), c->dead);
    else debug("close %s %s: %s", c->name, addr_str(&c->a), c->dead);
    for (int k = 0; k < n->ncalls; k++)
      if (n->calls[k]->conn == c->serial && n->calls[k]->st == CALL_BUSY)
        snprintf(n->calls[k]->err, sizeof n->calls[k]->err, "%s: %s", addr_str(&c->a), c->dead);
    if (c->via) {                                   // tell the other side of the link
      conn *h = by_serial(n, c->via);
      if (h) send_unlink(h, c->link, "closed");
    }
    for (int k = 0; k < n->nc; k++) if (n->c[k]->via == c->serial) n->c[k]->dead = "the relay closed";
    for (int k = 0; k < n->nrelays;) {
      relay r = n->relays[k];
      if (r.a != c->serial && r.b != c->serial) { k++; continue; }
      conn *o = by_serial(n, r.a == c->serial ? r.b : r.a);
      if (o) send_unlink(o, r.a == c->serial ? r.idb : r.ida, "closed");
      n->relays[k] = n->relays[--n->nrelays];
    }
    conn_free(c);
    n->c[i] = n->c[--n->nc];
  }
}

static void poll_once(node *n) {
  struct pollfd *f = NULL;
  int nf = 0, nc = n->nc;
  *PUSH(f, nf) = (struct pollfd){.fd = n->udp, .events = POLLIN};
  *PUSH(f, nf) = (struct pollfd){.fd = n->tcp, .events = POLLIN};      // fd -1 is ignored
  for (int i = 0; i < nc; i++) *PUSH(f, nf) = (struct pollfd){.fd = n->c[i]->fd, .events = conn_events(n->c[i])};
  proc **ps = NULL;
  int np = 0;
  for (int i = 0; i < n->nworks; i++) if (n->works[i].p) *PUSH(ps, np) = n->works[i].p;
  for (int i = 0; i < n->nserves; i++) if (n->serves[i].p) *PUSH(ps, np) = n->serves[i].p;
  for (int i = 0; i < np; i++) {
    *PUSH(f, nf) = (struct pollfd){.fd = ps[i]->in, .events = POLLOUT};
    *PUSH(f, nf) = (struct pollfd){.fd = ps[i]->out, .events = POLLIN};
  }
  if (poll(f, (nfds_t)nf, TICK) > 0) {
    for (int i = 0; i < nc; i++)
      if (f[2 + i].revents) conn_io(n->c[i], &n->env, f[2 + i].revents);
    for (int i = 0; i < np; i++)
      if (f[2 + nc + 2 * i].revents || f[3 + nc + 2 * i].revents) proc_io(ps[i], MAX_OUTPUT);
    if (f[0].revents) read_udp(n);
    if (f[1].revents) accept_all(n);
  }
  free(ps);
  free(f);
  tick(n);
  for (int i = 0; i < n->nc; i++) {
    conn *c = n->c[i];
    if (c->dead) continue;
    if (c->st == READY) pump(n, c);
    if (c->via) carry(n, c);
  }
  for (int i = 0; i < n->nc; i++)
    if (!n->c[i]->dead && n->c[i]->st != CONNECTING) conn_flush(n->c[i]);
  sweep(n);
}

bool node_run(node *n, bool (*until)(void *), void *ctx, int64_t limit) {
  int64_t end = mono_ms() + limit;
  while (!stop) {
    if (until && until(ctx)) return true;
    if (limit && mono_ms() > end) return false;
    poll_once(n);
  }
  return false;
}

void node_free(node *n) {
  while (n->nsw) drop_sw(n, 0);
  for (int i = 0; i < n->nserves; i++) {
    if (n->serves[i].p) proc_free(n->serves[i].p);
    buf_free(&n->serves[i].input);
    free(n->serves[i].skill);
  }
  dht_free(n->d);
  for (int i = 0; i < n->nc; i++) conn_free(n->c[i]);
  for (int i = 0; i < n->ncalls; i++) {
    call *k = n->calls[i];
    buf_free(&k->input);
    buf_free(&k->output);
    free(k->skill);
    free(k->skills);
    free(k->secret);
    free(k->cands);
    free(k);
  }
  for (int i = 0; i < n->nskills; i++) {
    for (char **a = n->skills[i].argv; a && *a; a++) free(*a);
    free(n->skills[i].argv);
    free(n->skills[i].name);
  }
  free(n->sws);
  free(n->c);
  free(n->works);
  free(n->serves);
  free(n->calls);
  free(n->skills);
  free(n->boots);
  free(n->relays);
  if (n->tcp >= 0) close(n->tcp);
  close(n->udp);
  free(n);
}

// --- requests from the command line ---
swarm *node_publish(node *n, const job_def *d) {
  buf raw = {0};
  int64_t now = wall_ms();
  make_job(&n->k->me, d, now, &raw);
  key32 id = hash32(bsl(&raw));
  swarm *s = swarm_new(&id);
  const char *err = swarm_load(s, bsl(&raw), now);
  if (err) die("%s", err);
  buf_free(&raw);
  sw *x = add_sw(n, s);
  x->mine = true;
  return s;
}
swarm *node_join(node *n, const key32 *id, const addr *from, int nfrom) {
  sw *x = find_sw(n, id);
  if (!x) x = add_sw(n, swarm_new(id));
  x->chosen = true;
  for (int i = 0; i < nfrom; i++) add_spot(x, &from[i], NULL);
  return x->s;
}
int node_holders(node *n, const key32 *id, addr *out, int max, int *count) {
  int na = 0;
  *count = 0;
  for (int i = 0; i < n->nc; i++) {
    conn *c = n->c[i];
    membership *m = member_of(c, id, false);
    if (c->dead || c->st != READY || !m || !m->has) continue;
    ++*count;
    if (!c->port || c->via || na == max) continue;
    out[na] = c->a;
    out[na++].port = c->port;
  }
  return na;
}
const char *node_refused(node *n, const key32 *id) {
  sw *x = find_sw(n, id);
  return x && x->refused[0] ? x->refused : NULL;
}
call *node_enter(node *n, const key32 *owner, const addr *hub, const char *secret, int64_t limit) {
  call *k = node_call(n, owner, hub, NULL, (slice){0}, limit);
  k->secret = xstrdup(secret);
  return k;
}
call *node_call(node *n, const key32 *who, const addr *hint, const char *name, slice input, int64_t limit) {
  call *k = xmalloc(sizeof *k);
  k->any = !who;
  if (who) k->who = *who;
  k->skill = name ? xstrdup(name) : NULL;
  k->number = ++n->calls_made;
  k->limit = mono_ms() + limit;
  k->next_look = mono_ms() + 300;
  buf_add(&k->input, input.p, input.n);
  if (who && hint) *PUSH(k->cands, k->ncands) = (peer){*who, *hint};
  if (who && keys_teammate(n->k, who, NULL)) *PUSH(k->cands, k->ncands) = (peer){.id = *who};
  for (int i = 0; !who && i < n->k->nteams; i++)
    for (int m = 0; m < n->k->teams[i].n; m++)
      if (!key_eq(&n->k->teams[i].m[m].key, &n->k->me.pk)) *PUSH(k->cands, k->ncands) = (peer){.id = n->k->teams[i].m[m].key};
  *PUSH(n->calls, n->ncalls) = k;
  return k;
}
