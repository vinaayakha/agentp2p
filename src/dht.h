// Kademlia DHT over UDP (the design of BitTorrent BEP 5, with signed packets).
// It answers one question: which agents are at this topic key?
#ifndef DHT_H
#define DHT_H
#include "util.h"

typedef struct dht dht;
typedef void (*dht_send_fn)(void *ctx, const addr *to, slice pkt);
typedef void (*dht_done_fn)(void *ctx, const peer *p, int n);

// port: our listening port, or 0 when other agents cannot dial us.
// guest: a short-lived process. Other nodes do not add it to their tables.
dht *dht_new(const ident *me, uint16_t port, bool guest, dht_send_fn send, void *ctx);
void dht_free(dht *d);
void dht_bootstrap(dht *d, const addr *a);
void dht_packet(dht *d, const addr *from, slice pkt);
void dht_tick(dht *d);
// Find the peers at `key`. With announce, also register this agent there.
void dht_lookup(dht *d, const key32 *key, bool announce, dht_done_fn done, void *ctx);
int dht_size(const dht *d);
bool dht_public_ip(const dht *d, addr *out);        // our address, as other nodes see it
#endif
