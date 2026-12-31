#include "swarm.h"
#include <stdlib.h>
#include <string.h>

#define DOM_JOB "agentswarm/1 job"
#define DOM_ITEM "agentswarm/1 item"

swarm *swarm_new(const key32 *id) {
  swarm *s = xmalloc(sizeof *s);
  s->id = *id;
  return s;
}

static void item_free(item *it) {
  if (!it) return;
  buf_free(&it->raw);
  free(it);
}

static void job_clear(swarm *s) {
  for (int i = 0; i < s->npieces; i++) {
    free(s->pieces[i].name);
    free(s->pieces[i].skill);
    free(s->pieces[i].needs);
    free(s->pieces[i].votes);
  }
  free(s->pieces);
  free(s->members);
  free(s->title);
  buf_free(&s->raw);
  s->pieces = NULL;
  s->members = NULL;
  s->title = NULL;
  s->npieces = s->nmembers = 0;
}

void swarm_free(swarm *s) {
  if (!s) return;
  for (int i = 0; i < s->nitems; i++) item_free(s->items[i]);
  free(s->items);
  free(s->strikes);
  job_clear(s);
  free(s);
}

// --- objects ---
void make_job(const ident *me, const job_def *d, int64_t now, buf *raw) {
  buf p = {0};
  buf_c(&p, 'd');
  put_ki(&p, "exp", now + d->ttl_s * 1000);
  put_ki(&p, "lease", d->lease_s);
  if (!d->open) {                                   // no member list means: open to all agents
    put_str(&p, "members", 7);
    buf_c(&p, 'l');
    for (int i = 0; i < d->nmembers; i++) put_str(&p, d->members[i].b, 32);
    buf_c(&p, 'e');
  }
  put_str(&p, "pieces", 6);
  buf_c(&p, 'l');
  for (int i = 0; i < d->npieces; i++) {
    const piece_def *q = &d->pieces[i];
    buf_c(&p, 'd');
    put_kz(&p, "in", q->in);
    put_kz(&p, "name", q->name);
    put_str(&p, "needs", 5);
    buf_c(&p, 'l');
    for (int k = 0; k < q->nneeds; k++) put_int(&p, q->needs[k]);
    buf_c(&p, 'e');
    put_kz(&p, "skill", q->skill);
    buf_c(&p, 'e');
  }
  buf_c(&p, 'e');
  put_ki(&p, "quorum", d->quorum);
  put_kz(&p, "title", d->title);
  put_ki(&p, "ts", now);
  buf_c(&p, 'e');
  seal(me, DOM_JOB, bsl(&p), raw);
  buf_free(&p);
}

void make_claim(const swarm *s, const ident *me, int piece, bool active, int64_t now, buf *raw) {
  buf p = {0};
  buf_c(&p, 'd');
  put_ki(&p, "i", piece);
  put_ki(&p, "ok", active);
  put_ks(&p, "s", s->id.b, 32);
  put_ki(&p, "ts", now);
  buf_c(&p, 'e');
  seal(me, DOM_ITEM, bsl(&p), raw);
  buf_free(&p);
}

void make_result(const swarm *s, const ident *me, int piece, bool ok, slice out, int64_t now, buf *raw) {
  buf p = {0};
  buf_c(&p, 'd');
  put_ki(&p, "i", piece);
  put_ki(&p, "ok", ok);
  put_ks(&p, "out", out.p, out.n);
  put_ks(&p, "s", s->id.b, 32);
  put_ki(&p, "ts", now);
  buf_c(&p, 'e');
  seal(me, DOM_ITEM, bsl(&p), raw);
  buf_free(&p);
}

// --- job ---
static const char *parse_piece(swarm *s, slice d, piece *q, int index) {
  slice name, skill, v;
  if (!get_str(d, "in", &q->in) || !get_str(d, "name", &name) || !get_str(d, "skill", &skill))
    return "incomplete piece";
  if (!name_ok(name) || !name_ok(skill)) return "bad piece name or skill name";
  q->name = sl_dup(name);
  q->skill = sl_dup(skill);
  for (int i = 0; i < index; i++)
    if (!strcmp(s->pieces[i].name, q->name)) return "two pieces have the same name";
  slice it = be_get(d, "needs");
  if (!it.p || *it.p != 'l') return "bad needs list";
  for (it = be_items(it); be_next(&it, &v);) {
    int64_t n;
    // A piece can only need earlier pieces. Thus a cycle is impossible.
    if (!be_int(v, &n) || n < 0 || n >= index || q->nneeds == MAX_NEEDS) return "bad needs list";
    *PUSH(q->needs, q->nneeds) = (int)n;
    s->pieces[n].needed = true;
  }
  return NULL;
}

static const char *parse_job(swarm *s, int64_t now) {
  slice p, title, v, it;
  int64_t quorum, lease;
  if (!unseal(bsl(&s->raw), DOM_JOB, &s->owner, &p)) return "bad signature or format";
  if (!get_int(p, "ts", &s->ts) || !get_int(p, "exp", &s->exp) || !get_int(p, "lease", &lease) ||
      !get_int(p, "quorum", &quorum) || !get_str(p, "title", &title))
    return "incomplete job";
  if (s->ts < 0 || s->ts > now + CLOCK_SKEW) return "the job is from the future: check the clocks";
  if (s->exp <= now) return "the job is expired";
  if (lease < 1 || lease > 86400 || quorum < 1 || quorum > MAX_VOTES) return "bad lease or quorum";
  s->lease = lease * 1000;
  s->quorum = (int)quorum;
  s->title = sl_dup(sl(title.p, title.n < 200 ? title.n : 200));
  for (char *c = s->title; *c; c++)
    if ((uint8_t)*c < 32 || *c == 127) *c = ' ';    // no terminal control codes in logs
  v = be_get(p, "members");
  s->open = !v.p;
  if (v.p && *v.p != 'l') return "bad member list";
  for (it = be_items(v); be_next(&it, &v);) {
    slice k;
    if (!be_str(v, &k) || k.n != 32) return "bad member list";
    memcpy(PUSH(s->members, s->nmembers)->b, k.p, 32);
  }
  for (it = be_items(be_get(p, "pieces")); be_next(&it, &v);) {
    if (s->npieces == MAX_PIECES) return "too many pieces";
    piece *q = PUSH(s->pieces, s->npieces);
    const char *err = parse_piece(s, v, q, s->npieces - 1);
    if (err) return err;
  }
  return s->npieces ? NULL : "the job has no pieces";
}

const char *swarm_load(swarm *s, slice raw, int64_t now) {
  if (s->have_job) return NULL;
  if (raw.n > MAX_JOB) return "the job is too large";
  key32 id = hash32(raw);
  if (!key_eq(&id, &s->id)) return "the job does not match the swarm id";
  buf_add(&s->raw, raw.p, raw.n);
  const char *err = parse_job(s, now);
  if (err) job_clear(s);
  s->have_job = !err;
  return err;
}

bool swarm_member(const swarm *s, const key32 *who) {
  if (!s->have_job) return false;
  if (s->open || key_eq(who, &s->owner)) return true;
  for (int i = 0; i < s->nmembers; i++)
    if (key_eq(who, &s->members[i])) return true;
  return false;
}

bool swarm_done(const swarm *s) { return s->have_job && s->ndone == s->npieces; }

// --- items ---
static int item_pos(const swarm *s, const key32 *id, bool *found) {
  int lo = 0, hi = s->nitems;
  while (lo < hi) {
    int mid = (lo + hi) / 2, c = key_cmp(&s->items[mid]->id, id);
    if (c == 0) { *found = true; return mid; }
    if (c < 0) lo = mid + 1; else hi = mid;
  }
  *found = false;
  return lo;
}
const item *swarm_find(const swarm *s, const key32 *id) {
  bool found;
  int at = item_pos(s, id, &found);
  return found ? s->items[at] : NULL;
}
static void item_insert(swarm *s, item *it) {
  bool found;
  int at = item_pos(s, &it->id, &found);
  PUSH(s->items, s->nitems);
  memmove(&s->items[at + 1], &s->items[at], (size_t)(s->nitems - 1 - at) * sizeof *s->items);
  s->items[at] = it;
}
static void item_remove(swarm *s, item *it) {
  if (!it) return;
  bool found;
  int at = item_pos(s, &it->id, &found);
  if (found) {
    memmove(&s->items[at], &s->items[at + 1], (size_t)(s->nitems - 1 - at) * sizeof *s->items);
    s->nitems--;
  }
  item_free(it);
}

static vote *vote_of(const piece *q, const key32 *who) {
  for (int i = 0; i < q->nvotes; i++)
    if (key_eq(&q->votes[i].who, who)) return &q->votes[i];
  return NULL;
}
static int strikes_of(const swarm *s, const key32 *who) {
  for (int i = 0; i < s->nstrikes; i++)
    if (key_eq(&s->strikes[i].who, who)) return s->strikes[i].n;
  return 0;
}
static bool live(const swarm *s, const vote *v, int64_t now) {
  return v->claim && v->claim->ok && !v->result && v->claim->ts + s->lease > now &&
         strikes_of(s, &v->who) < MAX_STRIKES;
}
static int live_claims(const swarm *s, const key32 *who, int64_t now) {
  int n = 0;
  for (int i = 0; i < s->npieces; i++) {
    const vote *v = vote_of(&s->pieces[i], who);
    n += v && live(s, v, now);
  }
  return n;
}
// Number of workers that support the most common successful output.
static int support(const piece *q) {
  int best = 0;
  for (int i = 0; i < q->nvotes; i++) {
    const item *a = q->votes[i].result;
    int n = 0;
    for (int k = 0; a && a->ok && k < q->nvotes; k++) {
      const item *b = q->votes[k].result;
      n += b && b->ok && key_eq(&a->out_hash, &b->out_hash);
    }
    if (n > best) best = n;
  }
  return best;
}

// Earlier wins; the id decides a tie. All agents use the same order.
static bool before(const item *a, const item *b) {
  return a->ts != b->ts ? a->ts < b->ts : key_cmp(&a->id, &b->id) < 0;
}

static void decide(swarm *s, piece *q) {
  const item *best = NULL;
  int best_n = 0;
  for (int i = 0; i < q->nvotes; i++) {
    const item *a = q->votes[i].result;
    if (!a || !a->ok) continue;
    int n = 0;
    for (int k = 0; k < q->nvotes; k++) {
      const item *b = q->votes[k].result;
      n += b && b->ok && key_eq(&a->out_hash, &b->out_hash);
    }
    if (n >= s->quorum && (!best || n > best_n || (n == best_n && before(a, best)))) best = a, best_n = n;
  }
  s->ndone += (best != NULL) - (q->done != NULL);
  q->done = best;
}

add_result swarm_add(swarm *s, slice raw, int64_t now, const item **added) {
  if (added) *added = NULL;
  if (!s->have_job || raw.n > MAX_OUTPUT + 1024) return ADD_BAD;
  key32 id = hash32(raw), by, sid;
  if (swarm_find(s, &id)) return ADD_OLD;
  slice p, out = {0};
  int64_t i, ok, ts;
  if (!unseal(raw, DOM_ITEM, &by, &p) || !get_key(p, "s", &sid) || !key_eq(&sid, &s->id) ||
      !get_int(p, "i", &i) || i < 0 || i >= s->npieces || !get_int(p, "ok", &ok) || ok < 0 || ok > 1 ||
      !get_int(p, "ts", &ts) || ts < 0 || ts > now + CLOCK_SKEW || !swarm_member(s, &by))
    return ADD_BAD;
  bool is_result = get_str(p, "out", &out);
  if (is_result && out.n > MAX_OUTPUT) return ADD_BAD;

  piece *q = &s->pieces[i];
  vote *v = vote_of(q, &by);
  item *old = v ? (is_result ? v->result : v->claim) : NULL;
  item cand = {.id = id, .ts = ts, .ok = ok};
  if (is_result) {
    // One result per worker and piece: a success beats an error, then the earlier one wins.
    if (old && (old->ok != cand.ok ? old->ok : before(old, &cand))) return ADD_OLD;
  } else {
    if (ts + s->lease <= now) return ADD_OLD;       // expired
    if (old && !before(old, &cand)) return ADD_OLD; // the newest claim wins
    if (ok && live_claims(s, &by, now) >= MAX_LIVE_CLAIMS) return ADD_OLD;
  }
  if (!v) {
    if (q->nvotes == MAX_VOTES) return ADD_OLD;
    v = PUSH(q->votes, q->nvotes);
    *v = (vote){.who = by};
  }

  item *it = xmalloc(sizeof *it);
  *it = (item){.id = id, .by = by, .is_result = is_result, .ok = ok, .piece = (int)i, .ts = ts};
  buf_add(&it->raw, raw.p, raw.n);
  if (is_result) {
    it->out = sl(it->raw.p + (out.p - raw.p), out.n);
    it->out_hash = hash32(it->out);
    v->result = it;
  } else {
    v->claim = it;
  }
  decide(s, q);                                     // before `old` is freed: q->done may point to it
  item_remove(s, old);
  item_insert(s, it);
  if (added) *added = it;
  return ADD_NEW;
}

void swarm_expire(swarm *s, int64_t now) {
  for (int i = 0; i < s->npieces; i++)
    for (int k = 0; k < s->pieces[i].nvotes; k++) {
      vote *v = &s->pieces[i].votes[k];
      if (!v->claim || v->claim->ts + s->lease > now) continue;
      if (v->claim->ok && !v->result && !s->pieces[i].done) {  // the worker did not deliver
        int j = 0;
        while (j < s->nstrikes && !key_eq(&s->strikes[j].who, &v->who)) j++;
        if (j == s->nstrikes) *PUSH(s->strikes, s->nstrikes) = (strike){.who = v->who};
        s->strikes[j].n++;
      }
      item_remove(s, v->claim);
      v->claim = NULL;
    }
}

int swarm_pick(const swarm *s, const key32 *me, int64_t now, skill_fn has, void *ctx) {
  int best = -1, best_n = 0, ties = 0;
  if (!s->have_job || strikes_of(s, me) >= MAX_STRIKES || live_claims(s, me, now) >= MAX_LIVE_CLAIMS)
    return -1;
  for (int i = 0; i < s->npieces; i++) {
    const piece *q = &s->pieces[i];
    if (q->done || !has(ctx, q->skill)) continue;
    bool ready = true;
    for (int k = 0; k < q->nneeds; k++) ready &= s->pieces[q->needs[k]].done != NULL;
    const vote *mine = vote_of(q, me);
    if (!ready || (mine && (mine->result || live(s, mine, now)))) continue;
    int n = support(q);
    for (int k = 0; k < q->nvotes; k++) n += live(s, &q->votes[k], now);
    if (n >= s->quorum) continue;                   // enough workers are on it
    if (best >= 0 && n > best_n) continue;
    if (best < 0 || n < best_n) ties = 0;
    if (rnd_u32((uint32_t)++ties) == 0) best = i;   // random choice between equals
    best_n = n;
  }
  return best;
}

bool swarm_claim_wins(const swarm *s, const key32 *me, int piece_no, int64_t now) {
  const piece *q = &s->pieces[piece_no];
  const vote *mine = vote_of(q, me);
  if (q->done || !mine || !live(s, mine, now)) return false;
  int rank = support(q);
  for (int k = 0; k < q->nvotes; k++) {
    const vote *v = &q->votes[k];
    rank += v != mine && live(s, v, now) && before(v->claim, mine->claim);
  }
  return rank < s->quorum;
}

int64_t swarm_claim_ends(const swarm *s, const key32 *me, int piece_no) {
  const vote *mine = vote_of(&s->pieces[piece_no], me);
  return mine && mine->claim ? mine->claim->ts + s->lease : 0;
}

void swarm_input(const swarm *s, int piece_no, buf *out) {
  const piece *q = &s->pieces[piece_no];
  buf_add(out, q->in.p, q->in.n);
  for (int k = 0; k < q->nneeds; k++) {
    const piece *d = &s->pieces[q->needs[k]];
    buf_str(out, "\n\n=== result: ");
    buf_str(out, d->name);
    buf_str(out, " ===\n");
    if (d->done) buf_add(out, d->done->out.p, d->done->out.n);
  }
}
