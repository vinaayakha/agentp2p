// Small shared helpers: buffers, bencode, addresses, crypto wrappers.
#ifndef UTIL_H
#define UTIL_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

typedef struct { uint8_t b[32]; } key32;
typedef struct { uint8_t *p; size_t n, cap; } buf;
typedef struct { const uint8_t *p; size_t n; } slice;
typedef struct { uint8_t ip[16]; uint16_t port; } addr;   // IPv4 is stored as ::ffff:a.b.c.d
typedef struct { key32 id; addr a; } peer;

#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))
#define NAME_MAX_LEN 32
#define SENDER_LEN (2 * NAME_MAX_LEN + 2)      // "agent/session"

// --- memory (abort on out-of-memory) ---
void *xmalloc(size_t n);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
// Grow array `p` so that element [n] is writable. Capacity is a power of two.
#define PUSH(p, n) ((p) = grow_((p), (size_t)(n), sizeof *(p)), &(p)[(n)++])
void *grow_(void *p, size_t n, size_t elem);

void buf_add(buf *b, const void *p, size_t n);
void buf_str(buf *b, const char *s);
void buf_c(buf *b, char c);
void buf_free(buf *b);
static inline slice sl(const void *p, size_t n) { return (slice){p, n}; }
static inline slice bsl(const buf *b) { return (slice){b->p, b->n}; }
bool sl_eq(slice s, const char *z);
char *sl_dup(slice s);             // NUL-terminated copy

// Open a lock file. Windows locks the bytes of a file, so the file must not be empty.
int open_lock(const char *path);

// --- time, randomness ---
int64_t wall_ms(void);             // signed objects carry this clock
int64_t mono_ms(void);             // timers use this clock
void rnd(void *p, size_t n);
uint32_t rnd_u32(uint32_t below);

// --- bencode: strict and canonical, so one value has exactly one encoding ---
bool be_valid(slice s);            // validate once, then the accessors below are safe
slice be_get(slice dict, const char *key);          // .p == NULL when absent
bool be_int(slice v, int64_t *out);
bool be_str(slice v, slice *out);
slice be_items(slice list);
bool be_next(slice *it, slice *elem);
bool get_int(slice d, const char *k, int64_t *out);
bool get_str(slice d, const char *k, slice *out);
bool get_key(slice d, const char *k, key32 *out);
void put_int(buf *b, int64_t v);
void put_str(buf *b, const void *p, size_t n);
void put_ki(buf *b, const char *k, int64_t v);      // key + integer
void put_ks(buf *b, const char *k, const void *p, size_t n);
void put_kz(buf *b, const char *k, const char *z);

// --- text forms ---
bool key_eq(const key32 *a, const key32 *b);
int key_cmp(const key32 *a, const key32 *b);
void key_hex(const key32 *k, char out[65]);
const char *key_short(const key32 *k);              // 8 characters, for logs
bool key_parse(const char *s, size_t n, key32 *out);
bool name_ok(slice s);                              // [A-Za-z0-9._-], 1..32, no leading '.' or '-'

// --- addresses ---
socklen_t addr_to_sa(const addr *a, int family, struct sockaddr_storage *ss);
bool addr_from_sa(addr *a, const struct sockaddr *sa);
bool addr_parse(const char *s, addr *out);          // host:port, [v6]:port, :port
const char *addr_str(const addr *a);
bool addr_eq(const addr *a, const addr *b);
bool addr_is_loopback(const addr *a);
bool addr_usable(const addr *a, const addr *told_by);
#define PEER_WIRE 50                                // id 32 + ip 16 + port 2
void put_peer(buf *b, const peer *p);
void read_peer(const uint8_t *p, peer *out);

// --- crypto ---
typedef struct { uint8_t sk[64]; key32 pk; } ident;
void ident_from_seed(ident *id, const uint8_t seed[32]);
key32 hash32(slice s);
key32 topic_key(const char *kind, const char *name);
void sign_msg(const ident *id, const char *domain, slice msg, uint8_t sig[64]);
bool verify_msg(const key32 *pk, const char *domain, slice msg, const uint8_t sig[64]);
// Sealed object: bencoded {k: public key, p: payload, s: signature}
void seal(const ident *id, const char *domain, slice payload, buf *out);
bool unseal(slice raw, const char *domain, key32 *who, slice *payload);

extern int log_level;              // 0 quiet, 1 normal, 2 debug
void logf_(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define info(...) logf_(1, __VA_ARGS__)
#define debug(...) logf_(2, __VA_ARGS__)
void die(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
// Some AI agents run commands in a sandbox. The user must then change its settings.
#define SANDBOX_HINT ". If this command runs in a sandbox, permit network access and writes to ~/.agentswarm"
#endif
