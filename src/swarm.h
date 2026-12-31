// Swarm state: one job, its pieces, and the signed claims and results of all workers.
// This module has no I/O. Every agent that holds the same items computes the same state.
#ifndef SWARM_H
#define SWARM_H
#include "util.h"

#define MAX_JOB (900 * 1024)
#define MAX_OUTPUT (256 * 1024)
#define MAX_PIECES 1024
#define MAX_NEEDS 64
#define MAX_VOTES 32        // workers per piece
#define MAX_LIVE_CLAIMS 8   // per worker, per swarm
#define MAX_STRIKES 3       // expired claims before a worker's claims are ignored
#define CLOCK_SKEW 60000    // ms

typedef struct item {
  key32 id, by;
  buf raw;                  // the sealed object, exactly as signed
  bool is_result, ok;       // ok: claim is active / result is a success
  int piece;
  int64_t ts;
  slice out;                // result text, inside raw
  key32 out_hash;
} item;

typedef struct { key32 who; item *claim, *result; } vote;

typedef struct {
  char *name, *skill;
  slice in;
  int *needs, nneeds;
  bool needed;              // another piece uses this result
  vote *votes;
  int nvotes;
  const item *done;         // accepted result
} piece;

typedef struct { key32 who; int n; } strike;

typedef struct swarm {
  key32 id, owner;
  bool have_job, open;
  buf raw;
  char *title;
  int64_t ts, exp, lease;   // ms
  int quorum;
  key32 *members;
  int nmembers;
  piece *pieces;
  int npieces, ndone;
  item **items;             // sorted by id
  int nitems;
  strike *strikes;
  int nstrikes;
} swarm;

typedef struct { char *name, *skill, *in; int needs[MAX_NEEDS], nneeds; } piece_def;
typedef struct {
  const char *title;
  int64_t lease_s, ttl_s;
  int quorum;
  bool open;
  const key32 *members;
  int nmembers;
  const piece_def *pieces;
  int npieces;
} job_def;

typedef enum { ADD_NEW, ADD_OLD, ADD_BAD } add_result;
typedef bool (*skill_fn)(void *ctx, const char *skill);

swarm *swarm_new(const key32 *id);
void swarm_free(swarm *s);
// Check a job against the swarm id (its hash) and load it. Returns NULL or the reason.
const char *swarm_load(swarm *s, slice raw, int64_t now);
bool swarm_member(const swarm *s, const key32 *who);
bool swarm_done(const swarm *s);
const item *swarm_find(const swarm *s, const key32 *id);

void make_job(const ident *me, const job_def *d, int64_t now, buf *raw);
void make_claim(const swarm *s, const ident *me, int piece, bool active, int64_t now, buf *raw);
void make_result(const swarm *s, const ident *me, int piece, bool ok, slice out, int64_t now, buf *raw);

add_result swarm_add(swarm *s, slice raw, int64_t now, const item **added);
void swarm_expire(swarm *s, int64_t now);
// Choose the least-served piece that this worker can start now, or -1.
int swarm_pick(const swarm *s, const key32 *me, int64_t now, skill_fn has, void *ctx);
// After the settle time: does this worker's claim win?
bool swarm_claim_wins(const swarm *s, const key32 *me, int piece, int64_t now);
int64_t swarm_claim_ends(const swarm *s, const key32 *me, int piece);
// The text a worker receives: the piece input, then the results it needs.
void swarm_input(const swarm *s, int piece, buf *out);
#endif
