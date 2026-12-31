#include "session.h"
#include "inbox.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ALIVE 10             // seconds without an update: the session is gone

static volatile sig_atomic_t ended;
static void on_end(int s) { (void)s; ended = 1; }

bool node_lock(const char *home, int *fd) {
  char p[700];
  snprintf(p, sizeof p, "%s/node.lock", home);
  *fd = open(p, O_RDWR | O_CREAT, 0600);
  if (*fd < 0) return false;
  fcntl(*fd, F_SETFD, FD_CLOEXEC);
  if (!flock(*fd, LOCK_EX | LOCK_NB)) return true;
  close(*fd);
  *fd = -1;
  return false;
}

static bool alive(const char *home, const char *name, char path[900]) {
  struct stat st;
  snprintf(path, 900, "%s/sessions/%s", home, name);
  if (stat(path, &st)) return false;
  if (time(NULL) - st.st_mtime <= ALIVE) return true;
  if (time(NULL) - st.st_mtime > 6 * ALIVE) unlink(path);
  return false;
}
static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

int sessions_live(const char *home, char ***names) {
  char dir[700], path[900];
  int n = 0;
  *names = NULL;
  snprintf(dir, sizeof dir, "%s/sessions", home);
  DIR *d = opendir(dir);
  for (struct dirent *e; d && (e = readdir(d));)
    if (name_ok(sl(e->d_name, strlen(e->d_name))) && alive(home, e->d_name, path)) *PUSH(*names, n) = xstrdup(e->d_name);
  if (d) closedir(d);
  if (n) qsort(*names, (size_t)n, sizeof **names, by_name);
  return n;
}

void sessions_print(const char *home) {
  char **names, path[900], about[400];
  int n = sessions_live(home, &names);
  for (int i = 0; i < n; i++) {
    about[0] = 0;
    snprintf(path, sizeof path, "%s/sessions/%s", home, names[i]);
    FILE *f = fopen(path, "r");
    if (f && fgets(about, sizeof about, f)) about[strcspn(about, "\r\n\t")] = 0;
    if (f) fclose(f);
    printf("session\t%s\t%s\n", names[i], about);
    free(names[i]);
  }
  free(names);
}

static void put_field(slice s) {
  putchar('\t');
  for (size_t i = 0; i < s.n; i++) {
    uint8_t c = s.p[i];
    if (c == '\\') fputs("\\\\", stdout);
    else if (c == '\t') fputs("\\t", stdout);
    else if (c == '\n') fputs("\\n", stdout);
    else if (c == '\r') fputs("\\r", stdout);
    else if (c) putchar(c);
  }
}
static void put_z(const char *z) { put_field(sl(z, strlen(z))); }

static pid_t start_node(const session_opts *o, int lock) {
  char p[700];
  pid_t me = getpid(), pid;
  fflush(NULL);
  if ((pid = fork())) {
    close(lock);                                    // the child keeps the lock
    return pid;
  }
  snprintf(p, sizeof p, "%s/node.log", o->home);
  int log = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0600), null = open("/dev/null", O_RDWR);
  dup2(null, 0);
  dup2(null, 1);
  if (log >= 0) dup2(log, 2);
  if (log > 2) close(log);
  if (null > 2) close(null);
  setenv("AGENTSWARM_PARENT", "1", 1);
  _exit(getppid() == me ? o->node_main(o->ctx) : 0);
}

typedef struct { inbox_task t; } held;

int session_run(const session_opts *o) {
  char mine[900], dir[700], inbox_dir[700];
  held *tasks = NULL;
  int ntasks = 0, shown = -1;
  pid_t node = 0;
  int64_t next_beat = 0, next_node = 0, next_any = 0;
  snprintf(dir, sizeof dir, "%s/sessions", o->home);
  snprintf(mine, sizeof mine, "%s/%s", dir, o->name);
  snprintf(inbox_dir, sizeof inbox_dir, "%s/inbox", o->home);
  if (mkdir(dir, 0700) && errno != EEXIST) die("cannot create %s: %s", dir, strerror(errno));
  signal(SIGINT, on_end);
  signal(SIGTERM, on_end);
  signal(SIGPIPE, SIG_IGN);
  FILE *f = fopen(mine, "w");
  if (!f) die("cannot write %s: %s", mine, strerror(errno));
  fprintf(f, "%s\n", o->about ? o->about : "");
  fclose(f);
  printf("online");
  put_z(o->name);
  putchar('\n');
  fflush(stdout);

  while (!ended) {
    struct pollfd in = {.fd = 0, .events = POLLIN};
    char skip[4096];
    if (o->passive) poll(NULL, 0, 150);
    else if (poll(&in, 1, 150) > 0 && read(0, skip, sizeof skip) <= 0) break;   // the host is gone
    int64_t now = mono_ms();
    if (now >= next_beat) {
      next_beat = now + 2000;
      if (utimes(mine, NULL) && (f = fopen(mine, "w"))) fprintf(f, "%s\n", o->about ? o->about : ""), fclose(f);
      char **names;
      int n = sessions_live(o->home, &names);
      for (int i = 0; i < n; i++) free(names[i]);
      free(names);
      if (n != shown) printf("sessions\t%d\n", shown = n);
    }
    if (node && waitpid(node, NULL, WNOHANG) == node) node = 0, next_node = now + 3000;
    int lock;
    if (!node && now >= next_node) {
      next_node = now + 1000;
      if (node_lock(o->home, &lock)) node = start_node(o, lock);
    }

    int direct = 0, any = 0;
    for (int i = 0; i < ntasks;) {
      if (inbox_open(inbox_dir, &tasks[i].t)) {
        if (!strcmp(tasks[i].t.skill, ANY_SESSION)) any++; else direct++;
        i++;
        continue;
      }
      printf("closed\t%s\n", tasks[i].t.id);
      tasks[i] = tasks[--ntasks];
    }
    // One direct task at a time: the conversation of a session does one thing after the other.
    inbox_task t;
    while (!o->passive && ((!direct && inbox_try(inbox_dir, o->name, &t)) ||
                           (any < o->slots && now >= next_any && inbox_try(inbox_dir, ANY_SESSION, &t)))) {
      if (!strcmp(t.skill, ANY_SESSION)) next_any = now + 500 * ++any; else direct++;   // idle sessions are first
      printf("task");
      put_z(t.id);
      put_z(t.skill);
      put_z(t.from);
      put_field(bsl(&t.text));
      putchar('\n');
      buf_free(&t.text);
      *PUSH(tasks, ntasks) = (held){t};
    }
    if (fflush(stdout)) break;
  }
  for (int i = 0; i < ntasks; i++) inbox_reply(inbox_dir, tasks[i].t.id, false, (slice){0});   // another worker can take them
  free(tasks);
  unlink(mine);
  if (node) {
    kill(node, SIGTERM);
    waitpid(node, NULL, 0);
  }
  return 0;
}
