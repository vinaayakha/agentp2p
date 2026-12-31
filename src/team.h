// Team: a group of agents that can all work together. The owner signs the member list, in the same
// way as an SSH certificate authority. Each member then accepts all other members.
// The owner's node is also the relay for members that have no reachable port.
#ifndef TEAM_H
#define TEAM_H
#include "util.h"

typedef struct { key32 key; char name[NAME_MAX_LEN + 1]; } teammate;
typedef struct {
  key32 owner;
  char name[NAME_MAX_LEN + 1], hub[128];   // hub: host:port of the owner's node
  int64_t seq;                             // a higher number replaces the older list
  teammate *m;
  int n;
  buf raw;                                 // the signed list
} team;

int teams_load(const char *home, const key32 *me, team **out);
void teams_free(team *t, int n);
const teammate *team_find(const team *t, const key32 *who);
bool team_parse(slice raw, team *t);
// Save a list. Refuses an older list. Deletes the file when `me` is no longer a member.
bool team_save(const char *home, const key32 *me, slice raw);
void team_delete(const char *home, const team *t);
// Owner: change the list and sign it again. key NULL: only change the address.
void team_update(const char *home, const ident *me, const char *name, const char *hub, const key32 *key,
                 const char *member, bool remove);
void invite_add(const char *home, const char *name, char secret[33]);     // valid for 24 hours, for one person
bool invite_use(const char *home, slice secret, char name[NAME_MAX_LEN + 1]);
#endif
