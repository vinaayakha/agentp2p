#include "conn.h"
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0          // macOS; SIGPIPE is ignored in node_new()
#endif
#define MAGIC "ASWARM/1"
#define HELLO_LEN 40
#define MAX_OUT (32u * 1024 * 1024)
#define DOM_LISTENER "agentswarm/1 listener"
#define DOM_DIALER "agentswarm/1 dialer"

static uint64_t serials;

conn *conn_new(int fd, bool dialer, const addr *a, const key32 *expect) {
  conn *c = xmalloc(sizeof *c);
  c->fd = fd;
  c->serial = ++serials;
  c->dialer = dialer;
  c->a = *a;
  c->st = dialer ? CONNECTING : WAIT_HELLO;
  c->born = c->heard = c->said = c->active = mono_ms();
  if (expect) c->peer = *expect, c->pinned = true;
  return c;
}
void conn_free(conn *c) {
  if (c->fd >= 0) close(c->fd);
  buf_free(&c->in);
  buf_free(&c->out);
  buf_free(&c->queue);
  free(c->m);
  free(c->wants);
  crypto_wipe(c, sizeof *c);
  free(c);
}

short conn_events(const conn *c) {
  if (c->st == CONNECTING) return POLLOUT;
  return (short)(POLLIN | (c->out.n > c->out_at ? POLLOUT : 0));
}

void conn_flush(conn *c) {
  if (c->via) return;                               // node.c moves these bytes
  while (!c->dead && c->out_at < c->out.n) {
    ssize_t n = send(c->fd, c->out.p + c->out_at, c->out.n - c->out_at, MSG_NOSIGNAL);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno != EAGAIN && errno != EWOULDBLOCK) c->dead = "send error";
      break;
    }
    c->out_at += (size_t)n;
  }
  if (c->out_at == c->out.n) {
    c->out.n = c->out_at = 0;
  } else if (c->out_at > 1024 * 1024) {
    memmove(c->out.p, c->out.p + c->out_at, c->out.n - c->out_at);
    c->out.n -= c->out_at;
    c->out_at = 0;
  }
}

// --- frames: length (4, little-endian) | MAC (16) | ciphertext. The cipher changes its key
// after each frame, so a frame cannot be repeated, removed or moved.
static void frame_write(conn *c, const uint8_t *p, size_t n) {
  uint8_t head[20] = {(uint8_t)n, (uint8_t)(n >> 8), (uint8_t)(n >> 16), (uint8_t)(n >> 24)};
  size_t at = c->out.n;
  buf_add(&c->out, head, 20);
  buf_add(&c->out, p, n);
  uint8_t *f = c->out.p + at;
  crypto_aead_write(&c->tx, f + 20, f + 4, f, 4, f + 20, n);
  c->said = mono_ms();
}

void conn_send(conn *c, buf *m) {
  if (m->n > MAX_FRAME || c->out.n - c->out_at > MAX_OUT || c->queue.n > MAX_OUT) {
    c->dead = "send buffer is full";
  } else if (c->st == READY) {
    frame_write(c, m->p, m->n);
  } else {
    uint32_t n = (uint32_t)m->n;                    // keep it until the handshake is complete
    buf_add(&c->queue, &n, 4);
    buf_add(&c->queue, m->p, m->n);
  }
  buf_free(m);
}

// --- handshake ---
static void send_hello(conn *c) {
  rnd(c->esk, 32);
  crypto_x25519_public_key(c->epk, c->esk);
  buf_add(&c->out, MAGIC, 8);
  buf_add(&c->out, c->epk, 32);
}

static bool derive(conn *c, const uint8_t their[32]) {
  static const uint8_t zero[32], nonce[24];
  uint8_t shared[32], keys[64];
  crypto_blake2b_ctx h;
  crypto_x25519(shared, c->esk, their);
  crypto_wipe(c->esk, 32);
  if (!crypto_verify32(shared, zero)) return false; // low-order point
  crypto_blake2b_init(&h, 64);
  crypto_blake2b_update(&h, (const uint8_t *)MAGIC, 8);
  crypto_blake2b_update(&h, c->dialer ? c->epk : their, 32);
  crypto_blake2b_update(&h, c->dialer ? their : c->epk, 32);
  crypto_blake2b_final(&h, c->h);
  crypto_blake2b_keyed(keys, 64, shared, 32, c->h, 64);
  crypto_aead_init_x(c->dialer ? &c->tx : &c->rx, keys, nonce);
  crypto_aead_init_x(c->dialer ? &c->rx : &c->tx, keys + 32, nonce);
  crypto_wipe(shared, 32);
  crypto_wipe(keys, 64);
  return true;
}

// The dialer also signs the listener's key: the proof is valid for this listener only.
static slice proof_text(const conn *c, bool by_dialer, const key32 *listener, uint8_t t[96]) {
  memcpy(t, c->h, 64);
  memcpy(t + 64, listener->b, 32);
  return sl(t, by_dialer ? 96 : 64);
}

static void send_ident(conn *c, const conn_env *e) {
  uint8_t t[96], sig[64];
  buf m = {0};
  sign_msg(e->me, c->dialer ? DOM_DIALER : DOM_LISTENER, proof_text(c, c->dialer, &c->peer, t), sig);
  buf_c(&m, 'd');
  put_ki(&m, "g", e->guest);
  put_ks(&m, "k", e->me->pk.b, 32);
  put_kz(&m, "n", e->name);
  put_ki(&m, "p", e->port);
  put_ks(&m, "r", e->run, 8);
  put_ks(&m, "s", sig, 64);
  buf_c(&m, 'e');
  frame_write(c, m.p, m.n);
  buf_free(&m);
}

static const char *check_ident(conn *c, const conn_env *e, slice m) {
  key32 k;
  slice name, run, sig;
  int64_t port, guest = 0;
  uint8_t t[96];
  if (!be_valid(m) || !get_key(m, "k", &k) || !get_str(m, "n", &name) || !get_int(m, "p", &port) ||
      !get_str(m, "r", &run) || !get_str(m, "s", &sig) || sig.n != 64 || run.n != 8 || port < 0 || port > 65535)
    return "bad identity message";
  if (!verify_msg(&k, c->dialer ? DOM_LISTENER : DOM_DIALER, proof_text(c, !c->dialer, &e->me->pk, t), sig.p))
    return "bad signature";
  if (!memcmp(run.p, e->run, 8)) return "connected to self";
  if (c->pinned && !key_eq(&k, &c->peer)) return "KEY MISMATCH: a different agent is at this address";
  c->peer = k;
  c->port = (uint16_t)port;
  get_int(m, "g", &guest);
  c->guest = guest != 0;
  snprintf(c->name, sizeof c->name, "%.*s", name_ok(name) ? (int)name.n : 5, name_ok(name) ? (const char *)name.p : "agent");
  return NULL;
}

static void parse(conn *c, const conn_env *e) {
  size_t at = 0;
  while (!c->dead) {
    uint8_t *p = c->in.p + at;
    size_t have = c->in.n - at;
    if (c->st == WAIT_HELLO) {
      if (have < HELLO_LEN) {
        if (have && memcmp(p, MAGIC, have < 8 ? have : 8)) c->dead = "not an agentswarm peer";
        break;
      }
      if (memcmp(p, MAGIC, 8)) { c->dead = "not an agentswarm peer"; break; }
      if (!c->dialer) send_hello(c);
      if (!derive(c, p + 8)) { c->dead = "bad handshake key"; break; }
      if (!c->dialer) send_ident(c, e);
      c->st = WAIT_IDENT;
      at += HELLO_LEN;
      continue;
    }
    if (have < 20) break;
    size_t n = (size_t)p[0] | (size_t)p[1] << 8 | (size_t)p[2] << 16 | (size_t)p[3] << 24;
    if (n > (c->st == READY ? MAX_FRAME : 1024)) { c->dead = "frame is too large"; break; }
    if (have < 20 + n) break;
    if (crypto_aead_read(&c->rx, p + 20, p + 4, p, 4, p + 20, n)) { c->dead = "bad frame"; break; }
    at += 20 + n;
    slice m = sl(p + 20, n);
    if (c->st == READY) {
      if (be_valid(m) && *m.p == 'd') e->message(e->ctx, c, m);
      else c->dead = "bad message";
      continue;
    }
    if ((c->dead = check_ident(c, e, m))) break;
    if (c->dialer) send_ident(c, e);
    c->st = READY;
    for (size_t i = 0; i < c->queue.n;) {
      uint32_t k;
      memcpy(&k, c->queue.p + i, 4);
      frame_write(c, c->queue.p + i + 4, k);
      i += 4 + k;
    }
    buf_free(&c->queue);
    e->ready(e->ctx, c);
  }
  if (at) {
    memmove(c->in.p, c->in.p + at, c->in.n - at);
    c->in.n -= at;
  }
}

conn *conn_link(uint64_t via, int64_t link, bool dialer, const key32 *expect) {
  conn *c = conn_new(-1, dialer, &(addr){0}, expect);
  c->via = via;
  c->link = link;
  c->st = WAIT_HELLO;
  if (dialer) send_hello(c);
  return c;
}
void conn_feed(conn *c, const conn_env *e, slice bytes) {
  buf_add(&c->in, bytes.p, bytes.n);
  c->heard = mono_ms();
  parse(c, e);
}

void conn_io(conn *c, const conn_env *e, short re) {
  if (c->st == CONNECTING) {
    if (!(re & (POLLOUT | POLLERR | POLLHUP))) return;
    int err = 0;
    socklen_t n = sizeof err;
    if (getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &err, &n) || err) { c->dead = "cannot connect"; return; }
    c->st = WAIT_HELLO;
    send_hello(c);
  } else if (re & (POLLIN | POLLHUP | POLLERR)) {
    uint8_t t[65536];
    const char *end = NULL;
    for (int i = 0; i < 16 && !end; i++) {          // bounded: one peer cannot use all the time
      ssize_t n = recv(c->fd, t, sizeof t, 0);
      if (n > 0) {
        buf_add(&c->in, t, (size_t)n);
        c->heard = mono_ms();
      } else if (n == 0) {
        end = "closed by peer";
      } else if (errno != EINTR) {
        if (errno != EAGAIN && errno != EWOULDBLOCK) end = "connection error";
        break;
      }
    }
    parse(c, e);                                    // use the last data before the close
    if (end && !c->dead) c->dead = end;
  }
  conn_flush(c);
}
