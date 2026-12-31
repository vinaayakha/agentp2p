#include "team.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DOM "agentswarm/1 team"
#define MAX_MEMBERS 500

static void team_path(const char *home, const key32 *owner, const char *name, char out[900]) {
  char hex[65];
  key_hex(owner, hex);
  snprintf(out, 900, "%s/teams/%.16s-%s", home, hex, name);
}

static bool put_file(const char *path, slice s) {
  char tmp[950];
  snprintf(tmp, sizeof tmp, "%s.tmp%08x", path, rnd_u32(0));
  int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0600);
  if (fd < 0) return false;
  bool ok = write(fd, s.p, s.n) == (ssize_t)s.n;
  ok &= !close(fd);
  if (ok && !rename(tmp, path)) return true;
  unlink(tmp);
  return false;
}
static bool get_file(const char *path, buf *b) {
  FILE *f = fopen(path, "rb");
  char t[8192];
  if (!f) return false;
  for (size_t n; (n = fread(t, 1, sizeof t, f)) > 0;) buf_add(b, t, n);
  fclose(f);
  return true;
}

const teammate *team_find(const team *t, const key32 *who) {
  for (int i = 0; i < t->n; i++)
    if (key_eq(&t->m[i].key, who)) return &t->m[i];
  return NULL;
}
static void clear(team *t) {
  free(t->m);
  buf_free(&t->raw);
  *t = (team){0};
}
void teams_free(team *t, int n) {
  for (int i = 0; i < n; i++) clear(&t[i]);
  free(t);
}

bool team_parse(slice raw, team *t) {
  slice p, name, hub, v, s;
  *t = (team){0};
  if (!unseal(raw, DOM, &t->owner, &p) || !get_str(p, "name", &name) || !name_ok(name) || !get_str(p, "hub", &hub) ||
      hub.n >= sizeof t->hub || !get_int(p, "seq", &t->seq))
    return false;
  snprintf(t->name, sizeof t->name, "%.*s", (int)name.n, (const char *)name.p);
  for (size_t i = 0; i < hub.n; i++)
    if (hub.p[i] <= 32 || hub.p[i] > 126) return false;
  snprintf(t->hub, sizeof t->hub, "%.*s", (int)hub.n, (const char *)hub.p);
  for (slice it = be_items(be_get(p, "members")); be_next(&it, &v);) {
    teammate m = {0};
    if (t->n == MAX_MEMBERS || !get_key(v, "k", &m.key) || !get_str(v, "n", &s) || !name_ok(s)) { clear(t); return false; }
    snprintf(m.name, sizeof m.name, "%.*s", (int)s.n, (const char *)s.p);
    *PUSH(t->m, t->n) = m;
  }
  buf_add(&t->raw, raw.p, raw.n);
  if (team_find(t, &t->owner)) return true;
  clear(t);
  return false;
}

static bool load(const char *path, team *t) {
  buf b = {0};
  bool ok = get_file(path, &b) && team_parse(bsl(&b), t);
  buf_free(&b);
  return ok;
}

int teams_load(const char *home, const key32 *me, team **out) {
  char dir[700], path[1000];
  int n = 0;
  *out = NULL;
  snprintf(dir, sizeof dir, "%s/teams", home);
  DIR *d = opendir(dir);
  for (struct dirent *e; d && (e = readdir(d));) {
    team t;
    if (e->d_name[0] == '.' || strstr(e->d_name, ".tmp")) continue;
    snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
    if (!load(path, &t)) continue;
    if (team_find(&t, me)) *PUSH(*out, n) = t; else clear(&t);
  }
  if (d) closedir(d);
  return n;
}

bool team_save(const char *home, const key32 *me, slice raw) {
  team t, old;
  char path[900], dir[700];
  if (!team_parse(raw, &t)) return false;
  team_path(home, &t.owner, t.name, path);
  bool known = load(path, &old), newer = !known || t.seq > old.seq, in = team_find(&t, me) != NULL, ok = false;
  if (newer && in) {
    snprintf(dir, sizeof dir, "%s/teams", home);
    mkdir(dir, 0700);
    ok = put_file(path, raw);
  } else if (newer && known) {
    ok = !unlink(path);
  }
  if (known) clear(&old);
  clear(&t);
  return ok;
}
void team_delete(const char *home, const team *t) {
  char path[900];
  team_path(home, &t->owner, t->name, path);
  unlink(path);
}

void team_update(const char *home, const ident *me, const char *name, const char *hub, const key32 *key,
                 const char *member, bool remove) {
  char path[900], lock[800];
  team t = {0};
  // The node and a command can change the list at the same time.
  snprintf(lock, sizeof lock, "%s/teams.lock", home);
  int fd = open(lock, O_RDWR | O_CREAT, 0600);
  if (fd >= 0) flock(fd, LOCK_EX);
  team_path(home, &me->pk, name, path);
  if (!load(path, &t)) *PUSH(t.m, t.n) = (teammate){.key = me->pk, .name = "owner"};
  char label[NAME_MAX_LEN + 1] = "";
  if (key && !remove) {
    const teammate *was = team_find(&t, key);
    snprintf(label, sizeof label, "%s", member);
    for (int i = 2, k = 0; k < t.n; k++)            // names are unique in a team
      if (!strcmp(t.m[k].name, label) && !key_eq(&t.m[k].key, key)) snprintf(label, sizeof label, "%.28s-%d", member, i++), k = -1;
    if (was) snprintf(t.m[was - t.m].name, sizeof label, "%s", label);
    else *PUSH(t.m, t.n) = (teammate){.key = *key}, snprintf(t.m[t.n - 1].name, sizeof label, "%s", label);
  }
  if (key && remove)
    for (int i = 0; i < t.n; i++)
      if (key_eq(&t.m[i].key, key)) { t.m[i] = t.m[--t.n]; break; }
  buf p = {0}, raw = {0};
  buf_c(&p, 'd');
  put_kz(&p, "hub", hub ? hub : t.hub);
  put_str(&p, "members", 7);
  buf_c(&p, 'l');
  for (int i = 0; i < t.n; i++) {
    buf_c(&p, 'd');
    put_ks(&p, "k", t.m[i].key.b, 32);
    put_kz(&p, "n", t.m[i].name);
    buf_c(&p, 'e');
  }
  buf_c(&p, 'e');
  put_kz(&p, "name", name);
  put_ki(&p, "seq", t.seq + 1);
  buf_c(&p, 'e');
  seal(me, DOM, bsl(&p), &raw);
  if (!team_save(home, &me->pk, bsl(&raw))) die("cannot save the team %s", name);
  buf_free(&p);
  buf_free(&raw);
  clear(&t);
  if (fd >= 0) close(fd);
}

// --- invites: one line for each: HASH EXPIRY TEAM. The secret itself is not stored. ---
static void secret_hash(slice s, char hex[65]) {
  key32 h = hash32(s);
  key_hex(&h, hex);
}
void invite_add(const char *home, const char *name, char secret[33]) {
  uint8_t r[16];
  char path[700], hex[65];
  rnd(r, sizeof r);
  for (int i = 0; i < 16; i++) snprintf(secret + 2 * i, 3, "%02x", r[i]);
  secret_hash(sl(secret, 32), hex);
  snprintf(path, sizeof path, "%s/invites", home);
  int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
  FILE *f = fd < 0 ? NULL : fdopen(fd, "a");
  if (!f || fprintf(f, "%s %lld %s\n", hex, (long long)time(NULL) + 86400, name) < 0 || fclose(f)) die("cannot write %s", path);
}
bool invite_use(const char *home, slice secret, char name[NAME_MAX_LEN + 1]) {
  char path[700], hex[65], line[300], h[80], t[80];
  long long until;
  bool found = false;
  buf keep = {0};
  secret_hash(secret, hex);
  snprintf(path, sizeof path, "%s/invites", home);
  FILE *f = fopen(path, "r");
  while (f && fgets(line, sizeof line, f)) {
    if (sscanf(line, "%79s %lld %79s", h, &until, t) != 3 || until < time(NULL)) continue;
    if (!strcmp(h, hex) && name_ok(sl(t, strlen(t)))) {
      snprintf(name, NAME_MAX_LEN + 1, "%.32s", t);
      found = true;
    } else {
      buf_str(&keep, line);
    }
  }
  if (f) fclose(f);
  if (found) found = put_file(path, bsl(&keep));    // used: a second person cannot use it
  buf_free(&keep);
  return found;
}
