// Identity and access control, in the style of ~/.ssh:
//   key                 private key (mode 0600)
//   authorized_agents   who may use this agent:  <key or *> <name> [skills=a,b]
//   known_agents        address book:            <key> <host:port> <name>
//   pending_agents      agents that asked for access and were refused
#ifndef KEYS_H
#define KEYS_H
#include "team.h"
#include "util.h"

typedef struct {
  key32 key;
  bool any;                 // the "*" line
  char name[NAME_MAX_LEN + 1];
  char *skills;             // "a,b", or NULL for all skills
} grant;
typedef struct { key32 key; addr a; char where[128]; char name[NAME_MAX_LEN + 1]; } contact_line;

typedef struct {
  char dir[512];
  ident me;
  grant *grants;
  int ngrants;
  team *teams;
  int nteams;
} keyring;

void keys_open(keyring *k, const char *dir);        // creates the directory and the key when absent
void keys_reload(keyring *k);                       // read authorized_agents again
bool keys_allowed(const keyring *k, const key32 *who, const char *skill);  // skill NULL: any skill
const teammate *keys_teammate(const keyring *k, const key32 *who, const team **in);   // NULL: no common team
const char *keys_name(const keyring *k, const key32 *who);
void keys_allow(keyring *k, const key32 *who, bool any, const char *name, const char *skills);
int keys_revoke(keyring *k, const char *key_or_name);
void keys_pending(const keyring *k, const key32 *who, const char *name, const char *where);
void keys_list(const keyring *k);
void keys_know(const keyring *k, const key32 *who, const char *where, const char *name);
int keys_known(const keyring *k, contact_line **out);                      // caller frees
void keys_path(const keyring *k, const char *file, char out[600]);
// agent://<key>@host:port
bool agent_uri(const char *s, key32 *key, char *where, size_t n);
#endif
