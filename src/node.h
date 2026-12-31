// A running agent: event loop, peer protocol, and worker.
#ifndef NODE_H
#define NODE_H
#include "dht.h"
#include "keys.h"
#include "swarm.h"

typedef struct {
  keyring *keys;
  const char *name;
  addr listen;
  bool no_listen;           // for an agent behind NAT: it only makes outgoing connections
  bool guest;               // short-lived command, not a DHT node
  bool seed;                // also keep jobs that this agent has no skill for
  bool hide;                // do not announce skills
  const char *advertise;    // public IP address, when detection is wrong
  int slots;                // tasks at the same time
} node_opts;

typedef struct node node;

node *node_new(const node_opts *o);
void node_free(node *n);
void node_skill(node *n, const char *name, const char *command);   // command NULL: use the inbox
void node_peer(node *n, const addr *a, const key32 *id);   // first contact; id may be NULL
// Run until `until` returns true. False: time limit (ms, 0 = none) or a stop signal.
bool node_run(node *n, bool (*until)(void *), void *ctx, int64_t limit);
bool node_stopped(const node *n);
void node_address(node *n, addr *out);              // the address that other agents can dial
uint16_t node_port(const node *n);
int node_contacts(const node *n);

swarm *node_publish(node *n, const job_def *d);
swarm *node_join(node *n, const key32 *id, const addr *from, int nfrom);
int node_holders(node *n, const key32 *id, addr *out, int max, int *count);  // peers that hold the job
const char *node_refused(node *n, const key32 *id); // reason, when a peer refused our join

typedef void (*found_fn)(void *ctx, const peer *p, int n);
void node_find(node *n, const char *skill, found_fn f, void *ctx);

// A direct call to one agent. skill NULL: only connect and ask for access.
typedef struct call {
  enum { CALL_BUSY, CALL_OK, CALL_FAILED } st;
  key32 who, by;            // target; the agent that answered
  bool any;                 // any trusted agent with this skill
  bool allowed;             // the peer allows us
  char *secret;             // enter a team with this invitation
  char *skill, *skills;     // request; the skills that the peer told us
  buf input, output;
  char err[256], name[NAME_MAX_LEN + 1];
  int64_t number, limit, next_look;
  uint64_t conn;
  peer *cands;
  int ncands, at, looks;
  bool looking;
} call;
call *node_enter(node *n, const key32 *owner, const addr *hub, const char *secret, int64_t limit);
call *node_call(node *n, const key32 *who, const addr *hint, const char *skill, slice input, int64_t limit);
#endif
