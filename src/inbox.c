#include "inbox.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

// Files: ID.SKILL.task (waiting), ID.SKILL.busy (taken), ID.ok or ID.fail (the reply).
// The holder updates the file time. An old time means that the holder is gone.
#define STALE 15
#define ID_LEN 15

static void nap(void) { nanosleep(&(struct timespec){.tv_nsec = 150000000}, NULL); }

static bool write_file(const char *path, slice s) {
  char tmp[700];
  snprintf(tmp, sizeof tmp, "%s.tmp%08x", path, rnd_u32(0));
  int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0600);
  if (fd < 0) return false;
  bool ok = true;
  for (size_t at = 0; ok && at < s.n;) {
    ssize_t w = write(fd, s.p + at, s.n - at);
    if (w > 0) at += (size_t)w;
    else ok = w < 0 && errno == EINTR;
  }
  ok &= !close(fd);
  if (ok && !rename(tmp, path)) return true;        // readers never see half a file
  unlink(tmp);
  return false;
}
static bool read_file(const char *path, buf *out) {
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  char t[16384];
  for (size_t n; (n = fread(t, 1, sizeof t, f)) > 0;) buf_add(out, t, n);
  fclose(f);
  return true;
}
static bool is_stale(const char *path) {
  struct stat st;
  return stat(path, &st) || time(NULL) - st.st_mtime > STALE;
}

int inbox_hold(const inbox *b) {
  char id[32], task[600], busy[600], ok[600], fail[600], t[16384];
  // The id starts with the time. Thus the alphabetical order is the order of arrival.
  snprintf(id, sizeof id, "%011llx%04x", (unsigned long long)wall_ms() & 0xfffffffffff, rnd_u32(65536));
  snprintf(task, sizeof task, "%s/%s.%s.task", b->dir, id, b->skill);
  snprintf(busy, sizeof busy, "%s/%s.%s.busy", b->dir, id, b->skill);
  snprintf(ok, sizeof ok, "%s/%s.ok", b->dir, id);
  snprintf(fail, sizeof fail, "%s/%s.fail", b->dir, id);
  buf m = {0}, out = {0};
  buf_str(&m, b->from);
  buf_c(&m, '\n');
  for (size_t n; (n = fread(t, 1, sizeof t, stdin)) > 0;) buf_add(&m, t, n);
  if ((mkdir(b->dir, 0700) && errno != EEXIST) || !write_file(task, bsl(&m))) {
    fprintf(stderr, "[agentswarm] cannot write %s: %s\n", task, strerror(errno));
    return 1;
  }
  for (int i = 0;; i++, nap()) {
    bool good = read_file(ok, &out);
    if (good || !access(fail, F_OK)) {
      fwrite(out.p, 1, out.n, stdout);
      unlink(busy);
      unlink(ok);
      unlink(fail);
      return good ? 0 : 1;
    }
    if (i % 13 == 0 && utimes(task, NULL)) utimes(busy, NULL);
  }
}

// Oldest waiting task for this skill. Also removes files that have no holder.
static bool oldest(const char *dir, const char *skill, char name[300]) {
  DIR *d = opendir(dir);
  name[0] = 0;
  for (struct dirent *e; d && (e = readdir(d));) {
    char path[900];
    size_t n = strlen(e->d_name);
    if (n < ID_LEN + 3 || n >= 300 || e->d_name[ID_LEN] != '.') continue;
    snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
    if (is_stale(path)) { unlink(path); continue; }
    if (n < ID_LEN + 7 || strcmp(e->d_name + n - 5, ".task")) continue;
    size_t k = n - ID_LEN - 6;
    if (skill && (strlen(skill) != k || memcmp(e->d_name + ID_LEN + 1, skill, k))) continue;
    if (!name[0] || strcmp(e->d_name, name) < 0) snprintf(name, 300, "%s", e->d_name);
  }
  if (d) closedir(d);
  return name[0] != 0;
}

bool inbox_try(const char *dir, const char *skill, inbox_task *t) {
  char name[300], from[900], to[900];
  while (oldest(dir, skill, name)) {
    int stem = (int)strlen(name) - 5;               // without ".task"
    snprintf(from, sizeof from, "%s/%s", dir, name);
    snprintf(to, sizeof to, "%s/%.*s.busy", dir, stem, name);
    buf b = {0};
    if (rename(from, to)) {                         // only one session wins
      if (errno == ENOENT) continue;
      debug("cannot take %s: %s", from, strerror(errno));
      return false;                                 // for example a read-only folder: the same file would come again
    }
    if (!read_file(to, &b)) {
      buf_free(&b);
      continue;
    }
    *t = (inbox_task){0};
    snprintf(t->id, sizeof t->id, "%.*s", ID_LEN, name);
    snprintf(t->skill, sizeof t->skill, "%.*s", stem - ID_LEN - 1, name + ID_LEN + 1);
    size_t n = 0;                                   // the first line is the sender
    while (n < b.n && b.p[n] != '\n') n++;
    snprintf(t->from, sizeof t->from, "%.*s", (int)n, (const char *)b.p);
    if (n < b.n) buf_add(&t->text, b.p + n + 1, b.n - n - 1);
    buf_free(&b);
    return true;
  }
  return false;
}

bool inbox_open(const char *dir, const inbox_task *t) {
  char p[900];
  snprintf(p, sizeof p, "%s/%s.%s.busy", dir, t->id, t->skill);
  return !is_stale(p);
}

const char *inbox_reply(const char *dir, const char *id, bool good, slice answer) {
  if (strlen(id) != ID_LEN || strspn(id, "0123456789abcdef") != ID_LEN) return "this is not a task id";
  DIR *d = opendir(dir);
  bool found = false;
  for (struct dirent *e; d && (e = readdir(d));) {
    char path[900];
    size_t n = strlen(e->d_name);
    if (strncmp(e->d_name, id, ID_LEN) || n < 6 || strcmp(e->d_name + n - 5, ".busy")) continue;
    snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
    found = !is_stale(path);
  }
  if (d) closedir(d);
  if (!found) return "this task is closed: it has an answer, its time ended, or the sender left";
  char path[700];
  snprintf(path, sizeof path, "%s/%s.%s", dir, id, good ? "ok" : "fail");
  return write_file(path, answer) ? NULL : "cannot write the reply";
}
