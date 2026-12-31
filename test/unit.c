// Unit tests for bencode, sealed objects and the swarm logic.
#include "../src/swarm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks;
#define OK(c) do { checks++; if (!(c)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static bool valid(const char *z) { return be_valid(sl(z, strlen(z))); }
static ident who(uint8_t n) { uint8_t seed[32] = {n, 7}; ident i; ident_from_seed(&i, seed); return i; }
static bool any_skill(void *c, const char *s) { (void)c; (void)s; return true; }
static bool only(void *c, const char *s) { return !strcmp(c, s); }

static void test_bencode(void) {
  const char *good[] = {"i0e", "i-7e", "0:", "3:abc", "le", "de", "d1:ai1e1:bl1:xee", "i9223372036854775799e"};
  const char *bad[] = {"", "i-0e", "i01e", "ie", "i1", "03:abc", "4:abc", "l", "d1:a", "d1:bi1e1:ai1ee",
                       "d1:ai1e1:ai1ee", "di1ei1ee", "i0ei0e", "lllllllllleeeeeeeeee", "99999999999999999999:"};
  for (int i = 0; i < COUNT(good); i++) OK(valid(good[i]));
  for (int i = 0; i < COUNT(bad); i++) OK(!valid(bad[i]));
  slice d = sl("d1:ai-5e2:abl1:x1:yee", 21), v, it;
  int64_t n;
  OK(be_valid(d) && get_int(d, "a", &n) && n == -5 && !be_get(d, "b").p);
  int c = 0;
  for (it = be_items(be_get(d, "ab")); be_next(&it, &v);) c++;
  OK(c == 2);
}

static void test_text(void) {
  OK(name_ok(sl("a.b-c_9", 7)) && !name_ok(sl("../x", 4)) && !name_ok(sl(".x", 2)) && !name_ok(sl("", 0)));
  OK(!name_ok(sl("a/b", 3)) && !name_ok(sl("-rf", 3)));
  addr a, lo, pub;
  OK(addr_parse("10.1.2.3:99", &a) && !strcmp(addr_str(&a), "10.1.2.3:99"));
  OK(addr_parse("127.0.0.1:5", &lo) && addr_parse("8.8.8.8:5", &pub));
  OK(!addr_parse("1.2.3.4", &a) && !addr_parse("1.2.3.4:70000", &a));
  OK(!addr_usable(&lo, &pub) && addr_usable(&lo, &lo) && addr_usable(&lo, NULL));
  OK(addr_parse("169.254.169.254:80", &a) && !addr_usable(&a, NULL));
}

static void test_seal(void) {
  // RFC 8032 test 1: proves that the keys are standard Ed25519 keys.
  key32 seed, pub;
  key_parse("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60", 64, &seed);
  key_parse("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", 64, &pub);
  ident t;
  ident_from_seed(&t, seed.b);
  OK(key_eq(&t.pk, &pub));
  ident a = who(1);
  buf raw = {0};
  seal(&a, "one", sl("d1:xi1ee", 8), &raw);
  key32 by;
  slice p;
  OK(unseal(bsl(&raw), "one", &by, &p) && key_eq(&by, &a.pk) && p.n == 8);
  OK(!unseal(bsl(&raw), "two", &by, &p));           // a signature is valid for one purpose only
  for (size_t i = 0; i < raw.n; i++) {              // every changed bit is detected
    raw.p[i] ^= 1;
    OK(!unseal(bsl(&raw), "one", &by, &p));
    raw.p[i] ^= 1;
  }
  buf_free(&raw);
}

static int64_t T = 1000000000;
static swarm *job(const ident *owner, int quorum, bool open, const key32 *mem, int nmem, buf *raw) {
  piece_def p[3] = {{.name = "a", .skill = "x", .in = "one"}, {.name = "b", .skill = "x", .in = "two"},
                    {.name = "c", .skill = "y", .in = "join", .needs = {0, 1}, .nneeds = 2}};
  job_def d = {.title = "t\033[31m", .lease_s = 10, .ttl_s = 1000, .quorum = quorum, .open = open,
               .members = mem, .nmembers = nmem, .pieces = p, .npieces = 3};
  make_job(owner, &d, T, raw);
  key32 id = hash32(bsl(raw));
  swarm *s = swarm_new(&id);
  OK(swarm_load(s, bsl(raw), T) == NULL);
  return s;
}
static add_result claim(swarm *s, const ident *w, int i, bool on, int64_t t, int64_t now) {
  buf r = {0};
  make_claim(s, w, i, on, t, &r);
  add_result a = swarm_add(s, bsl(&r), now, NULL);
  buf_free(&r);
  return a;
}
static add_result result(swarm *s, const ident *w, int i, bool ok, const char *z, int64_t t) {
  buf r = {0};
  make_result(s, w, i, ok, sl(z, strlen(z)), t, &r);
  add_result a = swarm_add(s, bsl(&r), t, NULL);
  buf_free(&r);
  return a;
}

static void test_job_flow(void) {
  ident o = who(1), a = who(2), b = who(3), x = who(9);
  key32 mem[2] = {a.pk, b.pk};
  buf raw = {0};
  swarm *s = job(&o, 1, false, mem, 2, &raw);
  OK(!strchr(s->title, '\033'));
  OK(swarm_member(s, &o.pk) && swarm_member(s, &a.pk) && !swarm_member(s, &x.pk));
  OK(result(s, &x, 0, true, "evil", T) == ADD_BAD);                // not a member

  int i = swarm_pick(s, &a.pk, T, any_skill, NULL);
  OK(i == 0 || i == 1);                                            // c must wait for a and b
  OK(swarm_pick(s, &a.pk, T, only, "y") == -1);
  OK(claim(s, &a, i, true, T, T) == ADD_NEW && swarm_claim_wins(s, &a.pk, i, T));
  int j = swarm_pick(s, &b.pk, T, any_skill, NULL);
  OK(j == 1 - i);                                                  // the other free piece
  OK(claim(s, &b, i, true, T + 1, T + 1) == ADD_NEW && !swarm_claim_wins(s, &b.pk, i, T + 1));
  OK(claim(s, &b, i, false, T + 2, T + 2) == ADD_NEW);             // b releases its claim
  OK(claim(s, &b, i, true, T + 1, T + 2) == ADD_OLD);              // an old claim cannot return
  // The lease of a ends. Then b can take the piece.
  swarm_expire(s, T + 10001);
  OK(s->nstrikes == 1 && swarm_claim_ends(s, &a.pk, i) == 0);
  OK(claim(s, &a, i, true, T, T + 10001) == ADD_OLD);
  OK(claim(s, &b, i, true, T + 10001, T + 10001) == ADD_NEW && swarm_claim_wins(s, &b.pk, i, T + 10001));
  OK(result(s, &b, i, false, "crash", T + 10002) == ADD_NEW && s->ndone == 0);
  OK(!swarm_claim_wins(s, &b.pk, i, T + 10002));
  OK(result(s, &a, i, true, "R1", T + 10003) == ADD_NEW && s->ndone == 1);
  OK(result(s, &a, 1 - i, true, "R2", T + 10004) == ADD_NEW && s->ndone == 2);
  OK(swarm_pick(s, &b.pk, T + 10004, only, "y") == 2);
  buf in = {0};
  swarm_input(s, 2, &in);
  OK(in.n > 4 && !memcmp(in.p, "join", 4) && memmem(in.p, in.n, "=== result: a ===\n", 18));
  OK(result(s, &b, 2, true, "final", T + 10005) == ADD_NEW && swarm_done(s));
  buf_free(&in);

  // A changed job does not match the id. An expired job is refused.
  swarm *s2 = swarm_new(&s->id);
  raw.p[raw.n / 2] ^= 1;
  OK(swarm_load(s2, bsl(&raw), T) != NULL && !s2->have_job);
  raw.p[raw.n / 2] ^= 1;
  OK(swarm_load(s2, bsl(&raw), T + 2000000) != NULL);
  OK(swarm_load(s2, bsl(&raw), T) == NULL);
  swarm_free(s2);
  swarm_free(s);
  buf_free(&raw);
}

static void test_strikes(void) {
  ident o = who(1), bad = who(4);
  buf raw = {0};
  swarm *s = job(&o, 1, true, NULL, 0, &raw);
  int64_t t = T;
  for (int k = 0; k < MAX_STRIKES; k++, t += 10001) {
    OK(claim(s, &bad, 0, true, t, t) == ADD_NEW && swarm_claim_wins(s, &bad.pk, 0, t));
    swarm_expire(s, t + 10000);
  }
  OK(claim(s, &bad, 0, true, t, t) == ADD_NEW && !swarm_claim_wins(s, &bad.pk, 0, t));
  OK(swarm_pick(s, &o.pk, t, only, "x") >= 0);                     // its claims no longer block others
  swarm_free(s);
  buf_free(&raw);
}

static void test_quorum(void) {
  ident o = who(1), a = who(2), b = who(3), c = who(4);
  buf raw = {0};
  swarm *s = job(&o, 2, true, NULL, 0, &raw);
  OK(result(s, &a, 0, true, "42", T) == ADD_NEW && !s->pieces[0].done);
  OK(result(s, &a, 0, true, "42", T + 1) == ADD_OLD);              // one vote for each worker
  OK(result(s, &b, 0, true, "41", T) == ADD_NEW && !s->pieces[0].done);
  OK(result(s, &c, 0, true, "42", T + 5) == ADD_NEW && s->pieces[0].done);
  OK(sl_eq(s->pieces[0].done->out, "42"));
  swarm_free(s);
  buf_free(&raw);
}

// Agents that receive the same items in different orders must agree on the outcome.
static void test_convergence(void) {
  ident o = who(1), w[5];
  for (int i = 0; i < 5; i++) w[i] = who((uint8_t)(10 + i));
  for (int round = 0; round < 60; round++) {
    buf raw = {0}, it[40] = {0};
    swarm *s = job(&o, 1 + round % 3, true, NULL, 0, &raw), *r[4];
    for (int i = 0; i < 40; i++) {
      const ident *me = &w[rnd_u32(5)];
      int64_t t = T + rnd_u32(20);
      char out[2] = {(char)('a' + rnd_u32(2)), 0};
      if (rnd_u32(3) == 0) make_claim(s, me, (int)rnd_u32(3), rnd_u32(2), t, &it[i]);
      else make_result(s, me, (int)rnd_u32(3), rnd_u32(4) > 0, sl(out, 1), t, &it[i]);
    }
    for (int k = 0; k < 4; k++) {
      r[k] = swarm_new(&s->id);
      OK(swarm_load(r[k], bsl(&raw), T) == NULL);
      int order[40];
      for (int i = 0; i < 40; i++) order[i] = i;
      for (int i = 39; i > 0; i--) {
        int j = (int)rnd_u32((uint32_t)i + 1), x = order[i];
        order[i] = order[j];
        order[j] = x;
      }
      for (int i = 0; i < 40; i++) OK(swarm_add(r[k], bsl(&it[order[i]]), T + 30, NULL) != ADD_BAD);
      OK(r[k]->nitems == r[0]->nitems && r[k]->ndone == r[0]->ndone);
      for (int i = 0; i < r[0]->nitems; i++) OK(key_eq(&r[k]->items[i]->id, &r[0]->items[i]->id));
      for (int i = 0; i < 3; i++) {
        const item *x = r[k]->pieces[i].done, *y = r[0]->pieces[i].done;
        OK(!x == !y && (!x || key_eq(&x->id, &y->id)));
      }
    }
    for (int k = 0; k < 4; k++) swarm_free(r[k]);
    for (int i = 0; i < 40; i++) buf_free(&it[i]);
    swarm_free(s);
    buf_free(&raw);
  }
}

int main(void) {
  test_bencode();
  test_text();
  test_seal();
  test_job_flow();
  test_strikes();
  test_quorum();
  test_convergence();
  printf("unit: %d checks passed\n", checks);
}
