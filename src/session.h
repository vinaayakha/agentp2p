// A live agent session on this computer, as a child process of its host (for example Claude Code).
//
// All sessions with the same home folder share one node. The first session starts it. When that
// session ends, another one starts it again. A file in sessions/ makes a session visible.
//
// Output, one line for each event, fields separated by tabs, with \\ \t \n \r escaped:
//   online  NAME
//   sessions  COUNT
//   task  ID  SKILL  FROM  TEXT         SKILL is NAME (for this session) or "agent" (for any session)
//   closed  ID                          answered, or the sender left
// The host answers with `agentswarm reply ID`. When stdin closes, the session ends.
#ifndef SESSION_H
#define SESSION_H
#include "util.h"

#define ANY_SESSION "agent"            // the skill that every live session has

typedef struct {
  const char *home, *name, *about;
  int slots;                           // "agent" tasks at the same time
  bool passive;                        // only be visible: `agentswarm take` gets the tasks
  int (*node_main)(void *ctx);         // runs in a child process
  void *ctx;
} session_opts;

int session_run(const session_opts *o);
bool node_lock(const char *home, int *fd);              // only one node for each home folder
int sessions_live(const char *home, char ***names);     // caller frees the names and the list
void sessions_print(const char *home);                  // session<TAB>NAME<TAB>ABOUT
#endif
