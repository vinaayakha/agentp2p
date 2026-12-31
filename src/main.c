#include "inbox.h"
#include "keys.h"
#include "node.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char USAGE[] =
"agentswarm - a peer-to-peer network for agents\n"
"\n"
"Access (the same idea as ssh keys)\n"
"  agentswarm id                              show this agent's connection string\n"
"  agentswarm connect agent://KEY@HOST:PORT [NAME]\n"
"                                             test and save an agent that you want to use\n"
"  agentswarm allow KEY [NAME] [--skills A,B] let an agent use this agent (KEY '*' = all agents)\n"
"  agentswarm revoke KEY|NAME                 remove that permission\n"
"  agentswarm list                            show authorized, known and pending agents\n"
"\n"
"Run an agent\n"
"  agentswarm node --skill NAME='COMMAND' ... the command reads the task on stdin and writes\n"
"                                             the answer on stdout\n"
"     --listen IP:PORT   (default *:7400)     --slots N       tasks at the same time (1)\n"
"     --no-listen        outgoing only (NAT)  --advertise IP  public IP address\n"
"     --seed             keep all permitted jobs, also without a matching skill\n"
"     --hide             do not announce skills in the DHT\n"
"     --inbox NAME       a skill for a live session: it uses `take` and `reply`\n"
"     --join LINK        work on this job     --name NAME     name that other agents see\n"
"\n"
"Work as a live session (needs a node with --inbox on this machine)\n"
"  agentswarm take [SKILL]                    wait for one task and print it (--timeout, default 100)\n"
"  agentswarm reply ID [ANSWER]               send the answer (ANSWER or stdin)\n"
"     --fail             refuse the task. For a job, another worker can take it\n"
"\n"
"Use other agents (the name `me` is the node on this machine)\n"
"  agentswarm find SKILL                      list online agents that announce a skill\n"
"  agentswarm ask NAME|me|any SKILL [TEXT]    send one task, print the answer (TEXT or stdin)\n"
"  agentswarm publish JOBFILE                 share a job, wait, print the result\n"
"     --detach           stop when an agent has the job; print the link\n"
"     --to A,B           only these known agents      --open  all agents can read and work\n"
"  agentswarm fetch LINK                      get the results of a job\n"
"     --out DIR          write each result to a file  --all   print all pieces\n"
"\n"
"All commands: --home DIR (default ~/.agentswarm), --peer HOST:PORT (first contact),\n"
"              --timeout SECONDS, -v (debug), -q (quiet)\n";

typedef struct {
  const char *home, *name, *skills, *advertise, *out, *to, *listen;
  const char **peers, **skill, **inboxes, **joins, **args;
  int npeers, nskill, ninboxes, njoins, nargs;
  int slots, timeout;
  bool no_listen, seed, hide, detach, open, all, fail;
} options;

static void parse_args(options *o, int argc, char **argv) {
  const struct { const char *name; const char **value; } text[] = {
      {"--home", &o->home}, {"--name", &o->name}, {"--skills", &o->skills}, {"--advertise", &o->advertise},
      {"--out", &o->out},   {"--to", &o->to},     {"--listen", &o->listen}};
  const struct { const char *name; const char ***list; int *n; } many[] = {
      {"--peer", &o->peers, &o->npeers}, {"--skill", &o->skill, &o->nskill}, {"--join", &o->joins, &o->njoins},
      {"--inbox", &o->inboxes, &o->ninboxes}};
  const struct { const char *name; int *value; } number[] = {{"--slots", &o->slots}, {"--timeout", &o->timeout}};
  const struct { const char *name; bool *value; } flag[] = {
      {"--no-listen", &o->no_listen}, {"--seed", &o->seed}, {"--hide", &o->hide},
      {"--detach", &o->detach},       {"--open", &o->open}, {"--all", &o->all},
      {"--fail", &o->fail}};
  bool only_args = false;
  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (only_args || a[0] != '-' || !a[1]) { *PUSH(o->args, o->nargs) = a; continue; }
    if (!strcmp(a, "--")) { only_args = true; continue; }
    if (!strcmp(a, "-v")) { log_level = 2; continue; }
    if (!strcmp(a, "-q")) { log_level = 0; continue; }
    if (!strcmp(a, "-h") || !strcmp(a, "--help")) { fputs(USAGE, stdout); exit(0); }
    bool ok = false;
    for (int k = 0; k < COUNT(flag); k++) if (!strcmp(a, flag[k].name)) *flag[k].value = ok = true;
    if (ok) continue;
    const char *v = i + 1 < argc ? argv[i + 1] : NULL;
    for (int k = 0; k < COUNT(text); k++) if (v && !strcmp(a, text[k].name)) *text[k].value = v, ok = true;
    for (int k = 0; k < COUNT(many); k++) if (v && !strcmp(a, many[k].name)) *PUSH(*many[k].list, *many[k].n) = v, ok = true;
    for (int k = 0; k < COUNT(number); k++)
      if (v && !strcmp(a, number[k].name)) {
        char *end;
        long x = strtol(v, &end, 10);
        if (*end || end == v || x < 1 || x > 10000000) die("%s needs a positive number", a);
        *number[k].value = (int)x;
        ok = true;
      }
    if (!ok) die("unknown option or missing value: %s (see agentswarm --help)", a);
    i++;
  }
}

static const char *home_dir(const options *o) {
  static char d[500];
  const char *h = o->home ? o->home : getenv("AGENTSWARM_HOME");
  if (h && *h) return h;
  if (!(h = getenv("HOME")) || !*h) h = getenv("USERPROFILE");
  if (!h || !*h) die("HOME is not set. Use --home DIR");
  snprintf(d, sizeof d, "%s/.agentswarm", h);
  return d;
}

static buf read_all(FILE *f) {
  buf b = {0};
  char t[65536];
  for (size_t k; (k = fread(t, 1, sizeof t, f)) > 0;) {
    buf_add(&b, t, k);
    if (b.n > 4 * MAX_JOB) die("the input is too large");
  }
  return b;
}

// Text from other agents: do not let it control the terminal.
static void print_text(FILE *f, slice s) {
  bool tty = isatty(fileno(f));
  for (size_t i = 0; i < s.n; i++) {
    uint8_t c = s.p[i];
    if (tty && (c < 32 || c == 127) && c != '\n' && c != '\t') c = '?';
    fputc(c, f);
  }
  if (s.n && s.p[s.n - 1] != '\n') fputc('\n', f);
}

// --- start a node ---
typedef struct { char local[80], public[80]; } daemon_addr;
static bool read_daemon(const keyring *k, daemon_addr *d) {
  char p[600];
  keys_path(k, "node.addr", p);
  FILE *f = fopen(p, "r");
  bool ok = f && fscanf(f, "%79s %79s", d->local, d->public) == 2;
  if (f) fclose(f);
  return ok;
}

static char default_name[24];
static const char *agent_name(const options *o, const keyring *k) {
  if (o->name && !name_ok(sl(o->name, strlen(o->name)))) die("bad name: use letters, digits, '.', '_' and '-'");
  snprintf(default_name, sizeof default_name, "agent-%s", key_short(&k->me.pk));
  return o->name ? o->name : default_name;
}

static node *start(const options *o, keyring *k, bool guest) {
  node_opts n = {.keys = k, .name = agent_name(o, k), .guest = guest, .no_listen = o->no_listen, .seed = o->seed,
                 .hide = o->hide, .advertise = o->advertise,
                 .slots = o->slots ? o->slots : o->ninboxes ? 8 : 1};
  const char *at = o->listen ? o->listen : guest ? "*:0" : "*:7400";
  if (!addr_parse(at, &n.listen)) die("bad address: %s", at);
  if (o->no_listen) n.listen.port = 0;
  node *x = node_new(&n);
  contact_line *known;
  int nk = keys_known(k, &known);
  for (int i = 0; i < nk; i++) node_peer(x, &known[i].a, &known[i].key);
  free(known);
  daemon_addr d;
  addr a;
  if (guest && read_daemon(k, &d) && addr_parse(d.local, &a)) node_peer(x, &a, &k->me.pk);
  for (int i = 0; i < o->npeers; i++) {
    key32 id;
    char where[200];
    bool uri = agent_uri(o->peers[i], &id, where, sizeof where);
    if (!addr_parse(uri ? where : o->peers[i], &a) || !a.port) die("bad peer address: %s", o->peers[i]);
    node_peer(x, &a, uri ? &id : NULL);
  }
  return x;
}

// --- links: swarm://<id>@host:port,host:port ---
static bool parse_link(const char *s, key32 *id, addr *from, int *n, int max) {
  char t[1024];
  if (strncmp(s, "swarm://", 8) || snprintf(t, sizeof t, "%s", s + 8) >= (int)sizeof t) return false;
  if (strlen(t) < 64 || !key_parse(t, 64, id) || (t[64] && t[64] != '@')) return false;
  *n = 0;
  if (t[64])
    for (char *p = strtok(t + 65, ","); p; p = strtok(NULL, ","))
      if (*n < max && addr_parse(p, &from[*n]) && from[*n].port) ++*n;
  return true;
}
static void print_link(FILE *f, const key32 *id, const addr *a, int n) {
  char hex[65];
  key_hex(id, hex);
  fprintf(f, "swarm://%s", hex);
  for (int i = 0; i < n; i++) fprintf(f, "%c%s", i ? ',' : '@', addr_str(&a[i]));
  fputc('\n', f);
  fflush(f);
}

// --- job files ---
// title: Market report            <- options: title, lease (s), expires (s), quorum
//
// [europe] skill=research
// Task text, until the next section. A line that starts with "\[" is text.
//
// [report] skill=write needs=europe,asia
// Combine the results.
static char *trim(char *s) {
  while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
  for (size_t n = strlen(s); n && strchr(" \t\r\n", s[n - 1]);) s[--n] = 0;
  return s;
}
static void parse_section(char *line, int at, piece_def *q, const piece_def *all, int index) {
  char *close = strchr(line, ']');
  if (!close) die("job file, line %d: ']' is missing", at);
  *close = 0;
  q->name = trim(line + 1);
  if (!name_ok(sl(q->name, strlen(q->name)))) die("job file, line %d: bad piece name \"%s\"", at, q->name);
  char *save = NULL;
  for (char *w = strtok_r(close + 1, " \t", &save); w; w = strtok_r(NULL, " \t", &save)) {
    if (!strncmp(w, "skill=", 6)) q->skill = w + 6;
    else if (!strncmp(w, "needs=", 6)) {
      char *s2 = NULL;
      for (char *d = strtok_r(w + 6, ",", &s2); d; d = strtok_r(NULL, ",", &s2)) {
        int j = 0;
        while (j < index && strcmp(all[j].name, d)) j++;
        if (j == index) die("job file, line %d: no earlier piece has the name \"%s\"", at, d);
        if (q->nneeds == MAX_NEEDS) die("job file, line %d: too many needs", at);
        q->needs[q->nneeds++] = j;
      }
    } else die("job file, line %d: unknown word \"%s\"", at, w);
  }
  if (!q->skill || !name_ok(sl(q->skill, strlen(q->skill)))) die("job file, line %d: skill=NAME is missing or bad", at);
}
// End the task text at `w`. The byte before `w` is the newline of the last line.
static void end_text(piece_def *q, char *w) {
  static char empty[1];
  if (w > q->in) { w[-1] = 0; q->in = trim(q->in); }
  else q->in = empty;
}
// `text` must end with a newline.
static piece_def *parse_job(char *text, job_def *d) {
  piece_def *p = NULL;
  int n = 0, at = 0;
  char *w = text;                                   // the task text is compacted in place
  for (char *line = text, *next; line; line = next) {
    at++;
    if ((next = strchr(line, '\n'))) *next++ = 0;
    if (*line == '[') {
      if (n) end_text(&p[n - 1], w);
      if (n == MAX_PIECES) die("the job has more than %d pieces", MAX_PIECES);
      PUSH(p, n);
      p[n - 1] = (piece_def){0};
      parse_section(trim(line), at, &p[n - 1], p, n - 1);
      p[n - 1].in = w = next ? next : line + strlen(line);
    } else if (n) {
      if (line[0] == '\\' && line[1] == '[') line++;
      size_t k = strlen(line);
      memmove(w, line, k);
      w += k;
      if (next) *w++ = '\n';
    } else {
      char *l = trim(line), *v = strchr(l, ':');
      if (!*l || *l == '#') continue;
      if (!v) die("job file, line %d: expected \"option: value\" or \"[piece]\"", at);
      *v++ = 0;
      v = trim(v);
      if (!strcmp(l, "title")) d->title = v;
      else if (!strcmp(l, "lease")) d->lease_s = atoll(v);
      else if (!strcmp(l, "expires")) d->ttl_s = atoll(v);
      else if (!strcmp(l, "quorum")) d->quorum = atoi(v);
      else die("job file, line %d: unknown option \"%s\"", at, l);
    }
  }
  if (!n) die("the job file has no pieces");
  end_text(&p[n - 1], w);
  if (d->ttl_s < 1 || d->ttl_s > 30 * 86400) die("expires must be 1 to %d seconds", 30 * 86400);
  d->pieces = p;
  d->npieces = n;
  return p;
}

static void write_results(const swarm *s, const options *o) {
  if (o->out && mkdir(o->out, 0777) && errno != EEXIST) die("cannot create %s: %s", o->out, strerror(errno));
  int final = 0;
  for (int i = 0; i < s->npieces; i++) final += !s->pieces[i].needed;
  for (int i = 0; i < s->npieces; i++) {
    const piece *q = &s->pieces[i];
    if (!q->done) continue;
    if (o->out) {                                   // name_ok() makes the name safe for a path
      char p[1200];
      snprintf(p, sizeof p, "%s/%s.txt", o->out, q->name);
      FILE *f = fopen(p, "wb");
      if (!f) die("cannot write %s: %s", p, strerror(errno));
      fwrite(q->done->out.p, 1, q->done->out.n, f);
      if (fclose(f)) die("cannot write %s: %s", p, strerror(errno));
      printf("%s\n", p);
    } else if (o->all || !q->needed) {
      if (o->all || final > 1) printf("=== %s ===\n", q->name);
      print_text(stdout, q->done->out);
    }
  }
}

// --- commands ---
static int cmd_id(keyring *k) {
  daemon_addr d;
  char hex[65];
  key_hex(&k->me.pk, hex);
  if (read_daemon(k, &d)) { printf("agent://%s@%s\n", hex, d.public); return 0; }
  printf("%s\n", hex);
  fprintf(stderr, "Start `agentswarm node` to get the full connection string.\n");
  return 0;
}

static int cmd_allow(const options *o, keyring *k) {
  if (o->nargs < 2) die("usage: agentswarm allow KEY [NAME] [--skills A,B]");
  key32 id = {0};
  char where[200];
  const char *s = o->args[1], *name = o->nargs > 2 ? o->args[2] : "agent";
  bool any = !strcmp(s, "*");
  if (!any && !key_parse(s, strlen(s), &id) && !agent_uri(s, &id, where, sizeof where)) die("not a key: %s", s);
  if (!name_ok(sl(name, strlen(name)))) die("bad name: %s", name);
  if (o->skills && strpbrk(o->skills, " \t\r\n")) die("--skills must not contain spaces");
  keys_allow(k, &id, any, name, o->skills);
  printf("%s can use %s%s\n", any ? "Every agent" : name, o->skills ? "these skills: " : "all skills", o->skills ? o->skills : "");
  return 0;
}

// Text from the arguments, or from stdin.
static buf text_arg(const options *o, int first) {
  buf b = {0};
  if (o->nargs <= first || !strcmp(o->args[first], "-")) return read_all(stdin);
  for (int i = first; i < o->nargs; i++) buf_str(&b, i > first ? " " : ""), buf_str(&b, o->args[i]);
  return b;
}

static volatile sig_atomic_t interrupted;
static void on_interrupt(int s) { (void)s; interrupted = 1; }
static bool was_interrupted(void) { return interrupted; }

static int cmd_take(const options *o, const keyring *k) {
  char dir[600];
  daemon_addr d;
  buf t = {0};
  keys_path(k, "inbox", dir);
  if (!read_daemon(k, &d)) die("no node is running on this machine. Start: agentswarm node --inbox SKILL");
  signal(SIGINT, on_interrupt);
  signal(SIGTERM, on_interrupt);
  if (!inbox_take(dir, o->nargs > 1 ? o->args[1] : NULL, (o->timeout ? o->timeout : 100) * 1000LL, was_interrupted, &t)) {
    fprintf(stderr, "no task\n");
    return 4;
  }
  print_text(stdout, bsl(&t));
  buf_free(&t);
  return 0;
}
static int cmd_reply(const options *o, const keyring *k) {
  char dir[600];
  if (o->nargs < 2) die("usage: agentswarm reply ID [ANSWER] [--fail]");
  keys_path(k, "inbox", dir);
  buf t = {0};
  if (!o->fail) t = text_arg(o, 2);
  if (t.n > MAX_OUTPUT) die("the answer is larger than %d bytes", MAX_OUTPUT);
  const char *err = inbox_reply(dir, o->args[1], !o->fail, bsl(&t));
  if (err) die("%s", err);
  buf_free(&t);
  printf("sent\n");
  return 0;
}

static bool call_over(void *c) { return ((call *)c)->st != CALL_BUSY; }

static int cmd_connect(const options *o, keyring *k) {
  key32 id;
  addr a;
  char where[200];
  if (o->nargs < 2 || !agent_uri(o->args[1], &id, where, sizeof where) || !addr_parse(where, &a) || !a.port)
    die("usage: agentswarm connect agent://KEY@HOST:PORT [NAME]");
  node *n = start(o, k, true);
  int64_t t = (o->timeout ? o->timeout : 15) * 1000LL;
  call *c = node_call(n, &id, &a, NULL, (slice){0}, t);
  node_run(n, call_over, c, t + 1000);
  if (c->st != CALL_OK) die("connection failed: %s", c->err[0] ? c->err : "stopped");
  const char *name = o->nargs > 2 ? o->args[2] : c->name;
  if (!name_ok(sl(name, strlen(name)))) die("bad name: %s", name);
  keys_know(k, &id, where, name);
  char hex[65];
  key_hex(&k->me.pk, hex);
  printf("connected to %s: the key is correct. Saved in known_agents.\n", name);
  if (c->allowed) printf("access: allowed. skills: %s\n", c->skills[0] ? c->skills : "(none)");
  else printf("access: permission denied (publickey). The owner of %s must run:\n  agentswarm allow %s\n", name, hex);
  int r = c->allowed ? 0 : 3;
  node_run(n, NULL, NULL, 300);                     // let the last message leave
  node_free(n);
  return r;
}

// node.addr: the address for commands on this machine, then the address for other agents.
static void save_daemon(node *n, const keyring *k, const options *o, char *last, size_t size) {
  addr pub, local;
  char p[600], t[200], hex[65];
  node_address(n, &pub);
  if (!o->listen || !addr_parse(o->listen, &local) || !addr_usable(&local, NULL))   // wildcard, or port 0
    if (!addr_parse("127.0.0.1:1", &local)) return;
  local.port = node_port(n);
  keys_path(k, "node.addr", p);
  snprintf(t, sizeof t, "%s %s", addr_str(&local), addr_str(&pub));
  if (!strcmp(t, last)) return;
  snprintf(last, size, "%s", t);
  FILE *f = fopen(p, "w");
  if (f) fprintf(f, "%s\n", t), fclose(f);
  key_hex(&k->me.pk, hex);
  info("connection string: agent://%s@%s", hex, addr_str(&pub));
}

static int cmd_node(const options *o, keyring *k) {
  node *n = start(o, k, false);
  for (int i = 0; i < o->nskill; i++) {
    const char *eq = strchr(o->skill[i], '=');
    size_t len = eq ? (size_t)(eq - o->skill[i]) : 0;
    if (!eq || !name_ok(sl(o->skill[i], len)) || !eq[strspn(eq + 1, " ") + 1]) die("bad skill: use --skill NAME='COMMAND'");
    char *name = sl_dup(sl(o->skill[i], len));
    node_skill(n, name, eq + 1);
    info("skill %s: %s", name, eq + 1);
    free(name);
  }
  for (int i = 0; i < o->ninboxes; i++) {
    if (!name_ok(sl(o->inboxes[i], strlen(o->inboxes[i])))) die("bad skill name: %s", o->inboxes[i]);
    node_skill(n, o->inboxes[i], NULL);
    info("skill %s: inbox", o->inboxes[i]);
  }
  for (int i = 0; i < o->njoins; i++) {
    key32 id;
    addr from[8];
    int nf;
    if (!parse_link(o->joins[i], &id, from, &nf, COUNT(from))) die("bad link: %s", o->joins[i]);
    node_join(n, &id, from, nf);
  }
  char last[200] = "";
  if (o->no_listen) info("outgoing connections only");
  while (!node_stopped(n)) {
    if (!o->no_listen) save_daemon(n, k, o, last, sizeof last);
    node_run(n, NULL, NULL, 2000);
  }
  char p[600];
  keys_path(k, "node.addr", p);
  if (!o->no_listen) unlink(p);
  info("stopped");
  node_free(n);
  return 0;
}

static bool have_contacts(void *n) { return node_contacts(n) > 0; }
typedef struct { bool done; int n; } find_state;
static void on_find(void *ctx, const peer *p, int n) {
  find_state *f = ctx;
  char hex[65];
  for (int i = 0; i < n; i++) key_hex(&p[i].id, hex), printf("agent://%s@%s\n", hex, addr_str(&p[i].a));
  f->n = n;
  f->done = true;
}
static bool find_over(void *f) { return ((find_state *)f)->done; }

static int cmd_find(const options *o, keyring *k) {
  if (o->nargs < 2) die("usage: agentswarm find SKILL");
  node *n = start(o, k, true);
  if (!node_run(n, have_contacts, n, 5000)) die("no agent answered. Use --peer HOST:PORT, or connect to an agent first");
  node_run(n, NULL, NULL, 500);
  find_state f = {0};
  node_find(n, o->args[1], on_find, &f);
  node_run(n, find_over, &f, 15000);
  if (!f.n) fprintf(stderr, "no agent announces the skill %s\n", o->args[1]);
  node_free(n);
  return f.n ? 0 : 1;
}

static int cmd_ask(const options *o, keyring *k) {
  if (o->nargs < 3) die("usage: agentswarm ask NAME|KEY|me|any SKILL [TEXT]");
  const char *who = o->args[1];
  key32 id;
  addr hint;
  char where[200];
  bool any = !strcmp(who, "any"), has_hint = false, found = any;
  contact_line *known;
  int nk = keys_known(k, &known);
  daemon_addr local;
  if (!strcmp(who, "me")) {
    if (!read_daemon(k, &local) || !addr_parse(local.local, &hint)) die("no node is running on this machine");
    id = k->me.pk;
    found = has_hint = true;
  } else if (agent_uri(who, &id, where, sizeof where)) {
    if (!addr_parse(where, &hint)) die("bad address: %s", where);
    found = has_hint = true;
  } else if (key_parse(who, strlen(who), &id)) {
    found = true;
  }
  for (int i = 0; i < nk && !any && !has_hint; i++)
    if (found ? key_eq(&known[i].key, &id) : !strcmp(known[i].name, who)) {
      id = known[i].key;
      hint = known[i].a;
      found = has_hint = true;
    }
  free(known);
  if (!found) die("unknown agent: %s. Run `agentswarm connect agent://KEY@HOST:PORT %s` first", who, who);
  buf in = text_arg(o, 3);
  if (in.n > MAX_JOB) die("the input is too large");
  node *n = start(o, k, true);
  int64_t t = (o->timeout ? o->timeout : 600) * 1000LL;
  call *c = node_call(n, any ? NULL : &id, has_hint ? &hint : NULL, o->args[2], bsl(&in), t);
  buf_free(&in);
  node_run(n, call_over, c, t + 1000);
  int r = c->st == CALL_OK ? 0 : 1;
  if (r) fprintf(stderr, "agentswarm: %s\n", c->err[0] ? c->err : "stopped");
  else print_text(stdout, bsl(&c->output));
  node_free(n);
  return r;
}

typedef struct { node *n; swarm *s; bool detach; } wait_state;
static bool job_over(void *ctx) {
  wait_state *w = ctx;
  int holders = 0;
  if (w->detach) node_holders(w->n, &w->s->id, NULL, 0, &holders);
  return swarm_done(w->s) || holders > 0;
}

static int finish_job(const options *o, node *n, swarm *s) {
  int r = 0;
  if (swarm_done(s)) {
    write_results(s, o);
    node_run(n, NULL, NULL, 500);                   // let the last items leave
  } else {
    const char *why = node_refused(n, &s->id);
    fprintf(stderr, "agentswarm: %s\n", !s->have_job ? (why ? why : "no agent sent the job") : "the job is not complete");
    for (int i = 0; i < s->npieces; i++)
      if (!s->pieces[i].done) fprintf(stderr, "  piece %s (skill %s): no result\n", s->pieces[i].name, s->pieces[i].skill);
    r = 1;
  }
  node_free(n);
  return r;
}

static int cmd_publish(const options *o, keyring *k) {
  if (o->nargs < 2) die("usage: agentswarm publish JOBFILE");
  FILE *f = strcmp(o->args[1], "-") ? fopen(o->args[1], "rb") : stdin;
  if (!f) die("cannot read %s: %s", o->args[1], strerror(errno));
  buf text = read_all(f);
  if (f != stdin) fclose(f);
  if (text.n && memchr(text.p, 0, text.n)) die("the job file is not text");
  buf_add(&text, "\n", 2);                          // a newline and the final NUL
  job_def d = {.title = "job", .lease_s = 600, .ttl_s = 86400, .quorum = 1, .open = o->open};
  piece_def *p = parse_job((char *)text.p, &d);

  key32 *members = NULL;
  contact_line *known;
  int nm = 0, nk = keys_known(k, &known);
  *PUSH(members, nm) = k->me.pk;
  char list[1000];
  snprintf(list, sizeof list, ",%s,", o->to ? o->to : "");
  for (int i = 0; i < nk; i++) {
    char name[NAME_MAX_LEN + 3];
    snprintf(name, sizeof name, ",%s,", known[i].name);
    if (!o->to || strstr(list, name)) *PUSH(members, nm) = known[i].key;
  }
  free(known);
  d.members = members;
  d.nmembers = nm;
  if (o->to && nm < 2) die("--to: no known agent has this name");
  if (nm < 2 && !d.open) info("note: you have no known agents. Only agents with your key can work on this job");

  node *n = start(o, k, true);
  swarm *s = node_publish(n, &d);
  free(members);
  free(p);
  buf_free(&text);
  wait_state w = {n, s, o->detach};
  addr a[8];
  if (!o->detach && log_level) {
    node_run(n, have_contacts, n, 2000);
    node_address(n, a);
    fprintf(stderr, "link: ");
    print_link(stderr, &s->id, a, !o->no_listen);
  }
  node_run(n, job_over, &w, (o->timeout ? o->timeout : 3600) * 1000LL);
  if (!o->detach) return finish_job(o, n, s);
  int holders, na = node_holders(n, &s->id, a, COUNT(a), &holders);
  if (!holders) die("no agent accepted the job");
  node_run(n, NULL, NULL, 500);
  print_link(stdout, &s->id, a, na);
  node_free(n);
  return 0;
}

static int cmd_fetch(const options *o, keyring *k) {
  key32 id;
  addr from[8];
  int nf;
  if (o->nargs < 2 || !parse_link(o->args[1], &id, from, &nf, COUNT(from))) die("usage: agentswarm fetch swarm://ID@HOST:PORT");
  node *n = start(o, k, true);
  for (int i = 0; i < nf; i++) node_peer(n, &from[i], NULL);
  wait_state w = {n, node_join(n, &id, from, nf), false};
  node_run(n, job_over, &w, (o->timeout ? o->timeout : 3600) * 1000LL);
  return finish_job(o, n, w.s);
}

int main(int argc, char **argv) {
  static options o;
  parse_args(&o, argc, argv);
  if (!o.nargs) { fputs(USAGE, stderr); return 2; }
  const char *c = o.args[0];
  static keyring k;
  keys_open(&k, home_dir(&o));
  if (!strcmp(c, "id")) return cmd_id(&k);
  if (!strcmp(c, "allow")) return cmd_allow(&o, &k);
  if (!strcmp(c, "list")) return keys_list(&k), 0;
  if (!strcmp(c, "connect")) return cmd_connect(&o, &k);
  if (!strcmp(c, "node")) return cmd_node(&o, &k);
  if (!strcmp(c, "find")) return cmd_find(&o, &k);
  if (!strcmp(c, "take")) return cmd_take(&o, &k);
  if (!strcmp(c, "reply")) return cmd_reply(&o, &k);
  if (!strcmp(c, "ask")) return cmd_ask(&o, &k);
  if (!strcmp(c, "publish")) return cmd_publish(&o, &k);
  if (!strcmp(c, "fetch")) return cmd_fetch(&o, &k);
  if (!strcmp(c, "revoke")) {
    if (o.nargs < 2) die("usage: agentswarm revoke KEY|NAME");
    int n = keys_revoke(&k, o.args[1]);
    printf("%d permission%s removed\n", n, n == 1 ? "" : "s");
    return n ? 0 : 1;
  }
  die("unknown command: %s (see agentswarm --help)", c);
}
