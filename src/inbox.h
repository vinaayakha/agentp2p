// Inbox: a skill for a live agent session, which is not a command that starts for each task.
//   hold    the node writes the task to a file and waits for the reply file
//   take    a session waits for a task and gets it. Many sessions can wait; each task goes to one.
//   reply   the session sends the answer
#ifndef INBOX_H
#define INBOX_H
#include "util.h"

typedef struct { const char *dir, *skill, *from; } inbox;   // from: name or short key of the sender

int inbox_hold(const inbox *b);                             // task on stdin, answer on stdout
// Returns false when no task arrived in time. *text: a header, then the task.
bool inbox_take(const char *dir, const char *skill, int64_t limit_ms, bool (*stopped)(void), buf *text);
const char *inbox_reply(const char *dir, const char *id, bool ok, slice answer);   // NULL or an error
#endif
