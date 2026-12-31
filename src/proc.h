// A child process that does one task: the task is on stdin, the answer is on stdout.
#ifndef PROC_H
#define PROC_H
#include "util.h"
#include <sys/types.h>

typedef struct {
  uint64_t id;
  pid_t pid;
  int in, out;              // our pipe ends, or -1
  buf input, output;
  size_t in_at;
  int64_t deadline, exited; // exited: time of exit, or 0
  int status;
  char err[80];             // empty on success
} proc;

typedef struct { const char *skill, *from, *piece; } proc_env;

typedef int (*proc_fn)(const void *ctx);            // runs in the child in place of a command

char **split_command(const char *cmd);              // supports '..', ".." and backslash
proc *proc_start(char **argv, proc_fn fn, const void *ctx, buf *input, const proc_env *env, int64_t timeout_ms);
void proc_io(proc *p, size_t max_out);
bool proc_finished(proc *p);                        // call often; true when the result is final
void proc_free(proc *p);                            // kills the process group when it still runs
#endif
