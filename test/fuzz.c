// libFuzzer target: everything that a remote agent can send after the handshake.
// The first byte selects the target. 32 'S' bytes become a real swarm id, 32 'K' bytes the key of the node.
#include "../src/node.c"

static node *n;
static key32 sid;
static buf job;

static void nothing(void *c, const addr *a, slice s) { (void)c; (void)a; (void)s; }

static void new_node(void) {
  static keyring k;
  static char dir[] = "/tmp/swarm-fuzz-XXXXXX";
  if (!k.dir[0]) {
    if (!mkdtemp(dir)) abort();
    log_level = -1;
    keys_open(&k, dir);
    keys_allow(&k, &k.me.pk, true, "all", NULL);    // allow all, so that the fuzzer gets further
  }
  if (n) node_free(n);
  team_update(k.dir, &k.me, "t", "127.0.0.1:1", NULL, NULL, false);
  keys_reload(&k);
  n = node_new(&(node_opts){.keys = &k, .name = "fuzz", .no_listen = true, .seed = true});
  piece_def p[2] = {{.name = "a", .skill = "x", .in = "i"}, {.name = "b", .skill = "x", .in = "i", .needs = {0}, .nneeds = 1}};
  swarm *s = node_publish(n, &(job_def){.title = "t", .lease_s = 60, .ttl_s = 86400, .quorum = 1, .open = true, .pieces = p, .npieces = 2});
  sid = s->id;
  buf_free(&job);
  buf_add(&job, s->raw.p, s->raw.n);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  static int rounds;
  if (!n || ++rounds % 5000 == 0) new_node();
  if (size < 2) return 0;
  uint8_t mode = data[0] % 6;
  buf in = {0}, raw = {0};
  buf_add(&in, data + 1, size - 1);
  static const char mark[] = "SSSSSSSSSSSSSSSSSSSSSSSSSSSSSSSS";
  for (size_t i = 0; i + 32 <= in.n; i++)
    if (!memcmp(in.p + i, mark, 32)) memcpy(in.p + i, sid.b, 32), i += 31;
    else if (!memcmp(in.p + i, "KKKKKKKKKKKKKKKKKKKKKKKKKKKKKKKK", 32)) memcpy(in.p + i, n->k->me.pk.b, 32), i += 31;
  slice s = bsl(&in);
  addr from;
  addr_parse("10.0.0.9:7400", &from);
  int64_t now = wall_ms();
  if (mode == 0) {                                  // raw bytes to each parser
    key32 who;
    slice p;
    if (be_valid(s)) {
      be_get(s, "a");
      for (slice it = be_items(s), e; be_next(&it, &e);) {}
    }
    unseal(s, "x", &who, &p);
    dht_packet(n->d, &from, s);
  } else if (mode == 1) {                           // a signed job
    seal(&n->k->me, "agentswarm/1 job", s, &raw);
    key32 id = hash32(bsl(&raw));
    swarm *w = swarm_new(&id);
    if (!swarm_load(w, bsl(&raw), now)) {
      swarm_pick(w, &n->k->me.pk, now, can_do, &(run_ctx){n, n->sws[0]});
      for (int i = 0; i < w->npieces; i++) {
        buf t = {0};
        swarm_input(w, i, &t);
        buf_free(&t);
      }
    }
    swarm_free(w);
  } else if (mode == 2) {                           // a signed claim or result
    const item *it;
    sw *x = find_sw(n, &sid);
    seal(&n->k->me, "agentswarm/1 item", s, &raw);
    if (x) swarm_add(x->s, bsl(&raw), now, &it), swarm_expire(x->s, now + (int64_t)rnd_u32(120000));
  } else if (mode == 3) {                           // a signed DHT packet, padded like a query
    if (be_valid(s) && *s.p == 'd') {
      in.n--;
      if (!be_get(s, "z").p) {
        static const uint8_t pad[512];
        put_ks(&in, "z", pad, 512);
      }
      buf_c(&in, 'e');
      seal(&n->k->me, "agentswarm/1 dht", bsl(&in), &raw);
      dht_packet(n->d, &from, bsl(&raw));
      dht_tick(n->d);
    }
  } else if (be_valid(s) && *s.p == 'd') {          // messages on an open connection
    static uint64_t other;
    if (mode == 5) {                                // another connection of a teammate: the target of links
      conn *t = conn_new(-1, false, &from, &n->k->me.pk);
      static const uint8_t none[32];
      crypto_aead_init_x(&t->tx, none, none);
      t->st = READY;
      other = t->serial;
      *PUSH(n->c, n->nc) = t;
    }
    int fd[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fd)) abort();
    nonblock(fd[0]);
    conn *c = conn_new(fd[0], mode == 4, &from, &n->k->me.pk);
    static const uint8_t zero[32];
    crypto_aead_init_x(&c->tx, zero, zero);
    c->st = READY;
    *PUSH(n->c, n->nc) = c;
    if (mode == 5) {                                // first join the swarm
      buf j = open_msg();
      put_ks(&j, "s", sid.b, 32);
      put_kz(&j, "t", "join");
      put_ki(&j, "v", 1);
      buf_c(&j, 'e');
      on_message(n, c, bsl(&j));
      buf_free(&j);
    }
    on_message(n, c, s);
    on_message(n, c, s);                            // the second time, a link of the first message exists
    pump(n, c);
    for (int i = 0; i < n->nc; i++) if (n->c[i]->via) carry(n, n->c[i]);
    (void)other;
    for (int i = 0; i < n->nc; i++) n->c[i]->dead = "end";
    sweep(n);
    if (n->nrelays) abort();                        // no relay can stay without its connections
    while (n->nserves) {
      buf_free(&n->serves[--n->nserves].input);
      free(n->serves[n->nserves].skill);
    }
    close(fd[1]);
  }
  buf_free(&in);
  buf_free(&raw);
  return 0;
}
