#include "proc.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __COSMOPOLITAN__
#include <cosmo.h>
#endif

static uint64_t ids;

char **split_command(const char *cmd) {
  char **v = NULL;
  int n = 0;
  for (const char *p = cmd;;) {
    while (*p == ' ' || *p == '\t' || *p == '\n') p++;
    if (!*p) break;
    buf w = {0};
    for (char q = 0; *p && (q || (*p != ' ' && *p != '\t' && *p != '\n')); p++) {
      if (q ? *p == q : (*p == '\'' || *p == '"')) q = q ? 0 : *p;
      else if (*p == '\\' && q != '\'' && p[1]) buf_c(&w, *++p);
      else buf_c(&w, *p);
    }
    buf_c(&w, 0);
    *PUSH(v, n) = (char *)w.p;
  }
  *PUSH(v, n) = NULL;
  return v;
}

proc *proc_start(char **argv, proc_fn fn, const void *ctx, buf *input, const proc_env *env, int64_t timeout_ms) {
  proc *p = xmalloc(sizeof *p);
  p->id = ++ids;
  p->in = p->out = -1;
  p->input = *input;
  *input = (buf){0};
  p->deadline = mono_ms() + timeout_ms;
  int a[2], b[2];
  if (pipe(a)) goto fail;
  if (pipe(b)) { close(a[0]); close(a[1]); goto fail; }
  for (int i = 0; i < 2; i++) {
    fcntl(a[i], F_SETFD, FD_CLOEXEC);
    fcntl(b[i], F_SETFD, FD_CLOEXEC);
  }
  fflush(NULL);
  p->pid = fork();
  if (p->pid < 0) {
    for (int i = 0; i < 2; i++) close(a[i]), close(b[i]);
    goto fail;
  }
  if (!p->pid) {
    setpgid(0, 0);
    dup2(a[0], 0);
    dup2(b[1], 1);
    signal(SIGPIPE, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    if (fn) {
      for (int i = 3; i < 1024; i++) close(i);      // no exec: close the sockets of the node here
      int code = fn(ctx);
      _exit(fflush(stdout) ? 1 : code);
    }
    setenv("AGENTSWARM_SKILL", env->skill, 1);
    setenv("AGENTSWARM_FROM", env->from, 1);
    setenv("AGENTSWARM_PIECE", env->piece, 1);
#ifdef __COSMOPOLITAN__
    // Cosmopolitan on Windows starts /C/dir/program, not C:\\dir\\program.
    if (IsWindows() && argv[0][0] && argv[0][1] == ':') {
      argv[0][1] = argv[0][0];
      argv[0][0] = '/';
      for (char *c = argv[0]; *c; c++) if (*c == '\\') *c = '/';
    }
#endif
    execvp(argv[0], argv);
    fprintf(stderr, "[agentswarm] cannot run %s: %s\n", argv[0], strerror(errno));
    _exit(127);
  }
  setpgid(p->pid, p->pid);
  close(a[0]);
  close(b[1]);
  p->in = a[1];
  p->out = b[0];
  fcntl(p->in, F_SETFL, O_NONBLOCK);
  fcntl(p->out, F_SETFL, O_NONBLOCK);
  return p;
fail:
  p->pid = 0;
  p->exited = 1;
  snprintf(p->err, sizeof p->err, "cannot start a process: %s", strerror(errno));
  return p;
}

static void shut(int *fd) {
  if (*fd >= 0) close(*fd);
  *fd = -1;
}

void proc_io(proc *p, size_t max_out) {
  while (p->in >= 0) {
    if (p->in_at == p->input.n) { shut(&p->in); break; }
    ssize_t n = write(p->in, p->input.p + p->in_at, p->input.n - p->in_at);
    if (n > 0) p->in_at += (size_t)n;
    else if (errno == EAGAIN || errno == EWOULDBLOCK) break;
    else if (errno != EINTR) shut(&p->in);          // the process does not read its input: permitted
  }
  uint8_t t[16384];
  while (p->out >= 0) {
    ssize_t n = read(p->out, t, sizeof t);
    if (n > 0) {
      buf_add(&p->output, t, (size_t)n);
      if (p->output.n > max_out && !p->err[0]) {
        snprintf(p->err, sizeof p->err, "the output is larger than %zu bytes", max_out);
        p->deadline = 0;
        break;
      }
    } else if (n == 0) shut(&p->out);
    else if (errno == EAGAIN || errno == EWOULDBLOCK) break;
    else if (errno != EINTR) shut(&p->out);
  }
}

bool proc_finished(proc *p) {
  int64_t now = mono_ms();
  if (!p->exited && waitpid(p->pid, &p->status, WNOHANG) == p->pid) {
    p->exited = now;
    if (p->err[0]) {}
    else if (WIFSIGNALED(p->status)) snprintf(p->err, sizeof p->err, "stopped by signal %d", WTERMSIG(p->status));
    else if (WEXITSTATUS(p->status)) snprintf(p->err, sizeof p->err, "exit status %d", WEXITSTATUS(p->status));
  }
  if (p->exited) return p->out < 0 || p->err[0] || now - p->exited > 1000;  // time to read the rest
  if (now < p->deadline) return false;
  if (!p->err[0]) snprintf(p->err, sizeof p->err, "time limit reached");
  return true;
}

void proc_free(proc *p) {
  if (p->pid > 0) {
    kill(-p->pid, SIGKILL);                         // also stops children that the agent left behind
    if (!p->exited) {
      kill(p->pid, SIGKILL);
      waitpid(p->pid, NULL, 0);
    }
  }
  shut(&p->in);
  shut(&p->out);
  buf_free(&p->input);
  buf_free(&p->output);
  free(p);
}
