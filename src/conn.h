// One encrypted TCP connection between two agents.
//
//   dialer                                      listener
//     | -- HELLO      magic, ephemeral key ------> |      (like SYN)
//     | <- HELLO-ACK  magic, ephemeral key ------- |      (like SYN-ACK)
//     |    + sealed { listener key, signature }    |
//     | -- ACK  sealed { dialer key, signature } -> |     (like ACK)
//     | <========= sealed messages ==============> |
//
// The dialer checks the listener's key before it shows its own identity.
#ifndef CONN_H
#define CONN_H
#include "monocypher.h"
#include "util.h"

#define MAX_FRAME (1024 * 1024)

typedef struct { key32 sid; bool sent, got, has, offer; int64_t offered; } membership;
typedef struct { key32 sid, id; } want;

typedef struct conn {
  int fd;
  uint64_t serial;          // unique in this process; safe to keep after the connection closes
  bool dialer, pinned;      // pinned: `peer` was known before the handshake
  bool guest;               // the peer is a short command, not a node
  bool keep;                // do not close when idle
  uint64_t via;             // 0: TCP. Else: the serial of the connection to the relay
  int64_t link;             // the number of this link on that connection
  enum { CONNECTING, WAIT_HELLO, WAIT_IDENT, READY } st;
  const char *dead;         // reason, when the connection must close
  addr a;
  key32 peer;
  char name[NAME_MAX_LEN + 1];
  uint16_t port;            // the peer's listening port, or 0
  int64_t born, heard, said, active;
  buf in, out, queue;
  size_t out_at;
  uint8_t esk[32], epk[32], h[64];
  crypto_aead_ctx tx, rx;
  // protocol state, used by node.c
  membership *m;
  int nm;
  want *wants;
  int nwants, bad;
  int64_t next_have;
} conn;

typedef struct {
  const ident *me;
  const char *name;
  uint16_t port;
  bool guest;
  uint8_t run[8];           // random for each process: detects a connection to ourselves
  void *ctx;
  void (*ready)(void *ctx, conn *c);
  void (*message)(void *ctx, conn *c, slice m);
} conn_env;

conn *conn_new(int fd, bool dialer, const addr *a, const key32 *expect);
void conn_free(conn *c);
short conn_events(const conn *c);
void conn_io(conn *c, const conn_env *e, short revents);
void conn_send(conn *c, buf *msg);     // takes the contents of msg
void conn_flush(conn *c);
// A link through a relay has no socket. The relay sees only encrypted bytes.
conn *conn_link(uint64_t via, int64_t link, bool dialer, const key32 *expect);
void conn_feed(conn *c, const conn_env *e, slice bytes);
#endif
