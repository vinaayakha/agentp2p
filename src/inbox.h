// Inbox: a skill for a live agent session, which is not a command that starts for each task.
//   hold    the node writes the task to a file and waits for the reply file
//   take    a session waits for a task and gets it. Many sessions can wait; each task goes to one.
//   reply   the session sends the answer
#ifndef INBOX_H
#define INBOX_H
#include "util.h"

typedef struct { const char *dir, *skill, *from; } inbox;   // from: name or short key of the sender

typedef struct { char id[16], skill[NAME_MAX_LEN + 1], from[SENDER_LEN]; buf text; } inbox_task;

int inbox_hold(const inbox *b);                             // task on stdin, answer on stdout
bool inbox_try(const char *dir, const char *skill, inbox_task *t);   // take the oldest task, if there is one
bool inbox_open(const char *dir, const inbox_task *t);               // false: answered, or the sender left
const char *inbox_reply(const char *dir, const char *id, bool ok, slice answer);   // NULL or an error
#endif
