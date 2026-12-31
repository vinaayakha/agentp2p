#include "dht.h"
#include "monocypher.h"
#include <stdlib.h>
#include <string.h>

#define DOM "agentswarm/1 dht"
#define K 8                  // bucket size and replication
#define ALPHA 3              // parallel queries for each lookup
#define CANDS 32
#define FOUND 64
#define STORE_MAX 4096
#define STORE_PER_KEY 64
#define STORE_TTL 180000
#define QUERY_TIMEOUT 1200
#define MIN_QUERY 512        // queries are padded: a spoofed source gets little amplification
#define MAX_PENDING 512
#define MAX_BOOT 64

typedef struct { peer p; int64_t seen; int fails; } contact;
typedef struct { key32 key; peer p; int64_t exp; } stored;
enum { NEW, ASKED, REPLIED, FAILED };
typedef struct { peer p; int st; uint8_t tok[8]; } cand;
typedef struct {
  key32 key;
  bool announce;
  cand c[CANDS];
  int n;
  peer found[FOUND];
  int nfound;
  dht_done_fn done;
  void *ctx;
} lookup;
typedef struct { bool on; uint8_t tx[8]; addr to; int64_t until; lookup *l; key32 id; } pending;

struct dht {
  const ident *me;
  uint16_t port;
  bool guest;
  dht_send_fn send;
  void *ctx;
  contact table[256][K];
  stored *store;
  int nstore;
  pending pend[MAX_PENDING];
  lookup **ls;
  int nls;
  addr boot[MAX_BOOT];
  int nboot;
  int64_t next_boot, next_refresh, next_secret;
  uint8_t secret[2][32];
  addr seen_as;
};

dht *dht_new(const ident *me, uint16_t port, bool guest, dht_send_fn send, void *ctx) {
  dht *d = xmalloc(sizeof *d);
  d->me = me;
  d->port = port;
  d->guest = guest;
  d->send = send;
  d->ctx = ctx;
  rnd(d->secret, sizeof d->secret);
  return d;
}
void dht_free(dht *d) {
  if (!d) return;
  for (int i = 0; i < d->nls; i++) {
    d->ls[i]->done(d->ls[i]->ctx, NULL, 0);         // the callback owns its context
    free(d->ls[i]);
  }
  free(d->ls);
  free(d->store);
  free(d);
}
void dht_bootstrap(dht *d, const addr *a) {
  for (int i = 0; i < d->nboot; i++)
    if (addr_eq(&d->boot[i], a)) return;
  if (d->nboot < MAX_BOOT) d->boot[d->nboot++] = *a;
  d->next_boot = 0;
}
int dht_size(const dht *d) {
  int n = 0;
  for (int b = 0; b < 256; b++)
    for (int i = 0; i < K; i++) n += d->table[b][i].seen != 0;
  return n;
}
bool dht_public_ip(const dht *d, addr *out) {
  *out = d->seen_as;
  return out->port != 0;
}

// --- distance ---
static int bucket_of(const key32 *a, const key32 *b) {
  for (int i = 0; i < 32; i++) {
    uint8_t x = a->b[i] ^ b->b[i];
    if (x) return i * 8 + __builtin_clz(x) - 24;
  }
  return 255;
}
static bool closer(const key32 *t, const key32 *a, const key32 *b) {
  for (int i = 0; i < 32; i++) {
    uint8_t x = a->b[i] ^ t->b[i], y = b->b[i] ^ t->b[i];
    if (x != y) return x < y;
  }
  return false;
}
// A guest shares its key with the local daemon. Thus it must accept that daemon as a contact.
static bool is_self(const dht *d, const key32 *id) { return !d->guest && key_eq(id, &d->me->pk); }

// --- contacts ---
static void contact_seen(dht *d, const peer *p) {
  if (is_self(d, &p->id)) return;
  contact *b = d->table[bucket_of(&d->me->pk, &p->id)], *slot = NULL;
  for (int i = 0; i < K; i++) {
    if (b[i].seen && key_eq(&b[i].p.id, &p->id)) { slot = &b[i]; break; }
    if (!b[i].seen || b[i].fails) slot = &b[i];     // old and stable contacts keep their place
  }
  if (slot) *slot = (contact){.p = *p, .seen = mono_ms()};
}
static void contact_failed(dht *d, const key32 *id) {
  contact *b = d->table[bucket_of(&d->me->pk, id)];
  for (int i = 0; i < K; i++)
    if (b[i].seen && key_eq(&b[i].p.id, id) && ++b[i].fails >= 3) b[i] = (contact){0};
}
static bool contact_known(const dht *d, const key32 *id) {
  const contact *b = d->table[bucket_of(&d->me->pk, id)];
  for (int i = 0; i < K; i++)
    if (b[i].seen && key_eq(&b[i].p.id, id)) return true;
  return false;
}
// max_fails 0: only contacts without errors, for answers to other nodes.
static int closest(const dht *d, const key32 *t, int max_fails, peer out[K]) {
  int n = 0;
  for (int b = 0; b < 256; b++)
    for (int i = 0; i < K; i++) {
      const contact *c = &d->table[b][i];
      if (!c->seen || c->fails > max_fails) continue;
      int at = n;
      while (at > 0 && closer(t, &c->p.id, &out[at - 1].id)) at--;
      if (at >= K) continue;
      if (n < K) n++;
      memmove(&out[at + 1], &out[at], (size_t)(n - 1 - at) * sizeof *out);
      out[at] = c->p;
    }
  return n;
}

// --- store ---
static void store_put(dht *d, const key32 *key, const peer *p) {
  int same = 0, victim = -1;
  int64_t now = mono_ms();
  for (int i = 0; i < d->nstore; i++) {
    stored *e = &d->store[i];
    if (!key_eq(&e->key, key)) continue;
    if (key_eq(&e->p.id, &p->id) && addr_eq(&e->p.a, &p->a)) { e->exp = now + STORE_TTL; return; }
    same++;
    if (victim < 0 || e->exp < d->store[victim].exp) victim = i;
  }
  stored e = {.key = *key, .p = *p, .exp = now + STORE_TTL};
  if (same >= STORE_PER_KEY) d->store[victim] = e;
  else if (d->nstore < STORE_MAX) *PUSH(d->store, d->nstore) = e;
}
static void found_add(peer *list, int *n, int max, const peer *p) {
  for (int i = 0; i < *n; i++)
    if (key_eq(&list[i].id, &p->id) && addr_eq(&list[i].a, &p->a)) return;
  if (*n < max) list[(*n)++] = *p;
}

// --- packets ---
static void token(const dht *d, int gen, const addr *from, const key32 *who, uint8_t tok[8]) {
  uint8_t m[48];
  memcpy(m, from->ip, 16);
  memcpy(m + 16, who->b, 32);
  crypto_blake2b_keyed(tok, 8, d->secret[gen], 32, m, sizeof m);
}

static bool send_query(dht *d, const char *method, const addr *to, const key32 *id, const key32 *key,
                       const uint8_t tok[8], lookup *l) {
  pending *q = NULL;
  for (int i = 0; i < MAX_PENDING && !q; i++)
    if (!d->pend[i].on) q = &d->pend[i];
  if (!q) return false;                             // overload
  *q = (pending){.on = true, .to = *to, .until = mono_ms() + QUERY_TIMEOUT, .l = l};
  if (id) q->id = *id;
  rnd(q->tx, 8);
  static const uint8_t pad[MIN_QUERY];
  buf b = {0}, pkt = {0};
  buf_c(&b, 'd');
  if (key) put_ks(&b, "h", key->b, 32);
  put_kz(&b, "m", method);
  put_ki(&b, "n", d->guest ? 0 : d->port);          // 0: do not add this node to a table
  if (tok) {
    put_ki(&b, "port", d->port);
    put_ks(&b, "tok", tok, 8);
  }
  put_ks(&b, "tx", q->tx, 8);
  put_ks(&b, "z", pad, b.n + 160 < MIN_QUERY ? MIN_QUERY - b.n - 100 : 0);
  buf_c(&b, 'e');
  seal(d->me, DOM, bsl(&b), &pkt);
  d->send(d->ctx, to, bsl(&pkt));
  buf_free(&b);
  buf_free(&pkt);
  return true;
}

static void step(dht *d, lookup *l);

static void on_query(dht *d, const addr *from, const key32 *who, slice b, slice m, slice tx) {
  int64_t n = 0, port = 0;
  key32 key;
  slice tok;
  bool has_key = get_key(b, "h", &key);
  get_int(b, "n", &n);
  if (sl_eq(m, "put")) {
    // The token proves that the sender receives packets at this address. Thus an agent
    // cannot register an address that belongs to somebody else.
    if (!has_key || !get_str(b, "tok", &tok) || tok.n != 8 || !get_int(b, "port", &port) || port < 1 ||
        port > 65535)
      return;
    uint8_t want[2][8];
    token(d, 0, from, who, want[0]);
    token(d, 1, from, who, want[1]);
    if (memcmp(tok.p, want[0], 8) && memcmp(tok.p, want[1], 8)) return;
    peer p = {.id = *who, .a = *from};
    p.a.port = (uint16_t)port;
    store_put(d, &key, &p);
  }
  buf r = {0}, list = {0}, pkt = {0};
  buf_c(&r, 'd');
  peer me_at = {.a = *from};
  put_peer(&list, &me_at);
  put_ks(&r, "ip", list.p + 32, 18);
  put_kz(&r, "m", "re");
  if (sl_eq(m, "get") && has_key) {
    peer near[K], hit[STORE_PER_KEY];
    int nn = closest(d, &key, 0, near), nh = 0;
    list.n = 0;
    for (int i = 0; i < nn; i++)
      if (addr_usable(&near[i].a, from)) put_peer(&list, &near[i]);
    put_ks(&r, "nodes", list.p, list.n);
    for (int i = 0; i < d->nstore; i++)
      if (key_eq(&d->store[i].key, &key) && addr_usable(&d->store[i].p.a, from))
        found_add(hit, &nh, STORE_PER_KEY, &d->store[i].p);
    list.n = 0;
    for (int i = 0; i < K && nh; i++) {             // a random sample, to spread the load
      int j = (int)rnd_u32((uint32_t)nh);
      put_peer(&list, &hit[j]);
      hit[j] = hit[--nh];
    }
    put_ks(&r, "peers", list.p, list.n);
    uint8_t t[8];
    token(d, 0, from, who, t);
    put_ks(&r, "tok", t, 8);
  }
  put_ks(&r, "tx", tx.p, 8);
  buf_c(&r, 'e');
  seal(d->me, DOM, bsl(&r), &pkt);
  d->send(d->ctx, from, bsl(&pkt));
  buf_free(&r);
  buf_free(&list);
  buf_free(&pkt);
  // Ping a new node before we trust its address.
  if (n == from->port && !contact_known(d, who) && !is_self(d, who)) send_query(d, "ping", from, who, NULL, NULL, NULL);
}

static void add_cand(const dht *d, lookup *l, const peer *p) {
  if (is_self(d, &p->id)) return;
  for (int i = 0; i < l->n; i++)
    if (key_eq(&l->c[i].p.id, &p->id)) return;
  int at = l->n;
  while (at > 0 && closer(&l->key, &p->id, &l->c[at - 1].p.id)) at--;
  if (at == CANDS) return;
  if (l->n < CANDS) l->n++;
  memmove(&l->c[at + 1], &l->c[at], (size_t)(l->n - 1 - at) * sizeof *l->c);
  l->c[at] = (cand){.p = *p};
}

static void on_reply(dht *d, const addr *from, const key32 *who, slice b, slice tx) {
  pending *q = NULL;
  for (int i = 0; i < MAX_PENDING && !q; i++)
    if (d->pend[i].on && !memcmp(d->pend[i].tx, tx.p, 8) && addr_eq(&d->pend[i].to, from)) q = &d->pend[i];
  if (!q) return;
  q->on = false;
  bool first = dht_size(d) == 0;
  contact_seen(d, &(peer){.id = *who, .a = *from});
  slice s;
  if (get_str(b, "ip", &s) && s.n == 18) {
    addr seen = {.port = d->port};
    memcpy(seen.ip, s.p, 16);
    if (!d->seen_as.port || !addr_is_loopback(&seen)) d->seen_as = seen;
  }
  if (first) d->next_refresh = 0;
  lookup *l = q->l;
  if (!l) return;
  peer p;
  if (get_str(b, "nodes", &s))
    for (size_t i = 0; i + PEER_WIRE <= s.n && i < K * PEER_WIRE; i += PEER_WIRE) {
      read_peer(s.p + i, &p);
      if (addr_usable(&p.a, from)) add_cand(d, l, &p);
    }
  if (get_str(b, "peers", &s))
    for (size_t i = 0; i + PEER_WIRE <= s.n && i < K * PEER_WIRE; i += PEER_WIRE) {
      read_peer(s.p + i, &p);
      if (addr_usable(&p.a, from)) found_add(l->found, &l->nfound, FOUND, &p);
    }
  bool tok = get_str(b, "tok", &s) && s.n == 8;
  for (int i = 0; i < l->n; i++)
    if (key_eq(&l->c[i].p.id, &q->id)) {
      l->c[i].st = tok && key_eq(who, &q->id) ? REPLIED : FAILED;
      if (tok) memcpy(l->c[i].tok, s.p, 8);
    }
  step(d, l);
}

void dht_packet(dht *d, const addr *from, slice pkt) {
  key32 who;
  slice b, m, tx;
  if (!unseal(pkt, DOM, &who, &b) || !get_str(b, "m", &m) || !get_str(b, "tx", &tx) || tx.n != 8) return;
  if (sl_eq(m, "re")) on_reply(d, from, &who, b, tx);
  else if (pkt.n >= MIN_QUERY) on_query(d, from, &who, b, m, tx);
}

// --- lookups ---
static void finish(dht *d, lookup *l) {
  for (int i = 0; i < d->nls; i++)
    if (d->ls[i] == l) d->ls[i] = d->ls[--d->nls];
  for (int i = 0; i < MAX_PENDING; i++)
    if (d->pend[i].l == l) d->pend[i].l = NULL;
  if (l->announce && d->port) {
    int sent = 0;
    for (int i = 0; i < l->n && sent < K; i++)
      if (l->c[i].st == REPLIED) {
        send_query(d, "put", &l->c[i].p.a, &l->c[i].p.id, &l->key, l->c[i].tok, NULL);
        sent++;
      }
  }
  for (int i = 0; i < d->nstore; i++)               // this node can be one of the holders
    if (key_eq(&d->store[i].key, &l->key)) found_add(l->found, &l->nfound, FOUND, &d->store[i].p);
  l->done(l->ctx, l->found, l->nfound);
  free(l);
}

static void step(dht *d, lookup *l) {
  int busy = 0, good = 0;
  bool open = false;
  for (int i = 0; i < l->n; i++) busy += l->c[i].st == ASKED;
  for (int i = 0; i < l->n && good < K; i++) {      // only the K nearest live candidates matter
    cand *c = &l->c[i];
    if (c->st == FAILED) continue;
    if (c->st == NEW && busy < ALPHA) {
      if (!send_query(d, "get", &c->p.a, &c->p.id, &l->key, NULL, l)) {
        c->st = FAILED;
        continue;
      }
      c->st = ASKED;
      busy++;
    }
    good++;
    open |= c->st != REPLIED;
  }
  if (!open) finish(d, l);
}

void dht_lookup(dht *d, const key32 *key, bool announce, dht_done_fn done, void *ctx) {
  lookup *l = xmalloc(sizeof *l);
  l->key = *key;
  l->announce = announce;
  l->done = done;
  l->ctx = ctx;
  peer near[K];
  int n = closest(d, key, 2, near);
  for (int i = 0; i < n; i++) add_cand(d, l, &near[i]);
  *PUSH(d->ls, d->nls) = l;
  step(d, l);
}

static void ignore(void *ctx, const peer *p, int n) { (void)ctx; (void)p; (void)n; }

void dht_tick(dht *d) {
  int64_t now = mono_ms();
  for (int i = 0; i < MAX_PENDING; i++) {
    pending *q = &d->pend[i];
    if (!q->on || q->until > now) continue;
    q->on = false;
    contact_failed(d, &q->id);
    lookup *l = q->l;
    if (!l) continue;
    for (int k = 0; k < l->n; k++)
      if (key_eq(&l->c[k].p.id, &q->id)) l->c[k].st = FAILED;
    step(d, l);
  }
  for (int i = 0; i < d->nstore;)
    if (d->store[i].exp <= now) d->store[i] = d->store[--d->nstore]; else i++;
  if (now >= d->next_secret) {
    d->next_secret = now + 300000;
    memcpy(d->secret[1], d->secret[0], 32);
    rnd(d->secret[0], 32);
  }
  int size = dht_size(d);
  if (now >= d->next_boot && size < K) {
    d->next_boot = now + (size ? 30000 : 1500);
    for (int i = 0; i < d->nboot; i++) send_query(d, "ping", &d->boot[i], NULL, NULL, NULL, NULL);
  }
  if (now >= d->next_refresh && size) {
    d->next_refresh = now + (size < K ? 10000 : 60000);
    dht_lookup(d, &d->me->pk, false, ignore, NULL); // learn our neighbourhood
    for (int b = 0; b < 256; b++)
      for (int i = 0; i < K; i++) {
        contact *c = &d->table[b][i];
        if (c->seen && now - c->seen > 120000) send_query(d, "ping", &c->p.a, &c->p.id, NULL, NULL, NULL);
      }
  }
}
