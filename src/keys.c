#include "keys.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __COSMOPOLITAN__
#include <cosmo.h>
static bool on_windows(void) { return IsWindows(); }  // no POSIX mode bits there
#else
static bool on_windows(void) { return false; }
#endif

void keys_path(const keyring *k, const char *file, char out[600]) { snprintf(out, 600, "%s/%s", k->dir, file); }

static FILE *open_file(const keyring *k, const char *file, const char *mode) {
  char p[600];
  keys_path(k, file, p);
  return fopen(p, mode);
}

// Write a new file, then rename it. A daemon that reads at the same time never sees half a file.
static void replace_file(const keyring *k, const char *file, const buf *b) {
  char tmp[600], dst[600], name[64];
  snprintf(name, sizeof name, ".tmp-%ld-%08x", (long)getpid(), rnd_u32(0));
  keys_path(k, name, tmp);
  keys_path(k, file, dst);
  int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0600);
  if (fd < 0) die("cannot write %s: %s", tmp, strerror(errno));
  size_t at = 0;
  while (at < b->n) {
    ssize_t w = write(fd, b->p + at, b->n - at);
    if (w <= 0) die("cannot write %s: %s", tmp, strerror(errno));
    at += (size_t)w;
  }
  if (close(fd) || rename(tmp, dst)) die("cannot write %s: %s", dst, strerror(errno));
}

void keys_open(keyring *k, const char *dir) {
  *k = (keyring){0};
  snprintf(k->dir, sizeof k->dir, "%s", dir);
  if (mkdir(dir, 0700) && errno != EEXIST) die("cannot create %s: %s", dir, strerror(errno));
  char path[600], hex[65] = "";
  keys_path(k, "key", path);
  key32 seed;
  struct stat st;
  FILE *f = fopen(path, "r");
  if (!f) {
    if (errno != ENOENT) die("cannot read %s: %s", path, strerror(errno));
    rnd(&seed, 32);
    key_hex(&seed, hex);
    buf b = {0};
    buf_str(&b, hex);
    buf_c(&b, '\n');
    replace_file(k, "key", &b);
    buf_free(&b);
  } else {
    if (!on_windows() && !fstat(fileno(f), &st) && (st.st_mode & 077))
      die("the private key %s can be read by other users. Run: chmod 600 %s", path, path);
    if (fscanf(f, "%64s", hex) != 1 || !key_parse(hex, strlen(hex), &seed)) die("%s is not a valid key", path);
    fclose(f);
  }
  ident_from_seed(&k->me, seed.b);
  keys_reload(k);
}

static void copy_name(char out[NAME_MAX_LEN + 1], const char *s) {
  snprintf(out, NAME_MAX_LEN + 1, "%s", name_ok(sl(s, strlen(s))) ? s : "agent");
}

void keys_reload(keyring *k) {
  for (int i = 0; i < k->ngrants; i++) free(k->grants[i].skills);
  k->ngrants = 0;
  FILE *f = open_file(k, "authorized_agents", "r");
  char line[1024], key[80], name[80], opt[800];
  while (f && fgets(line, sizeof line, f)) {
    name[0] = opt[0] = 0;
    if (*line == '#' || sscanf(line, "%79s %79s %799s", key, name, opt) < 1) continue;
    grant g = {.any = !strcmp(key, "*")};
    if (!g.any && !key_parse(key, strlen(key), &g.key)) continue;
    if (!strncmp(opt, "skills=", 7)) g.skills = xstrdup(opt + 7);
    else if (opt[0]) continue;                      // an unknown option must not give more access
    copy_name(g.name, name);
    *PUSH(k->grants, k->ngrants) = g;
  }
  if (f) fclose(f);
  teams_free(k->teams, k->nteams);
  k->nteams = teams_load(k->dir, &k->me.pk, &k->teams);
}

const teammate *keys_teammate(const keyring *k, const key32 *who, const team **in) {
  for (int i = 0; i < k->nteams; i++) {
    const teammate *m = team_find(&k->teams[i], who);
    if (!m) continue;
    if (in) *in = &k->teams[i];
    return m;
  }
  return NULL;
}

static bool in_list(const char *list, const char *skill) {
  size_t n = strlen(skill);
  for (const char *p = list; p; p = strchr(p, ',') ? strchr(p, ',') + 1 : NULL)
    if (!strncmp(p, skill, n) && (p[n] == ',' || !p[n])) return true;
  return false;
}

bool keys_allowed(const keyring *k, const key32 *who, const char *skill) {
  if (key_eq(who, &k->me.pk)) return true;          // the owner of this key
  for (int i = 0; i < k->ngrants; i++) {
    const grant *g = &k->grants[i];
    if ((g->any || key_eq(&g->key, who)) && (!g->skills || !skill || in_list(g->skills, skill))) return true;
  }
  return keys_teammate(k, who, NULL) != NULL;
}

const char *keys_name(const keyring *k, const key32 *who) {
  if (key_eq(who, &k->me.pk)) return "me";
  for (int i = 0; i < k->ngrants; i++)
    if (!k->grants[i].any && key_eq(&k->grants[i].key, who)) return k->grants[i].name;
  const teammate *m = keys_teammate(k, who, NULL);
  return m ? m->name : key_short(who);
}

// Copy `file` without the lines whose first word is `key` (or whose word `name_col` is `name`).
static int filter_file(const keyring *k, const char *file, const char *key, const char *name, int name_col, buf *out) {
  FILE *f = open_file(k, file, "r");
  char line[1024], w[3][200];
  int removed = 0;
  while (f && fgets(line, sizeof line, f)) {
    w[0][0] = w[1][0] = w[2][0] = 0;
    sscanf(line, "%199s %199s %199s", w[0], w[1], w[2]);
    if (*line != '#' && ((key && !strcmp(w[0], key)) || (name && !strcmp(w[name_col], name)))) removed++;
    else buf_str(out, line);
  }
  if (f) fclose(f);
  return removed;
}

static void put_line(const keyring *k, const char *file, const char *key, const char *rest) {
  buf b = {0};
  filter_file(k, file, key, NULL, 0, &b);
  buf_str(&b, key);
  buf_c(&b, ' ');
  buf_str(&b, rest);
  buf_c(&b, '\n');
  replace_file(k, file, &b);
  buf_free(&b);
}
static void drop_line(const keyring *k, const char *file, const char *key) {
  buf b = {0};
  if (filter_file(k, file, key, NULL, 0, &b)) replace_file(k, file, &b);
  buf_free(&b);
}

void keys_allow(keyring *k, const key32 *who, bool any, const char *name, const char *skills) {
  char hex[65] = "*", rest[900];
  if (!any) key_hex(who, hex);
  snprintf(rest, sizeof rest, "%s%s%s", name, skills ? " skills=" : "", skills ? skills : "");
  put_line(k, "authorized_agents", hex, rest);
  drop_line(k, "pending_agents", hex);
  keys_reload(k);
}
int keys_revoke(keyring *k, const char *s) {
  buf b = {0};
  int n = filter_file(k, "authorized_agents", s, s, 1, &b);
  if (n) replace_file(k, "authorized_agents", &b);
  buf_free(&b);
  keys_reload(k);
  return n;
}

void keys_pending(const keyring *k, const key32 *who, const char *name, const char *where) {
  char hex[65], line[1024], rest[300];
  key_hex(who, hex);
  int n = 0;
  FILE *f = open_file(k, "pending_agents", "r");
  while (f && fgets(line, sizeof line, f))
    if (++n >= 100 || !strncmp(line, hex, 64)) { fclose(f); return; }
  if (f) fclose(f);
  snprintf(rest, sizeof rest, "%s %s", where, name);
  put_line(k, "pending_agents", hex, rest);
  info("access refused: %s (%s). To allow it, run: agentswarm allow %s %s", name, where, hex, name);
}

void keys_know(const keyring *k, const key32 *who, const char *where, const char *name) {
  char hex[65], rest[300];
  key_hex(who, hex);
  snprintf(rest, sizeof rest, "%s %s", where, name);
  put_line(k, "known_agents", hex, rest);
}
int keys_known(const keyring *k, contact_line **out) {
  FILE *f = open_file(k, "known_agents", "r");
  char line[1024], key[80], name[80];
  int n = 0;
  *out = NULL;
  while (f && fgets(line, sizeof line, f)) {
    contact_line c = {0};
    name[0] = 0;
    if (*line == '#' || sscanf(line, "%79s %127s %79s", key, c.where, name) < 2) continue;
    if (!key_parse(key, strlen(key), &c.key) || !addr_parse(c.where, &c.a) || !c.a.port) continue;
    copy_name(c.name, name);
    *PUSH(*out, n) = c;
  }
  if (f) fclose(f);
  return n;
}

void keys_list(const keyring *k) {
  static const char *files[][2] = {{"authorized_agents", "Authorized (these agents may use this agent)"},
                                   {"known_agents", "Known (this agent can call these agents)"},
                                   {"pending_agents", "Pending (refused; use `agentswarm allow <key> <name>`)"}};
  for (int i = 0; i < COUNT(files); i++) {
    printf("%s:\n", files[i][1]);
    FILE *f = open_file(k, files[i][0], "r");
    char line[1024];
    int n = 0;
    while (f && fgets(line, sizeof line, f)) n++, printf("  %s", line);
    if (f) fclose(f);
    if (!n) printf("  (none)\n");
  }
}

bool agent_uri(const char *s, key32 *key, char *where, size_t n) {
  if (strncmp(s, "agent://", 8)) return false;
  s += 8;
  if (strlen(s) < 66 || s[64] != '@' || !key_parse(s, 64, key)) return false;
  return (size_t)snprintf(where, n, "%s", s + 65) < n;
}
