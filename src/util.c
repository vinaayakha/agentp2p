#include "util.h"
#include "monocypher-ed25519.h"
#include "monocypher.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/random.h>             // getentropy()
#endif

int log_level = 1;

void logf_(int level, const char *fmt, ...) {
  if (level > log_level) return;
  va_list ap;
  va_start(ap, fmt);
  char line[1024];
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  fprintf(stderr, "[agentswarm] %s\n", line);
}

void die(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  fprintf(stderr, "agentswarm: ");
  vfprintf(stderr, fmt, ap);
  fputc('\n', stderr);
  va_end(ap);
  exit(1);
}

// --- memory ---
void *xmalloc(size_t n) {
  void *p = calloc(1, n ? n : 1);
  if (!p) abort();
  return p;
}
void *xrealloc(void *p, size_t n) {
  p = realloc(p, n ? n : 1);
  if (!p) abort();
  return p;
}
char *xstrdup(const char *s) { return sl_dup(sl(s, strlen(s))); }

void *grow_(void *p, size_t n, size_t elem) {
  if (n && (n & (n - 1))) return p;                 // not a power of two: there is room
  size_t cap = n ? n * 2 : 1;
  p = xrealloc(p, cap * elem);
  memset((uint8_t *)p + n * elem, 0, (cap - n) * elem);
  return p;
}

void buf_add(buf *b, const void *p, size_t n) {
  if (!n) return;
  if (b->cap - b->n < n) {
    size_t cap = b->cap ? b->cap : 256;
    while (cap - b->n < n) cap *= 2;
    b->p = xrealloc(b->p, cap);
    b->cap = cap;
  }
  memcpy(b->p + b->n, p, n);
  b->n += n;
}
void buf_str(buf *b, const char *s) { buf_add(b, s, strlen(s)); }
void buf_c(buf *b, char c) { buf_add(b, &c, 1); }
void buf_free(buf *b) {
  free(b->p);
  *b = (buf){0};
}
bool sl_eq(slice s, const char *z) { return s.n == strlen(z) && !memcmp(s.p, z, s.n); }
char *sl_dup(slice s) {
  char *z = xmalloc(s.n + 1);
  if (s.n) memcpy(z, s.p, s.n);
  return z;
}

int open_lock(const char *path) {
  int fd = open(path, O_RDWR | O_CREAT, 0600);
  if (fd < 0) return -1;
  fcntl(fd, F_SETFD, FD_CLOEXEC);
  if (lseek(fd, 0, SEEK_END) == 0 && write(fd, "lock\n", 5) != 5) debug("cannot write %s", path);
  return fd;
}

// --- time, randomness ---
static int64_t clock_ms(clockid_t c) {
  struct timespec t;
  clock_gettime(c, &t);
  return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
int64_t wall_ms(void) { return clock_ms(CLOCK_REALTIME); }
int64_t mono_ms(void) { return clock_ms(CLOCK_MONOTONIC); }

void rnd(void *p, size_t n) {
  for (uint8_t *q = p; n;) {
    size_t k = n < 256 ? n : 256;                   // getentropy() limit
    if (getentropy(q, k)) die("no system randomness: %s", strerror(errno));
    q += k;
    n -= k;
  }
}
uint32_t rnd_u32(uint32_t below) {
  uint32_t v;
  rnd(&v, sizeof v);
  return below ? v % below : 0;
}

// --- bencode ---
#define MAX_DEPTH 8

static const uint8_t *num(const uint8_t *p, const uint8_t *e, char end, uint64_t *out) {
  const uint8_t *start = p;
  uint64_t v = 0;
  for (; p < e && *p >= '0' && *p <= '9'; p++) {
    if (v > (INT64_MAX - 9) / 10) return NULL;
    v = v * 10 + (*p - '0');
  }
  if (p == start || p >= e || *p != (uint8_t)end) return NULL;
  if (*start == '0' && p - start > 1) return NULL;  // no leading zeros
  *out = v;
  return p + 1;
}

static const uint8_t *str(const uint8_t *p, const uint8_t *e, slice *out) {
  uint64_t n;
  p = num(p, e, ':', &n);
  if (!p || n > (uint64_t)(e - p)) return NULL;
  *out = sl(p, n);
  return p + n;
}

// Return the position after one value, or NULL when the value is malformed.
static const uint8_t *skip(const uint8_t *p, const uint8_t *e, int depth) {
  if (p >= e || depth > MAX_DEPTH) return NULL;
  uint64_t v;
  slice s, prev = {0};
  switch (*p) {
  case 'i': {
    bool neg = p + 1 < e && p[1] == '-';
    p = num(p + 1 + neg, e, 'e', &v);
    return p && !(neg && v == 0) ? p : NULL;
  }
  case 'l':
    for (p++; p && p < e && *p != 'e';) p = skip(p, e, depth + 1);
    return p && p < e ? p + 1 : NULL;
  case 'd':
    for (p++; p < e && *p != 'e'; prev = s) {
      if (!(p = str(p, e, &s))) return NULL;
      if (prev.p) {                                 // keys must be strictly ascending
        size_t n = prev.n < s.n ? prev.n : s.n;
        int c = memcmp(prev.p, s.p, n);
        if (c > 0 || (c == 0 && prev.n >= s.n)) return NULL;
      }
      if (!(p = skip(p, e, depth + 1))) return NULL;
    }
    return p < e ? p + 1 : NULL;
  default:
    return str(p, e, &s);
  }
}

bool be_valid(slice s) { return s.p && s.n && skip(s.p, s.p + s.n, 0) == s.p + s.n; }

slice be_get(slice d, const char *key) {
  slice none = {0}, k;
  if (!d.p || d.n < 2 || *d.p != 'd') return none;
  const uint8_t *p = d.p + 1, *e = d.p + d.n;
  while (p && p < e && *p != 'e') {
    if (!(p = str(p, e, &k))) return none;
    const uint8_t *next = skip(p, e, 1);
    if (!next) return none;
    if (sl_eq(k, key)) return sl(p, (size_t)(next - p));
    p = next;
  }
  return none;
}

bool be_int(slice v, int64_t *out) {
  uint64_t u;
  if (!v.p || v.n < 3 || *v.p != 'i') return false;
  bool neg = v.p[1] == '-';
  if (!num(v.p + 1 + neg, v.p + v.n, 'e', &u)) return false;
  *out = neg ? -(int64_t)u : (int64_t)u;
  return true;
}
bool be_str(slice v, slice *out) { return v.p && v.n && str(v.p, v.p + v.n, out); }

slice be_items(slice l) {
  if (!l.p || l.n < 2 || *l.p != 'l') return (slice){0};
  return sl(l.p + 1, l.n - 2);
}
bool be_next(slice *it, slice *elem) {
  if (!it->p || !it->n) return false;
  const uint8_t *next = skip(it->p, it->p + it->n, 1);
  if (!next) return false;
  *elem = sl(it->p, (size_t)(next - it->p));
  *it = sl(next, it->n - elem->n);
  return true;
}

bool get_int(slice d, const char *k, int64_t *out) { return be_int(be_get(d, k), out); }
bool get_str(slice d, const char *k, slice *out) { return be_str(be_get(d, k), out); }
bool get_key(slice d, const char *k, key32 *out) {
  slice s;
  if (!get_str(d, k, &s) || s.n != 32) return false;
  memcpy(out->b, s.p, 32);
  return true;
}

void put_int(buf *b, int64_t v) {
  char t[32];
  buf_add(b, t, (size_t)snprintf(t, sizeof t, "i%llde", (long long)v));
}
void put_str(buf *b, const void *p, size_t n) {
  char t[32];
  buf_add(b, t, (size_t)snprintf(t, sizeof t, "%zu:", n));
  buf_add(b, p, n);
}
void put_ki(buf *b, const char *k, int64_t v) { put_str(b, k, strlen(k)); put_int(b, v); }
void put_ks(buf *b, const char *k, const void *p, size_t n) { put_str(b, k, strlen(k)); put_str(b, p, n); }
void put_kz(buf *b, const char *k, const char *z) { put_ks(b, k, z, strlen(z)); }

// --- text forms ---
bool key_eq(const key32 *a, const key32 *b) { return !memcmp(a, b, 32); }
int key_cmp(const key32 *a, const key32 *b) { return memcmp(a, b, 32); }
void key_hex(const key32 *k, char out[65]) {
  for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", k->b[i]);
}
const char *key_short(const key32 *k) {
  static char ring[4][9];
  static int at;
  char *s = ring[at++ & 3];
  for (int i = 0; i < 4; i++) snprintf(s + 2 * i, 3, "%02x", k->b[i]);
  return s;
}
static int hexval(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  c |= 32;
  return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}
bool key_parse(const char *s, size_t n, key32 *out) {
  if (n != 64) return false;
  for (int i = 0; i < 32; i++) {
    int hi = hexval(s[2 * i]), lo = hexval(s[2 * i + 1]);
    if (hi < 0 || lo < 0) return false;
    out->b[i] = (uint8_t)(hi << 4 | lo);
  }
  return true;
}
bool name_ok(slice s) {
  if (!s.n || s.n > NAME_MAX_LEN || *s.p == '.' || *s.p == '-') return false;
  for (size_t i = 0; i < s.n; i++) {
    uint8_t c = s.p[i];
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-';
    if (!ok) return false;
  }
  return true;
}

// --- addresses ---
static const uint8_t v4_prefix[12] = {[10] = 0xff, [11] = 0xff};
static bool is_v4(const addr *a) { return !memcmp(a->ip, v4_prefix, 12); }

socklen_t addr_to_sa(const addr *a, int family, struct sockaddr_storage *ss) {
  memset(ss, 0, sizeof *ss);
  if (family == AF_INET6) {
    struct sockaddr_in6 *s6 = (void *)ss;
    s6->sin6_family = AF_INET6;
    s6->sin6_port = htons(a->port);
    memcpy(&s6->sin6_addr, a->ip, 16);
    return sizeof *s6;
  }
  struct sockaddr_in *s4 = (void *)ss;
  s4->sin_family = AF_INET;
  s4->sin_port = htons(a->port);
  memcpy(&s4->sin_addr, a->ip + 12, 4);
  return sizeof *s4;
}
bool addr_from_sa(addr *a, const struct sockaddr *sa) {
  *a = (addr){0};
  if (sa->sa_family == AF_INET6) {
    const struct sockaddr_in6 *s6 = (const void *)sa;
    memcpy(a->ip, &s6->sin6_addr, 16);
    a->port = ntohs(s6->sin6_port);
    return true;
  }
  if (sa->sa_family != AF_INET) return false;
  const struct sockaddr_in *s4 = (const void *)sa;
  memcpy(a->ip, v4_prefix, 12);
  memcpy(a->ip + 12, &s4->sin_addr, 4);
  a->port = ntohs(s4->sin_port);
  return true;
}
bool addr_parse(const char *s, addr *out) {
  char host[256];
  const char *colon = strrchr(s, ':');
  if (!colon || (size_t)(colon - s) >= sizeof host) return false;
  size_t n = (size_t)(colon - s);
  memcpy(host, s, n);
  host[n] = 0;
  char *h = host, *end;
  if (*h == '[' && n > 1 && h[n - 1] == ']') { h[n - 1] = 0; h++; }
  long port = strtol(colon + 1, &end, 10);
  if (end == colon + 1 || *end || port < 0 || port > 65535) return false;
  if (!*h || !strcmp(h, "*")) {                     // wildcard
    *out = (addr){.port = (uint16_t)port};
    return true;
  }
  struct addrinfo hint = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM}, *res = NULL, *best = NULL;
  if (getaddrinfo(h, NULL, &hint, &res)) return false;
  for (struct addrinfo *r = res; r; r = r->ai_next)
    if (!best || (best->ai_family != AF_INET && r->ai_family == AF_INET)) best = r;
  bool ok = best && addr_from_sa(out, best->ai_addr);
  freeaddrinfo(res);
  out->port = (uint16_t)port;
  return ok;
}
const char *addr_str(const addr *a) {
  static char ring[4][64];
  static int at;
  char *s = ring[at++ & 3], ip[INET6_ADDRSTRLEN] = "?";
  if (is_v4(a)) {
    inet_ntop(AF_INET, a->ip + 12, ip, sizeof ip);
    snprintf(s, 64, "%s:%u", ip, a->port);
  } else {
    inet_ntop(AF_INET6, a->ip, ip, sizeof ip);
    snprintf(s, 64, "[%s]:%u", ip, a->port);
  }
  return s;
}
bool addr_eq(const addr *a, const addr *b) { return a->port == b->port && !memcmp(a->ip, b->ip, 16); }
bool addr_is_loopback(const addr *a) {
  static const uint8_t one[16] = {[15] = 1};
  return is_v4(a) ? a->ip[12] == 127 : !memcmp(a->ip, one, 16);
}
// Reject addresses that a remote agent has no valid reason to send us.
bool addr_usable(const addr *a, const addr *told_by) {
  static const uint8_t zero[16];
  if (!a->port || !memcmp(a->ip, zero, 16)) return false;
  if (is_v4(a)) {
    if (a->ip[12] == 0 || a->ip[12] >= 224) return false;            // "this" net, multicast
    if (a->ip[12] == 169 && a->ip[13] == 254) return false;          // link-local, cloud metadata
  } else if (a->ip[0] == 0xff || (a->ip[0] == 0xfe && (a->ip[1] & 0xc0) == 0x80)) {
    return false;
  }
  return !addr_is_loopback(a) || !told_by || addr_is_loopback(told_by);
}
void put_peer(buf *b, const peer *p) {
  uint8_t port[2] = {(uint8_t)(p->a.port >> 8), (uint8_t)p->a.port};
  buf_add(b, p->id.b, 32);
  buf_add(b, p->a.ip, 16);
  buf_add(b, port, 2);
}
void read_peer(const uint8_t *p, peer *out) {
  memcpy(out->id.b, p, 32);
  memcpy(out->a.ip, p + 32, 16);
  out->a.port = (uint16_t)(p[48] << 8 | p[49]);
}

// --- crypto ---
void ident_from_seed(ident *id, const uint8_t seed[32]) {
  uint8_t s[32];
  memcpy(s, seed, 32);                              // the call wipes its seed argument
  crypto_ed25519_key_pair(id->sk, id->pk.b, s);
}
key32 hash32(slice s) {
  key32 h;
  crypto_blake2b(h.b, 32, s.p, s.n);
  return h;
}
key32 topic_key(const char *kind, const char *name) {
  char t[128];
  int n = snprintf(t, sizeof t, "agentswarm/1 topic %s:%s", kind, name);
  return hash32(sl(t, (size_t)n));
}
// Ed25519 over BLAKE2b-512(domain || 0 || message). The domain keeps a signature made
// for one purpose from being valid for another.
static void digest(const char *domain, slice msg, uint8_t h[64]) {
  crypto_blake2b_ctx c;
  crypto_blake2b_init(&c, 64);
  crypto_blake2b_update(&c, (const uint8_t *)domain, strlen(domain) + 1);
  crypto_blake2b_update(&c, msg.p, msg.n);
  crypto_blake2b_final(&c, h);
}
void sign_msg(const ident *id, const char *domain, slice msg, uint8_t sig[64]) {
  uint8_t h[64];
  digest(domain, msg, h);
  crypto_ed25519_sign(sig, id->sk, h, 64);
}
bool verify_msg(const key32 *pk, const char *domain, slice msg, const uint8_t sig[64]) {
  uint8_t h[64];
  digest(domain, msg, h);
  return crypto_ed25519_check(sig, pk->b, h, 64) == 0;
}
void seal(const ident *id, const char *domain, slice payload, buf *out) {
  uint8_t sig[64];
  sign_msg(id, domain, payload, sig);
  buf_c(out, 'd');
  put_ks(out, "k", id->pk.b, 32);
  put_ks(out, "p", payload.p, payload.n);
  put_ks(out, "s", sig, 64);
  buf_c(out, 'e');
}
bool unseal(slice raw, const char *domain, key32 *who, slice *payload) {
  slice sig;
  return be_valid(raw) && get_key(raw, "k", who) && get_str(raw, "p", payload) &&
         get_str(raw, "s", &sig) && sig.n == 64 && be_valid(*payload) && *payload->p == 'd' &&
         verify_msg(who, domain, *payload, sig.p);
}
