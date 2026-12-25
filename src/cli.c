#include <poll.h>
/* ------------------------------------------------------------ programs: pure run on a record entry (docs/programs.md)
 * A command-line program is a step function over two records the program declares, bound by field name like the
 * host's (docs/architecture.md): (def main ((x I)) O ...).  Every field is optional; any other is refused.
 *   I: (args (arr bytes)) (env (arr bytes)) (stdin bytes) (now int) (entropy bytes) (step int) (state T)
 *      (files (arr F)) (wrote (arr int)) (dirs (arr D)) (removed made renamed (arr int)) (stats (arr S)) (ran (arr Q)) (chunk bytes) (eof int)
 *   O: (out bytes) (err bytes) (code int) (again int) (state T) (read (arr bytes)) (write (arr W)) (list (arr bytes))
 *      (mkdir remove stat (arr bytes)) (rename (arr M)) (exec (arr P)) (jobs int) (pull int) (fetch (arr H)), with (fetched (arr R)) in;
 *      (work (arr W)), mapped by ENTRY.work, with (done (arr R)) in; (symlink (arr M)) (chmod (arr C)), with (linked chmodded (arr int)) in;
 *      (dial (arr T)): TCP exchanges, with (dialed (arr X)) in;
 *      field lists in docs/programs.md
 *   F: (path bytes) (ok int) (data bytes)     W: (path bytes) (data bytes) (append int)
 *   D: (path bytes) (ok int) (names (arr bytes)) (kinds (arr int)): 1 for a directory, 0 for anything else
 * The runtime writes out and err, performs the writes in order, then the reads and listings, and calls the entry
 * again while again != 0, with their results and the state.  The entry stays a pure function of its argument, so a
 * test calls it on a literal record and every effect is a value a test can inspect.  Between steps the state is
 * copied out of the arena by its type (sharing kept) and the arena is reset, so memory is bounded by one step's
 * work plus the state. */
typedef struct { Def *r; int args, env, in, now, entropy, step, state, files, wrote, dirs, removed, made, renamed, stats, ran, chunk, eof, fetched, done, chmodded, linked, dialed, spans, kids, listening, conns, tty, cols, rows, sigs, clock, pid, locked; } CliIn;
typedef struct { Def *r; int out, err, code, again, state, read, write, list, remove, mkdir, rename, stat, exec, pull, fetch, jobs, work, chmod, symlink, dial, span, sleep, partial, start, feed, kill, wait, listen, reply, raw, lock, unlock; } CliOut;
static volatile int cli_sigs; /* signals received since the last step (cli_sig, below) */
static int cli_ty_arr_bytes(int t) { return tkind[t] == 2 && telem[t] == T_BYTES; }
static Def *cli_rec(int t) { return tkind[t] == 3 && defs[telem[t]] && !defs[telem[t]]->nv ? defs[telem[t]] : NULL; }
/* the element record of an (arr R) field: each field must be one of names[] with types tys[]; idx[k] = its position */
static void cli_elem(int t, const char *fld, const char **names, const int *tys, int n, int *idx) {
    Def *r = tkind[t] == 2 ? cli_rec(telem[t]) : NULL; if (!r) die("run: field %s must be an (arr R) of a record", fld);
    for (int k = 0; k < n; k++) idx[k] = -1;
    for (int i = 0; i < r->nf; i++) { int k = 0; for (; k < n; k++) if (!strcmp(sym_name[r->fname[i]], names[k])) break;
        if (k == n || r->fty[i] != tys[k]) { char m[256]; int o = 0; for (int j = 0; j < n; j++) o += snprintf(m + o, sizeof m - o, "%s%s", j ? ", " : "", names[j]);
            die("run: record %s (field %s) may have only %s, with their types in docs/programs.md", sym_name[r->sym], fld, m); }
        idx[k] = i; }
}
static int cli_has_db(int t, int depth) { if (depth > 64) die("run: state type nests too deeply"); if (tkind[t] == 4) return 1; if (tkind[t] == 2) return cli_has_db(telem[t], depth + 1);
    if (tkind[t] == 3) { Def *r = defs[telem[t]]; if (r->nv) { for (int v = 0; v < r->nv; v++) for (int i = 0; i < r->vnf[v]; i++) if (cli_has_db(r->vfty[v][i], depth + 1)) return 1; }
        else for (int i = 0; i < r->nf; i++) if (cli_has_db(r->fty[i], depth + 1)) return 1; } return 0; }
/* blocks outside the arena (malloc), same layout; a generation is freed once the next state is copied out */
/* blocks outside the arena (malloc), same layout; a generation is freed once the next state is copied out.  A
 * generation is a list of 1 MB chunks filled by a bump pointer (larger blocks get their own), so copying a state of a
 * million small values costs no malloc each and freeing it a few frees */
static void **cli_gen[2]; static size_t cli_ng[2], cli_cap[2]; static int cli_cur; static char *cli_bp[2], *cli_be[2];
static void *cli_gnew(size_t sz) { int g = cli_cur; void *p = xmalloc(sz);
    if (cli_ng[g] == cli_cap[g]) { cli_cap[g] = cli_cap[g] ? 2 * cli_cap[g] : 256; cli_gen[g] = realloc(cli_gen[g], cli_cap[g] * sizeof(void *)); }
    cli_gen[g][cli_ng[g]++] = p; return p; }
static i64 cli_block(i64 len, int byte) { size_t sz = byte ? (len + 15) & ~7 : 8 + 8 * len; if (sz < 16) sz = 16; int g = cli_cur; i64 *p;
    if (sz > 65536) p = cli_gnew(sz);
    else { if ((size_t)(cli_be[g] - cli_bp[g]) < sz) { cli_bp[g] = cli_gnew(1 << 20); cli_be[g] = cli_bp[g] + (1 << 20); } p = (i64 *)cli_bp[g]; cli_bp[g] += sz; }
    memset(p, 0, sz); *p = len; return (i64)p; }
static size_t cli_mh(i64 v) { u64 x = (u64)v * 0x9E3779B97F4A7C15ull; return (size_t)(x ^ x >> 29); } /* memo slot of a pointer */
static i64 cli_bytes(const char *s, size_t n, int heap) { i64 p = heap ? cli_block(n, 1) : arena_block(n, 1); memcpy((u8 *)p + 8, s, n); return p; }
/* the zero value of a type: 0, "", [], every field zero, a sum's first variant */
static i64 cli_zero(int t, int depth) {
    if (depth > 64) die("run: state type nests too deeply");
    if (tkind[t] == 0 || tkind[t] == 4) return 0; if (tkind[t] == 1) return cli_block(0, 1); if (tkind[t] == 2) return cli_block(0, 0);
    Def *r = defs[telem[t]];
    if (r->nv) { i64 p = cli_block(1 + r->vnf[0], 0); ((i64 *)p)[1] = 0; for (int i = 0; i < r->vnf[0]; i++) ((i64 *)p)[2 + i] = cli_zero(r->vfty[0][i], depth + 1); return p; }
    i64 p = cli_block(r->nf, 0); for (int i = 0; i < r->nf; i++) ((i64 *)p)[1 + i] = cli_zero(r->fty[i], depth + 1); return p;
}
/* copy a value of type t to the heap, keeping sharing (a DAG stays a DAG) */
static i64 *cli_memo; static size_t cli_mcap, cli_mused;
static i64 *cli_dbs[2]; static size_t cli_nd[2], cli_dcap[2]; /* db roots a generation holds: kept on copy, released with it */
static i64 cli_copy(i64 v, int t) {
    if (tkind[t] == 0) return v;
    if (tkind[t] == 4) { i64 k = db_keep(v); if (k) { int g = cli_cur; if (cli_nd[g] == cli_dcap[g]) cli_dbs[g] = realloc(cli_dbs[g], (cli_dcap[g] = cli_dcap[g] ? 2 * cli_dcap[g] : 16) * sizeof(i64)); cli_dbs[g][cli_nd[g]++] = k; } return k; }
    size_t h = cli_mh(v) & (cli_mcap - 1);
    for (; cli_memo[2 * h]; h = (h + 1) & (cli_mcap - 1)) if (cli_memo[2 * h] == v) return cli_memo[2 * h + 1];
    i64 n = *(i64 *)v, p;
    if (tkind[t] == 1) p = cli_bytes((const char *)v + 8, n, 1);
    else { p = cli_block(n, 0); Def *r = tkind[t] == 3 ? defs[telem[t]] : NULL;
        if (r && r->nv) { i64 tag = ((i64 *)v)[1]; ((i64 *)p)[1] = tag; for (int i = 0; i < r->vnf[tag]; i++) ((i64 *)p)[2 + i] = cli_copy(((i64 *)v)[2 + i], r->vfty[tag][i]); }
        else for (i64 i = 0; i < n; i++) ((i64 *)p)[1 + i] = cli_copy(((i64 *)v)[1 + i], r ? r->fty[i] : telem[t]); }
    /* the table may have grown during the recursive copy: probe again */
    h = cli_mh(v) & (cli_mcap - 1); while (cli_memo[2 * h]) h = (h + 1) & (cli_mcap - 1);
    cli_memo[2 * h] = v; cli_memo[2 * h + 1] = p;
    if (++cli_mused * 2 > cli_mcap) { /* rehash */ i64 *o = cli_memo; size_t oc = cli_mcap; cli_mcap *= 2; cli_memo = calloc(2 * cli_mcap, sizeof(i64)); cli_mused = 0;
        for (size_t i = 0; i < oc; i++) if (o[2 * i]) { size_t g = cli_mh(o[2 * i]) & (cli_mcap - 1); while (cli_memo[2 * g]) g = (g + 1) & (cli_mcap - 1); cli_memo[2 * g] = o[2 * i]; cli_memo[2 * g + 1] = o[2 * i + 1]; cli_mused++; }
        free(o); }
    return p;
}
static char *cli_slurp(int fd, const char *path, size_t *n) { /* the whole file, or NULL */
    if (path && (fd = open(path, O_RDONLY)) < 0) return NULL;
    struct stat st; if (path && (fstat(fd, &st) || S_ISDIR(st.st_mode))) { close(fd); return NULL; }
    size_t cap = 65536, k = 0; char *b = xmalloc(cap);
    for (;;) { if (k == cap) b = realloc(b, cap *= 2); ssize_t r = read(fd, b + k, cap - k); if (r < 0 && errno == EINTR) continue; if (r < 0) { if (path) close(fd); free(b); return NULL; } if (!r) break; k += r; }
    if (path) close(fd); *n = k; return b;
}
/* a whole file (path) or stream (fd) as a bytes block, in the arena or (heap) the current generation: a regular file is
 * read straight into a block of its size, anything else through cli_slurp.  -1 if it cannot be read */
static i64 cli_readb(int fd, const char *path, int heap) {
    if (path && (fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) return -1;
    struct stat st; if (fstat(fd, &st) || S_ISDIR(st.st_mode)) { if (path) close(fd); return -1; }
    if (S_ISREG(st.st_mode) && st.st_size > 0) { i64 n = st.st_size, p = heap ? cli_block(n, 1) : arena_block(n, 1), k = 0;
        while (k < n) { ssize_t r = read(fd, (char *)p + 8 + k, n - k); if (r < 0 && errno == EINTR) continue; if (r < 0) { if (path) close(fd); return -1; } if (!r) break; k += r; }
        *(i64 *)p = k; if (path) close(fd); return p; }
    /* a pipe: 1 MB pieces, then one copy into a block of the total (no doubling copies, peak twice the data) */
    char **pc = NULL; size_t np = 0, last = 0, tot = 0; int bad = 0;
    for (;;) { if (!np || last == 1 << 20) { pc = realloc(pc, (np + 1) * sizeof *pc); pc[np++] = xmalloc(1 << 20); last = 0; }
        ssize_t r = read(fd, pc[np - 1] + last, (1 << 20) - last); if (r < 0 && errno == EINTR) continue; if (r < 0) { bad = 1; break; } if (!r) break; last += r; tot += r; }
    if (path) close(fd); i64 p = -1;
    if (!bad) { p = heap ? cli_block(tot, 1) : arena_block(tot, 1); for (size_t i = 0, o = 0; i < np; i++) { size_t k = i + 1 < np ? (size_t)1 << 20 : last; memcpy((char *)p + 8 + o, pc[i], k); o += k; } }
    for (size_t i = 0; i < np; i++) free(pc[i]); free(pc); return p; }
static void cli_put(int fd, i64 b) { const char *p = (const char *)b + 8; i64 n = *(i64 *)b; while (n > 0) { ssize_t r = write(fd, p, n); if (r < 0 && errno == EINTR) continue; if (r <= 0) return; p += r; n -= r; } }
static int cli_strcmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static int cli_namecmp(const void *a, const void *b) { return strcmp(*(char *const *)a + 1, *(char *const *)b + 1); } /* listed names, after their kind byte */
static int cli_cpath(i64 p, char *path);
/* one span read: len bytes of a file from byte at (at < 0: from the end), clamped to the file; v = path ok at data size.
 * Only the asked bytes are read (pread), so a program can walk a file of any size, or its end, a span at a time. */
static void cli_span(i64 p, i64 at, i64 len, i64 *v) {
    char path[4096]; int fd = cli_cpath(p, path) ? open(path, O_RDONLY) : -1; struct stat st; v[3] = arena_block(0, 1);
    if (fd < 0) return; if (fstat(fd, &st) || S_ISDIR(st.st_mode)) { close(fd); return; }
    i64 sz = S_ISREG(st.st_mode) ? st.st_size : 0, off = at < 0 ? sz + at : at; if (off < 0) off = 0; if (S_ISREG(st.st_mode) && off > sz) off = sz;
    i64 want = len < 0 ? 0 : len; if (S_ISREG(st.st_mode) && want > sz - off) want = sz - off; if (want > (1 << 30)) want = 1 << 30;
    i64 d = arena_block(want, 1), got = 0; int ok = 1;
    while (got < want) { ssize_t r = pread(fd, (char *)d + 8 + got, want - got, off + got); if (r < 0 && errno == EINTR) continue; if (r < 0) ok = 0; if (r <= 0) break; got += r; }
    close(fd); *(i64 *)d = got; v[1] = ok; v[2] = off; v[3] = d; v[4] = sz;
}
static int cli_cpath(i64 p, char *path) { i64 pn = *(i64 *)p; if (pn <= 0 || pn >= 4096 || memchr((char *)p + 8, 0, pn)) return 0; memcpy(path, (char *)p + 8, pn); path[pn] = 0; return 1; }
static int cli_mkdir(const char *p) { /* mkdir -p */ char b[4096]; snprintf(b, sizeof b, "%s", p); for (char *q = b + 1; *q; q++) if (*q == '/') { *q = 0; mkdir(b, 0755); *q = '/'; }
    struct stat st; return (!mkdir(b, 0755) || errno == EEXIST) && !stat(b, &st) && S_ISDIR(st.st_mode); }
static int cli_remove(const char *p) { return !unlink(p) || !rmdir(p); } /* a file, or an empty directory */
/* lock: an exclusive advisory lock (flock) on each path, created if missing, held until unlock or exit; 0 when another
 * process holds it (never waits: a program retries with sleep); 1 when this program already holds it */
static struct { char *path; int fd; } cli_lk[256]; static int cli_nlk;
static int cli_lock(const char *p) { for (int i = 0; i < cli_nlk; i++) if (!strcmp(cli_lk[i].path, p)) return 1;
    if (cli_nlk == 256) return 0; int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0644); if (fd < 0) return 0;
    if (flock(fd, LOCK_EX | LOCK_NB)) { close(fd); return 0; } cli_lk[cli_nlk].path = strdup(p); cli_lk[cli_nlk++].fd = fd; return 1; }
static int cli_unlock(const char *p) { for (int i = 0; i < cli_nlk; i++) if (!strcmp(cli_lk[i].path, p)) { close(cli_lk[i].fd); free(cli_lk[i].path); cli_lk[i] = cli_lk[--cli_nlk]; return 1; } return 0; }
static i64 cli_each(i64 o, int f, int (*fn)(const char *)) { /* one 1/0 result per path */
    if (f < 0) return 0; i64 a = FLD(o, f), n = *(i64 *)a, r = arena_block(n, 0); char path[4096];
    for (i64 i = 0; i < n; i++) ((i64 *)r)[1 + i] = cli_cpath(((i64 *)a)[1 + i], path) && fn(path); return r; }
/* ---- exec: processes run with stdin fed and stdout/stderr collected; up to jobs at once (the output's jobs field,
 * default 1: one after another), results in the order asked.  P: (argv (arr bytes)) (stdin bytes) (env (arr bytes):
 * "NAME=VALUE" set, "NAME" unset, over the inherited environment) (dir bytes: working directory, "" = this one)
 * (timeout int: ms, 0 = none; then killed).  Q: (code int) (out bytes) (err bytes) (timedout int); code is the exit
 * status, 128 + a signal, or -1 if it did not start (no such program or directory) */
typedef struct { pid_t pid; int fo, fe, fi, st, tmo; const char *ip; i64 il; Buf ob, eb; double dl; int code; } CliProc; /* st: 0 waiting, 1 running, 2 reaped */
static char *cli_cstr(i64 b) { i64 k = b ? *(i64 *)b : 0; if (!b || memchr((char *)b + 8, 0, k)) return NULL; return strndup((char *)b + 8, k); }
static int cli_keep; /* set while starting a long-lived child (start): its stdin stays open for feed, and it gets its own group */
static void cli_spawn(CliProc *P, i64 av, i64 in, i64 env, i64 dir, i64 tmo) {
    P->st = 1; P->code = -1; P->fo = P->fe = P->fi = -1; P->pid = -1; int n = av ? (int)*(i64 *)av : 0; if (n <= 0 || n >= 4096) { P->st = 2; return; }
    char **argv = xcalloc(n + 1, sizeof(char *)); int ok = 1; for (int i = 0; i < n; i++) if (!(argv[i] = cli_cstr(((i64 *)av)[1 + i]))) ok = 0;
    int ne = env ? (int)*(i64 *)env : 0; char **ev = xcalloc(ne + 1, sizeof(char *)); for (int i = 0; i < ne; i++) if (!(ev[i] = cli_cstr(((i64 *)env)[1 + i]))) ok = 0;
    char *wd = dir && *(i64 *)dir ? cli_cstr(dir) : NULL; if (dir && *(i64 *)dir && !wd) ok = 0;
    int pi[2], po[2], pe[2], px[2];
    if (ok && !pipe(pi) && !pipe(po) && !pipe(pe) && !pipe(px)) { fcntl(px[1], F_SETFD, FD_CLOEXEC); fflush(stdout); fflush(stderr);
        pid_t pid = fork();
        if (pid == 0) { dup2(pi[0], 0); dup2(po[1], 1); dup2(pe[1], 2); close(pi[1]); close(po[0]); close(pe[0]); close(px[0]);
            if (tmo > 0 || cli_keep) setpgid(0, 0); /* its own group, so a timeout kills what it started too (as timeout(1) does) */
            for (int i = 0; i < ne; i++) { char *q = strchr(ev[i], '='); if (q) { *q = 0; setenv(ev[i], q + 1, 1); } else unsetenv(ev[i]); }
            if (wd && chdir(wd)) { int er = errno; if (write(px[1], &er, sizeof er)) {} _exit(127); }
            execvp(argv[0], argv); int er = errno; if (write(px[1], &er, sizeof er)) {} _exit(127); }
        close(pi[0]); close(po[1]); close(pe[1]); close(px[1]);
        if (pid > 0) { signal(SIGPIPE, SIG_IGN); int er = 0; ssize_t xr = read(px[0], &er, sizeof er); /* exec failed iff the child wrote errno */
            P->pid = pid; P->fo = po[0]; P->fe = pe[0]; P->fi = pi[1]; P->ip = in ? (const char *)in + 8 : ""; P->il = in ? *(i64 *)in : 0;
            if (xr > 0) { P->il = 0; P->code = -2; } /* -2: reaped as -1 */
            if (!P->il && !cli_keep) { close(P->fi); P->fi = -1; } else fcntl(P->fi, F_SETFL, O_NONBLOCK);
            P->dl = tmo > 0 ? now() + tmo / 1e3 : 0; }
        else { close(pi[1]); close(po[0]); close(pe[0]); P->st = 2; }
        close(px[0]); }
    else P->st = 2;
    for (int i = 0; i < n; i++) free(argv[i]); free(argv); for (int i = 0; i < ne; i++) free(ev[i]); free(ev); free(wd);
}
static void cli_runall(CliProc *ps, int n, i64 a, const int *pidx, int jobs) {
    int next = 0, live = 0; if (jobs < 1) jobs = 1;
    for (;;) {
        while (live < jobs && next < n) { i64 e = ((i64 *)a)[1 + next]; CliProc *P = &ps[next++];
            cli_spawn(P, pidx[0] >= 0 ? FLD(e, pidx[0]) : 0, pidx[1] >= 0 ? FLD(e, pidx[1]) : 0, pidx[2] >= 0 ? FLD(e, pidx[2]) : 0, pidx[3] >= 0 ? FLD(e, pidx[3]) : 0, pidx[4] >= 0 ? FLD(e, pidx[4]) : 0);
            if (P->st == 1) live++; }
        if (!live) break;
        struct pollfd pf[3 * 64]; int who[3 * 64], np = 0; double t = now(), wait = -1; int reap = 0;
        for (int i = 0; i < next; i++) { CliProc *P = &ps[i]; if (P->st != 1) continue;
            if (P->dl && t >= P->dl && !P->tmo) { kill(-P->pid, SIGKILL); kill(P->pid, SIGKILL); P->tmo = 1; }
            if (P->dl && !P->tmo) { double w = P->dl - t; if (wait < 0 || w < wait) wait = w; }
            if (P->fo < 0 && P->fe < 0 && P->fi < 0) { reap = 1; continue; }
            if (np + 3 > 3 * 64) continue;
            if (P->fo >= 0) { who[np] = i; pf[np++] = (struct pollfd){ P->fo, POLLIN, 0 }; } if (P->fe >= 0) { who[np] = i; pf[np++] = (struct pollfd){ P->fe, POLLIN, 0 }; }
            if (P->fi >= 0) { who[np] = i; pf[np++] = (struct pollfd){ P->fi, POLLOUT, 0 }; } }
        int ms = reap ? 5 : wait < 0 ? -1 : (int)(wait * 1e3) + 1;
        if (np && poll(pf, np, ms) < 0 && errno != EINTR) break; if (!np && ms > 0) usleep(ms * 1000);
        char buf[65536];
        for (int k = 0; k < np; k++) { if (!pf[k].revents) continue; CliProc *P = &ps[who[k]];
            if (pf[k].fd == P->fo) { ssize_t r = read(P->fo, buf, sizeof buf); if (r > 0) bput(&P->ob, buf, r); else if (r == 0 || errno != EINTR) { close(P->fo); P->fo = -1; } }
            else if (pf[k].fd == P->fe) { ssize_t r = read(P->fe, buf, sizeof buf); if (r > 0) bput(&P->eb, buf, r); else if (r == 0 || errno != EINTR) { close(P->fe); P->fe = -1; } }
            else if (pf[k].fd == P->fi) { ssize_t r = write(P->fi, P->ip, P->il > 65536 ? 65536 : P->il); if (r > 0) { P->ip += r; P->il -= r; }
                if ((r < 0 && errno != EAGAIN && errno != EINTR) || !P->il) { close(P->fi); P->fi = -1; } } }
        for (int i = 0; i < next; i++) { CliProc *P = &ps[i]; if (P->st != 1 || P->fo >= 0 || P->fe >= 0 || P->fi >= 0) continue;
            int stt; pid_t w = waitpid(P->pid, &stt, WNOHANG); if (w == 0) continue; P->st = 2; live--;
            P->code = P->code == -2 || w < 0 ? -1 : WIFEXITED(stt) ? WEXITSTATUS(stt) : WIFSIGNALED(stt) ? 128 + WTERMSIG(stt) : -1; } }
}
static i64 cli_execs(i64 a, const int *pidx, Def *Q, const int *qidx, int jobs) {
    i64 n = *(i64 *)a, rn = arena_block(n, 0); CliProc *ps = xcalloc(n + 1, sizeof *ps); cli_runall(ps, (int)n, a, pidx, jobs > 64 ? 64 : jobs);
    for (i64 i = 0; i < n; i++) { CliProc *P = &ps[i]; i64 e = arena_block(Q->nf, 0);
        if (qidx[0] >= 0) FLD(e, qidx[0]) = P->code; if (qidx[1] >= 0) FLD(e, qidx[1]) = cli_bytes(P->ob.p ? P->ob.p : "", P->ob.n, 0); if (qidx[2] >= 0) FLD(e, qidx[2]) = cli_bytes(P->eb.p ? P->eb.p : "", P->eb.n, 0);
        if (qidx[3] >= 0) FLD(e, qidx[3]) = P->tmo; free(P->ob.p); free(P->eb.p); ((i64 *)rn)[1 + i] = e; }
    free(ps); return rn;
}
/* ---- long-lived children: start (the exec record P) runs a process that outlives the step; feed (id data close)
 * writes to its stdin, kill ends it, and every later step's kids input holds, for each child still running or just
 * ended, what it wrote since the step before (id out err done code timedout).  Ids count started children from 1, so a
 * program knows a child's id when it asks for it.  wait: how long (ms; -1 = until something happens) the runtime waits
 * for a child to write or end before the next step, so a step can answer each line a child prints. */
typedef struct { CliProc p; i64 id; Buf in; size_t at; int close, out; } CliKid; /* in: bytes not yet written; out: reported as ended */
static CliKid cli_kid[64]; static int cli_nkid; static i64 cli_kidn;
static void cli_kid_start(i64 a, const int *pidx) {
    for (i64 i = 0, n = *(i64 *)a; i < n; i++) { i64 e = ((i64 *)a)[1 + i]; cli_kidn++;
        if (cli_nkid == 64) { fprintf(stderr, "pure: more than 64 children at once: child %lld not started\n", (long long)cli_kidn); continue; }
        CliKid *K = &cli_kid[cli_nkid++]; memset(K, 0, sizeof *K); K->id = cli_kidn; cli_keep = 1;
        cli_spawn(&K->p, pidx[0] >= 0 ? FLD(e, pidx[0]) : 0, 0, pidx[2] >= 0 ? FLD(e, pidx[2]) : 0, pidx[3] >= 0 ? FLD(e, pidx[3]) : 0, pidx[4] >= 0 ? FLD(e, pidx[4]) : 0); cli_keep = 0;
        i64 in = pidx[1] >= 0 ? FLD(e, pidx[1]) : 0; if (in && *(i64 *)in) bput(&K->in, (char *)in + 8, *(i64 *)in); } }
static CliKid *cli_kid_of(i64 id) { for (int i = 0; i < cli_nkid; i++) if (cli_kid[i].id == id) return &cli_kid[i]; return NULL; }
static void cli_kid_feed(i64 a, const int *fidx) {
    for (i64 i = 0, n = *(i64 *)a; i < n; i++) { i64 e = ((i64 *)a)[1 + i]; CliKid *K = cli_kid_of(fidx[0] >= 0 ? FLD(e, fidx[0]) : 0); if (!K) continue;
        i64 d = fidx[1] >= 0 ? FLD(e, fidx[1]) : 0; if (d && *(i64 *)d && K->p.fi >= 0) bput(&K->in, (char *)d + 8, *(i64 *)d); if (fidx[2] >= 0 && FLD(e, fidx[2])) K->close = 1; } }
static void cli_kid_kill(i64 a) { for (i64 i = 0, n = *(i64 *)a; i < n; i++) { CliKid *K = cli_kid_of(((i64 *)a)[1 + i]); if (K && K->p.st == 1 && K->p.pid > 0) { kill(-K->p.pid, SIGKILL); kill(K->p.pid, SIGKILL); } } }
static void cli_kid_end(void) { for (int i = 0; i < cli_nkid; i++) if (cli_kid[i].p.st == 1 && cli_kid[i].p.pid > 0) { kill(-cli_kid[i].p.pid, SIGKILL); kill(cli_kid[i].p.pid, SIGKILL); } }
/* ---- listening sockets: listen (host port) opens a TCP listener that lasts the whole run (listening reports each
 * one's bound port, 0 if it failed: port 0 asks for any free one); connections are accepted as they come and every
 * step's conns input holds each connection that is new, sent bytes or closed since the step before (id port peer data
 * closed); reply (id data close) writes back, without blocking, closing after the bytes if asked.  wait covers them. */
typedef struct { int fd, port; i64 id; Buf in, out; size_t at; int close, shut, fresh, gone; char peer[64]; } CliConn;
static int cli_lfd[16], cli_lport[16], cli_nl; static CliConn *cli_conn; static int cli_nconn, cli_cconn; static i64 cli_connn;
static int cli_listen1(const char *host, int port) {
    if (cli_nl == 16) return 0;
    if (host[0] == '/') { /* a Unix socket at that path (a stale socket file is replaced, any other file refused); reported as 1 */
        struct sockaddr_un u = { 0 }; struct stat st; if (strlen(host) >= sizeof u.sun_path) return 0; u.sun_family = AF_UNIX; strcpy(u.sun_path, host);
        if (!lstat(host, &st)) { if (!S_ISSOCK(st.st_mode)) return 0; unlink(host); }
        int fd = socket(AF_UNIX, SOCK_STREAM, 0); if (fd < 0) return 0;
        if (bind(fd, (struct sockaddr *)&u, sizeof u) || listen(fd, 128)) { close(fd); return 0; }
        os_nonblock(fd); cli_lfd[cli_nl] = fd; cli_lport[cli_nl++] = 0; return 1; }
    struct sockaddr_in a = { 0 }; a.sin_family = AF_INET; a.sin_port = htons((uint16_t)port);
    if (!*host) host = "127.0.0.1"; if (inet_pton(AF_INET, host, &a.sin_addr) != 1) return 0;
    int fd = socket(AF_INET, SOCK_STREAM, 0); if (fd < 0) return 0; int one = 1; setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    socklen_t al = sizeof a; if (bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 128) || getsockname(fd, (struct sockaddr *)&a, &al)) { close(fd); return 0; }
    os_nonblock(fd); cli_lfd[cli_nl] = fd; cli_lport[cli_nl++] = ntohs(a.sin_port); return ntohs(a.sin_port); }
static i64 cli_listen(i64 a, const int *lidx2) {
    i64 n = *(i64 *)a, r = arena_block(n, 0);
    for (i64 i = 0; i < n; i++) { i64 e = ((i64 *)a)[1 + i]; char *h = lidx2[0] >= 0 ? cli_cstr(FLD(e, lidx2[0])) : strdup(""); i64 pt = lidx2[1] >= 0 ? FLD(e, lidx2[1]) : 0;
        ((i64 *)r)[1 + i] = h && pt >= 0 && pt < 65536 ? cli_listen1(h, (int)pt) : 0; free(h); }
    return r; }
static CliConn *cli_conn_of(i64 id) { for (int i = 0; i < cli_nconn; i++) if (cli_conn[i].id == id) return &cli_conn[i]; return NULL; }
static void cli_reply(i64 a, const int *ridx2) {
    for (i64 i = 0, n = *(i64 *)a; i < n; i++) { i64 e = ((i64 *)a)[1 + i]; CliConn *C = cli_conn_of(ridx2[0] >= 0 ? FLD(e, ridx2[0]) : 0); if (!C || C->fd < 0) continue;
        i64 d = ridx2[1] >= 0 ? FLD(e, ridx2[1]) : 0; if (d && *(i64 *)d) bput(&C->out, (char *)d + 8, *(i64 *)d); if (ridx2[2] >= 0 && FLD(e, ridx2[2])) C->close = 1; } }
static void cli_conn_drop(CliConn *C) { if (C->fd >= 0) close(C->fd); C->fd = -1; C->gone = 1; }
/* one pass over the sockets: accepts, reads, writes; returns whether anything a program sees happened */
static int cli_net_io(struct pollfd *pf, int np0, int np) {
    int act = 0; char buf[65536];
    for (int k = np0; k < np; k++) { if (!pf[k].revents) continue; int fd = pf[k].fd, li = -1; for (int j = 0; j < cli_nl; j++) if (cli_lfd[j] == fd) li = j;
        if (li >= 0) { for (;;) { struct sockaddr_storage ps; struct sockaddr_in pa; socklen_t pl = sizeof ps; int c = accept(fd, (struct sockaddr *)&ps, &pl); if (c < 0) break; memcpy(&pa, &ps, sizeof pa);
                if (cli_nconn >= 1024) { close(c); continue; } os_nonblock(c); os_nosigpipe(c);
                if (cli_nconn == cli_cconn) { cli_cconn = cli_cconn ? 2 * cli_cconn : 16; cli_conn = realloc(cli_conn, cli_cconn * sizeof *cli_conn); }
                CliConn *C = &cli_conn[cli_nconn++]; memset(C, 0, sizeof *C); C->fd = c; C->port = cli_lport[li]; C->id = ++cli_connn; C->fresh = 1; act = 1;
                if (ps.ss_family == AF_UNIX) strcpy(C->peer, "unix"); else { char ip[32] = "?"; inet_ntop(AF_INET, &pa.sin_addr, ip, sizeof ip); snprintf(C->peer, sizeof C->peer, "%s:%d", ip, ntohs(pa.sin_port)); } }
            continue; }
        CliConn *C = NULL; for (int j = 0; j < cli_nconn; j++) if (cli_conn[j].fd == fd) C = &cli_conn[j]; if (!C) continue;
        if (pf[k].revents & (POLLIN | POLLHUP | POLLERR)) { ssize_t r = read(fd, buf, sizeof buf); if (r > 0) { bput(&C->in, buf, r); act = 1; } else if (r == 0 || (errno != EAGAIN && errno != EINTR)) { cli_conn_drop(C); act = 1; continue; } }
        if ((pf[k].revents & POLLOUT) && C->at < C->out.n) { ssize_t r = write(fd, C->out.p + C->at, C->out.n - C->at); if (r > 0) C->at += r; else if (r < 0 && errno != EAGAIN && errno != EINTR) { cli_conn_drop(C); act = 1; continue; }
            if (C->at == C->out.n) { C->out.n = C->at = 0; } }
        if (C->close && C->at == C->out.n) { cli_conn_drop(C); act = 1; } }
    return act; }
static int cli_net_fds(struct pollfd *pf, int np, int max) {
    for (int j = 0; j < cli_nl && np < max; j++) pf[np++] = (struct pollfd){ cli_lfd[j], POLLIN, 0 };
    for (int j = 0; j < cli_nconn && np < max; j++) { CliConn *C = &cli_conn[j]; if (C->fd < 0) continue;
        if (C->close && C->at == C->out.n) { cli_conn_drop(C); continue; }
        pf[np++] = (struct pollfd){ C->fd, (short)(POLLIN | (C->at < C->out.n ? POLLOUT : 0)), 0 }; }
    return np; }
/* the program stops: like out, the last step's replies are still sent (for at most 2 s), then every socket closes */
static void cli_net_end(void) {
    double end = now() + 2; for (int i = 0; i < cli_nconn; i++) { CliConn *C = &cli_conn[i]; if (C->fd < 0) continue;
        while (C->at < C->out.n && now() < end) { struct pollfd p = { C->fd, POLLOUT, 0 }; if (poll(&p, 1, 100) <= 0) continue;
            ssize_t r = write(C->fd, C->out.p + C->at, C->out.n - C->at); if (r > 0) C->at += r; else if (r < 0 && errno != EAGAIN && errno != EINTR) break; }
        close(C->fd); C->fd = -1; }
    for (int j = 0; j < cli_nl; j++) close(cli_lfd[j]); cli_nl = 0; }
/* the conns input: each connection new, with bytes, or closed since the last report; closed ones are then dropped */
static i64 cli_conn_report(Def *K, const int *cidx2) {
    int n = 0; for (int i = 0; i < cli_nconn; i++) { CliConn *C = &cli_conn[i]; if (C->fresh || C->in.n || C->gone) n++; } i64 r = arena_block(n, 0); int j = 0;
    for (int i = 0; i < cli_nconn; i++) { CliConn *C = &cli_conn[i]; if (!(C->fresh || C->in.n || C->gone)) continue; i64 e = arena_block(K->nf, 0);
        i64 v[5] = { C->id, C->port, cli_bytes(C->peer, strlen(C->peer), 0), cli_bytes(C->in.p ? C->in.p : "", C->in.n, 0), C->gone };
        for (int k = 0; k < 5; k++) if (cidx2[k] >= 0) FLD(e, cidx2[k]) = v[k]; C->in.n = 0; C->fresh = 0; if (C->gone) C->shut = 1; ((i64 *)r)[1 + j++] = e; }
    int w = 0; for (int i = 0; i < cli_nconn; i++) { if (cli_conn[i].shut) { free(cli_conn[i].in.p); free(cli_conn[i].out.p); continue; } cli_conn[w++] = cli_conn[i]; } cli_nconn = w;
    return r; }
/* writes what is pending, reads what is there, reaps; waits up to ms (-1: no limit) until a child wrote or ended */
static void cli_kid_poll(i64 ms) {
    double end = ms < 0 ? 0 : now() + ms / 1e3; int act = 0, last = 0; char buf[65536];
    for (;;) { struct pollfd pf[3 * 64 + 1100]; int who[3 * 64], np = 0, reap = 0, live = cli_nl > 0; double t = now();
        for (int i = 0; i < cli_nkid; i++) { CliKid *K = &cli_kid[i]; CliProc *P = &K->p; if (P->st != 1) continue; live = 1;
            if (P->dl && t >= P->dl && !P->tmo) { kill(-P->pid, SIGKILL); kill(P->pid, SIGKILL); P->tmo = 1; }
            if (P->fi >= 0 && K->at == K->in.n && K->close) { close(P->fi); P->fi = -1; }
            if (P->fo >= 0) { who[np] = i; pf[np++] = (struct pollfd){ P->fo, POLLIN, 0 }; } if (P->fe >= 0) { who[np] = i; pf[np++] = (struct pollfd){ P->fe, POLLIN, 0 }; }
            if (P->fi >= 0 && K->at < K->in.n) { who[np] = i; pf[np++] = (struct pollfd){ P->fi, POLLOUT, 0 }; }
            if (P->fo < 0 && P->fe < 0) reap = 1; }
        int np0 = np; np = cli_net_fds(pf, np, 3 * 64 + 1100);
        if (!live) return;
        int to = last || act ? 0 : ms < 0 ? -1 : (int)((end - t) * 1e3 + 0.999); if (to < 0 && ms >= 0) to = 0; if (reap && (to < 0 || to > 5)) to = 5; if (cli_sigs) to = 0;
        if (np) { if (poll(pf, np, to) < 0 && errno != EINTR) return; } else if (to > 0) usleep(to * 1000);
        if (cli_net_io(pf, np0, np)) act = 1; if (cli_sigs) act = 1; /* a signal ends the wait: the program hears of it next step */
        for (int k = 0; k < np0; k++) { if (!pf[k].revents) continue; CliKid *K = &cli_kid[who[k]]; CliProc *P = &K->p;
            if (pf[k].fd == P->fo || pf[k].fd == P->fe) { int *fd = pf[k].fd == P->fo ? &P->fo : &P->fe; ssize_t r = read(*fd, buf, sizeof buf);
                if (r > 0) { bput(fd == &P->fo ? &P->ob : &P->eb, buf, r); act = 1; } else if (r == 0 || errno != EINTR) { close(*fd); *fd = -1; } }
            else if (pf[k].fd == P->fi) { ssize_t r = write(P->fi, K->in.p + K->at, K->in.n - K->at); if (r > 0) K->at += r;
                if (r < 0 && errno != EAGAIN && errno != EINTR) { close(P->fi); P->fi = -1; } if (K->at == K->in.n) { K->in.n = K->at = 0; } } }
        for (int i = 0; i < cli_nkid; i++) { CliProc *P = &cli_kid[i].p; if (P->st != 1 || P->fo >= 0 || P->fe >= 0) continue;
            int stt; pid_t w = waitpid(P->pid, &stt, WNOHANG); if (w == 0) continue; P->st = 2; act = 1; if (P->fi >= 0) { close(P->fi); P->fi = -1; }
            P->code = P->code == -2 || w < 0 ? -1 : WIFEXITED(stt) ? WEXITSTATUS(stt) : WIFSIGNALED(stt) ? 128 + WTERMSIG(stt) : -1; }
        if (last) return; if (act) { last = 1; continue; } /* one more sweep without waiting, then the step */
        if (ms >= 0 && now() >= end) return; }
}
/* the kids input: every child still running or ended since the last report, in id order; ended ones are then dropped */
static i64 cli_kid_report(Def *K, const int *kidx) {
    int n = 0; for (int i = 0; i < cli_nkid; i++) if (!cli_kid[i].out) n++; i64 r = arena_block(n, 0); int j = 0;
    for (int i = 0; i < cli_nkid; i++) { CliKid *C = &cli_kid[i]; CliProc *P = &C->p; if (C->out) continue; i64 e = arena_block(K->nf, 0);
        i64 v[6] = { C->id, cli_bytes(P->ob.p ? P->ob.p : "", P->ob.n, 0), cli_bytes(P->eb.p ? P->eb.p : "", P->eb.n, 0), P->st == 2, P->st == 2 ? P->code : 0, P->tmo };
        for (int k = 0; k < 6; k++) if (kidx[k] >= 0) FLD(e, kidx[k]) = v[k]; P->ob.n = P->eb.n = 0; if (P->st == 2) C->out = 1; ((i64 *)r)[1 + j++] = e; }
    int w = 0; for (int i = 0; i < cli_nkid; i++) { if (cli_kid[i].out) { free(cli_kid[i].p.ob.p); free(cli_kid[i].p.eb.p); free(cli_kid[i].in.p); continue; } cli_kid[w++] = cli_kid[i]; } cli_nkid = w;
    return r; }
/* fetch: HTTP(S) requests a step asks for, all of a step's at once (a thread each, at most 64), through the runtime's
 * blocking client (src/client.c: TLS over AWS-LC against the system's CA store, IPv4, no redirects followed).  A program
 * is the user's own tool, like curl, so no address policy applies (pure serve's public endpoints have one). */
typedef struct { char url[4096], method[16], save[4096]; Buf hdrs, body; int tmo, sfd; Resp r; Buf raw; int tr; i64 saved; const char *why; char werr[64]; } CliFx;
/* the program's HTTP receive loop: like sync_call, but the body streams (to the save file, or into one buffer) as it
 * arrives, so a response's size is bounded only by the disk or the arena, and chunked bodies decode in one pass (the
 * serve client re-parses the buffer on every read and stops at 32 MB) */
/* a TCP connection to host:port (IPv4 or IPv6, the resolver's order) by end, non-blocking; -1 with why set */
static int cli_connect(const char *host, int port, double end, const char **why) {
    struct addrinfo hi = { 0 }, *ai = NULL; char ps[16]; snprintf(ps, sizeof ps, "%d", port); hi.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, ps, &hi, &ai) || !ai) { *why = "resolve"; return -1; }
    int fd = -1; for (struct addrinfo *a = ai; a && fd < 0; a = a->ai_next) { fd = socket(a->ai_family, SOCK_STREAM, 0); if (fd < 0) continue; fcntl(fd, F_SETFL, O_NONBLOCK); fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
        { int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one); }
#endif
        if (connect(fd, a->ai_addr, a->ai_addrlen) && errno != EINPROGRESS) { close(fd); fd = -1; continue; }
        struct pollfd p = { fd, POLLOUT, 0 }; int ms = (int)((end - now()) * 1e3); int e = 0; socklen_t el = sizeof e;
        if (ms <= 0 || poll(&p, 1, ms) <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el) || e) { close(fd); fd = -1; if (ms <= 0 || now() >= end) break; } }
    freeaddrinfo(ai); if (fd < 0) *why = now() >= end ? "timeout" : "connect"; return fd; }
/* proxies as curl reads them: https_proxy (or HTTPS_PROXY) for https URLs, http_proxy for http ones (not HTTP_PROXY,
 * which a CGI request can set), skipped for hosts in no_proxy/NO_PROXY ("*", names matching on a dot boundary, IPv4
 * CIDR ranges).  An https URL goes through a CONNECT tunnel, so the proxy sees only the host; TLS and its checks are end
 * to end as without one.  user:password@ in the proxy URL is sent as Basic auth. */
static int cli_noproxy(const char *host) {
    const char *l = getenv("no_proxy"); if (!l || !*l) l = getenv("NO_PROXY"); if (!l) return 0;
    size_t hn = strlen(host); struct in_addr ha; int hip = inet_pton(AF_INET, host, &ha) == 1;
    for (const char *p = l; *p;) { while (*p == ',' || *p == ' ') p++; const char *z = p; while (*z && *z != ',' && *z != ' ') z++; size_t n = z - p; const char *q = p; p = z; if (!n) continue;
        if (n == 1 && *q == '*') return 1;
        char ent[256]; if (n >= sizeof ent) continue; memcpy(ent, q, n); ent[n] = 0; char *sl = strchr(ent, '/');
        if (sl) { *sl = 0; struct in_addr na; int b = atoi(sl + 1); if (hip && b >= 0 && b <= 32 && inet_pton(AF_INET, ent, &na) == 1) { u32 m = b ? ~0u << (32 - b) : 0; if ((ntohl(ha.s_addr) & m) == (ntohl(na.s_addr) & m)) return 1; } continue; }
        const char *e = ent; if (e[0] == '*' && e[1] == '.') e++; if (e[0] == '.') e++; size_t en = strlen(e); if (!en || en > hn) continue;
        if (!strcasecmp(host + hn - en, e) && (en == hn || host[hn - en - 1] == '.')) return 1; }
    return 0; }
typedef struct { char host[256], auth[400]; int port; } CliPx;
static int cli_proxy(Endp *e, CliPx *x) { /* 1 use x, 0 direct, -1 a proxy setting it cannot use */
    const char *u = e->tls ? getenv("https_proxy") : getenv("http_proxy"); if (e->tls && (!u || !*u)) u = getenv("HTTPS_PROXY");
    if (!u || !*u || cli_noproxy(e->host)) return 0;
    if (!strncmp(u, "http://", 7)) u += 7; else if (strstr(u, "://")) return -1;
    size_t hl = strcspn(u, "/"); const char *at = 0; for (size_t i = 0; i < hl; i++) if (u[i] == '@') at = u + i; x->auth[0] = 0;
    if (at) { char up[256]; size_t un = 0; for (const char *c = u; c < at && un < sizeof up - 1; c++) { if (*c == '%' && c + 2 < at && isxdigit((u8)c[1]) && isxdigit((u8)c[2])) { char h[3] = { c[1], c[2], 0 }; up[un++] = (char)strtol(h, 0, 16); c += 2; } else up[un++] = *c; }
        static const char A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"; int o = snprintf(x->auth, sizeof x->auth, "proxy-authorization: Basic ");
        for (size_t i = 0; i < un && o + 5 < (int)sizeof x->auth; i += 3) { u32 v = (u8)up[i] << 16 | (i + 1 < un ? (u8)up[i + 1] << 8 : 0) | (i + 2 < un ? (u8)up[i + 2] : 0);
            x->auth[o++] = A[v >> 18]; x->auth[o++] = A[v >> 12 & 63]; x->auth[o++] = i + 1 < un ? A[v >> 6 & 63] : '='; x->auth[o++] = i + 2 < un ? A[v & 63] : '='; }
        snprintf(x->auth + o, sizeof x->auth - o, "\r\n"); hl -= at + 1 - u; u = at + 1; }
    const char *co = memchr(u, ':', hl); size_t nl = co ? (size_t)(co - u) : hl; if (!nl || nl >= sizeof x->host) return -1;
    memcpy(x->host, u, nl); x->host[nl] = 0; x->port = co ? atoi(co + 1) : 1080; return x->port > 0 && x->port < 65536 ? 1 : -1; }
typedef struct { int st, dig; u64 sz, rem; size_t ll, left; } CliCh;
static int cli_sink(CliFx *f, const u8 *p, size_t n) { if (!n) return 0; f->saved += n;
    if (f->sfd < 0) { bput(&f->r.body, p, n); return 0; }
    for (size_t o = 0; o < n;) { ssize_t w = write(f->sfd, p + o, n - o); if (w < 0 && errno == EINTR) continue; if (w <= 0) return -1; o += w; } return 0; }
static int cli_chunks(CliFx *f, CliCh *c, const u8 *p, size_t n) { /* -1 bad, -2 sink, 1 done, 0 more */
    for (size_t i = 0; i < n;) { u8 x = p[i];
        if (c->st == 1) { size_t k = n - i < c->rem ? n - i : (size_t)c->rem; if (cli_sink(f, p + i, k)) return -2; i += k; if (!(c->rem -= k)) c->st = 2; continue; }
        i++;
        if (c->st == 0) { int h = isdigit(x) ? x - '0' : (x | 32) >= 'a' && (x | 32) <= 'f' ? (x | 32) - 'a' + 10 : -1;
            if (x == '\n') { if (!c->dig) return -1; if (c->sz) { c->st = 1; c->rem = c->sz; } else { c->st = 3; c->ll = 0; } c->sz = 0; c->dig = 0; }
            else if (c->dig >= 0 && h >= 0) { if (c->sz >> 56) return -1; c->sz = c->sz * 16 + h; c->dig++; }
            else if (!c->dig) return -1; else c->dig = c->dig > 0 ? -c->dig : c->dig; } /* past the digits: extensions, CR */
        else if (c->st == 2) { if (x == '\n') c->st = 0; else if (x != '\r') return -1; }
        else { if (x == '\n') { if (!c->ll) { c->left = n - i; return 1; } c->ll = 0; } else if (x != '\r') c->ll++; } }
    return 0; }
/* connections kept between requests and steps: a response that was HTTP/1.1, not "connection: close" and read exactly
 * to its end leaves its socket (and TLS session) here, keyed by scheme, host, port and proxy, for the next request to
 * the same place; one that the server closed meanwhile is noticed before use (readable while idle) or, if it dies before
 * any byte of the answer, the request is sent again on a new connection, as curl does */
typedef struct { char key[600]; int fd; Tls *t; double at; } CliKeep;
static CliKeep cli_pool[32]; static int cli_npool; static pthread_mutex_t cli_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static int cli_pool_take(const char *key, Tls **t) { int fd = -1; pthread_mutex_lock(&cli_pool_mu);
    for (int i = cli_npool - 1; i >= 0 && fd < 0; i--) { CliKeep *c = &cli_pool[i]; if (strcmp(c->key, key)) continue;
        int dead = now() - c->at > 55; u8 b[4096]; /* readable while idle: closed, or TLS records that came after the answer (session tickets) */
        for (ssize_t n; !dead && (n = recv(c->fd, b, sizeof b, MSG_DONTWAIT)) != 0;) { if (n < 0) { dead = errno != EAGAIN && errno != EWOULDBLOCK; break; }
            if (!c->t || tls_feed(c->t, b, n) || c->t->app.n || c->t->st != 3 || c->t->out.n) dead = 1; }
        if (dead) { tls_free(c->t); close(c->fd); } else { fd = c->fd; *t = c->t; }
        cli_pool[i] = cli_pool[--cli_npool]; }
    pthread_mutex_unlock(&cli_pool_mu); return fd; }
static void cli_pool_put(const char *key, int fd, Tls *t) { pthread_mutex_lock(&cli_pool_mu);
    if (cli_npool == 32) { tls_free(cli_pool[0].t); close(cli_pool[0].fd); cli_pool[0] = cli_pool[--cli_npool]; }
    CliKeep *c = &cli_pool[cli_npool++]; snprintf(c->key, sizeof c->key, "%s", key); c->fd = fd; c->t = t; c->at = now(); pthread_mutex_unlock(&cli_pool_mu); }
static int cli_http1(CliFx *f, Endp *e, Buf *req, CliPx *px, int up, const char *key, int reuse) { /* 0 response, 1 connect/resolve, 2 timeout, 3 protocol, 4 save failed, -9 send again */
    Tls *t = 0; int fd = reuse ? cli_pool_take(key, &t) : -1, pooled = fd >= 0;
    if (!pooled) { fd = cli_connect(up ? px->host : e->host, up ? px->port : e->port, now() + f->tmo / 1e3, &f->why); if (fd < 0) return 1;
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK); int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one); }
    struct timeval tv = { f->tmo / 1000, (f->tmo % 1000) * 1000 }; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv); setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (!pooled && up && e->tls) { /* the tunnel: CONNECT, then everything below runs inside it */
        char c[1024]; int cn = snprintf(c, sizeof c, "CONNECT %s:%d HTTP/1.1\r\nhost: %s:%d\r\n%s\r\n", e->host, e->port, e->host, e->port, px->auth);
        if (send(fd, c, cn, MSG_NOSIGNAL) != cn) { close(fd); f->why = "proxy"; return 1; }
        size_t got = 0; for (;;) { ssize_t g = got < sizeof c - 1 ? recv(fd, c + got, 1, 0) : -1; if (g <= 0) { close(fd); f->why = g < 0 && errno == EAGAIN ? "timeout" : "proxy"; return 1; } got++; c[got] = 0; if (got >= 4 && !memcmp(c + got - 4, "\r\n\r\n", 4)) break; }
        if (got < 12 || memcmp(c, "HTTP/1.", 7) || c[9] != '2') { int st = got >= 12 ? atoi(c + 9) : 0; snprintf(f->werr, sizeof f->werr, "proxy %d", st); f->why = f->werr; close(fd); return 1; } }
    if (!pooled && e->tls) t = tls_new(e->host);
    int sent = 0, tr = 0, head = !strcmp(f->method, "HEAD"), mode = -1, keep = 0, extra = 0; /* mode: 0 none, 1 length, 2 chunked, 3 to EOF */
    u64 want = 0; CliCh ch = { 0 }; Buf *raw = &f->raw; raw->n = 0; static __thread u8 b[65536];
    if (!t) { for (size_t o = 0; o < req->n;) { ssize_t w = send(fd, req->p + o, req->n - o, MSG_NOSIGNAL); if (w <= 0) { tr = o ? 3 : 1; break; } o += w; sent = 1; } }
    for (int queued = 0; !tr;) {
        if (t) { if (t->st == 3 && !queued) { tls_send(t, req->p, req->n); queued = 1; }
            for (size_t o = 0; o < t->out.n;) { ssize_t w = send(fd, t->out.p + o, t->out.n - o, MSG_NOSIGNAL); if (w <= 0) { tr = queued ? 3 : 1; break; } o += w; if (queued) sent = 1; }
            t->out.n = 0; if (tr) break; }
        os_quickack(fd); ssize_t n = recv(fd, b, sizeof b, 0);
        if (n < 0) { int ag = errno == EAGAIN || errno == EWOULDBLOCK; tr = ag ? (sent ? 2 : 1) : (sent ? 3 : 1); if (t && t->st != 3 && !sent) f->why = ag ? "timeout" : "tls: reset during the handshake"; break; }
        const u8 *p = b; size_t pn = n; int eof = n == 0;
        if (t) { if (n && tls_feed(t, b, n)) { tr = sent ? 3 : 1; snprintf(f->werr, sizeof f->werr, "tls: %s", t->err ? t->err : "failed"); f->why = f->werr; break; } eof |= t->st == 4; p = (const u8 *)t->app.p; pn = t->app.n; }
        if (!sent && eof) { tr = 1; if (t) f->why = "tls: closed during the handshake"; break; }
        if (mode < 0) { if (eof && pooled && !raw->n && !pn) { tr = 3; break; } bput(raw, p, pn); if (t) t->app.n = 0; p = 0; pn = 0;
            for (;;) { char *end = raw->n >= 4 ? memmem(raw->p, raw->n, "\r\n\r\n", 4) : 0; if (!end) { if (eof || raw->n > 65536) tr = 3; break; }
                const char *s = raw->p; if (raw->n < 12 || memcmp(s, "HTTP/1.", 7) || s[8] != ' ' || !isdigit((u8)s[9]) || !isdigit((u8)s[10]) || !isdigit((u8)s[11])) { tr = 3; break; }
                int st = (s[9] - '0') * 100 + (s[10] - '0') * 10 + s[11] - '0'; size_t hn = end + 4 - s;
                if (st < 200 && st != 101) { memmove(raw->p, raw->p + hn, raw->n - hn); raw->n -= hn; continue; }
                f->r.status = st; const char *l1 = memchr(s, '\n', end - s + 2); f->r.hdr = l1 + 1; f->r.hl = end + 2 > f->r.hdr ? (size_t)(end + 2 - f->r.hdr) : 0;
                const char *v; size_t vn; p = (const u8 *)end + 4; pn = raw->n - hn; /* the body's first bytes stay in raw, after the head */
                keep = s[7] == '1' && st != 101 && !(hdr_get(f->r.hdr, f->r.hl, "connection", &v, &vn) && vn >= 5 && !strncasecmp(v, "close", 5));
                if (head || st == 204 || st == 304) { mode = 0; extra = pn != 0; }
                else if (hdr_get(f->r.hdr, f->r.hl, "transfer-encoding", &v, &vn) && vn >= 7 && !strncasecmp(v + vn - 7, "chunked", 7)) mode = 2;
                else if (hdr_get(f->r.hdr, f->r.hl, "content-length", &v, &vn)) { mode = 1; for (size_t i = 0; i < vn; i++) { if (!isdigit((u8)v[i]) || want >> 58) { tr = 3; break; } want = want * 10 + v[i] - '0'; } }
                else mode = 3;
                break; }
            if (tr || mode < 0) continue; if (!mode) break; }
        int k = 0;
        if (mode == 2) { k = cli_chunks(f, &ch, p, pn); if (!k && eof) k = -1; if (k == 1) extra = ch.left != 0; }
        else if (mode == 1) { size_t m = pn < want ? pn : (size_t)want; if (cli_sink(f, p, m)) k = -2; else if (!(want -= m)) { k = 1; extra = pn != m; } else if (eof) k = -1; }
        else { if (cli_sink(f, p, pn)) k = -2; else if (eof) k = 1; }
        if (t) t->app.n = 0;
        if (k == -1) tr = 3; else if (k == -2) tr = 4; else if (k) { if (eof) keep = 0; break; } }
    if (!tr && keep && mode >= 0 && mode < 3 && !extra && !(t && t->st != 3)) cli_pool_put(key, fd, t); else { tls_free(t); close(fd); }
    return tr && pooled && mode < 0 && !raw->n && tr != 2 ? -9 : tr;
}
static int cli_http(CliFx *f, Endp *e, Buf *req) {
    CliPx px; int up = cli_proxy(e, &px); if (up < 0) { f->why = "proxy"; return 1; }
    if (up && !e->tls) { /* plain http through the proxy: the request line names the whole URL */
        char pre[300]; int pn = snprintf(pre, sizeof pre, e->port == 80 ? "http://%s" : "http://%s:%d", e->host, e->port); char *sp = memchr(req->p, ' ', req->n);
        if (sp) { size_t at = sp + 1 - req->p; Buf r2 = { 0 }; bput(&r2, req->p, at); bput(&r2, pre, pn); bput(&r2, req->p + at, req->n - at); if (px.auth[0]) { char *eol = memmem(r2.p, r2.n, "\r\n", 2); size_t k = eol + 2 - r2.p; Buf r3 = { 0 }; bput(&r3, r2.p, k); bput(&r3, px.auth, strlen(px.auth)); bput(&r3, r2.p + k, r2.n - k); free(r2.p); r2 = r3; } free(req->p); *req = r2; } }
    char key[600]; snprintf(key, sizeof key, "%d %s %d %s %d", e->tls, e->host, e->port, up ? px.host : "", up ? px.port : 0);
    int tr = cli_http1(f, e, req, &px, up, key, !getenv("PURE_FETCH_FRESH"));
    if (tr == -9) { f->why = 0; f->r.status = 0; tr = cli_http1(f, e, req, &px, up, key, 0); }
    return tr; }
static void *cli_fetch1(void *u) { CliFx *f = u; Endp e = { 0 }; const char *s = f->url, *h;
    if (!strncmp(s, "https://", 8)) { e.tls = 1; e.port = 443; h = s + 8; } else if (!strncmp(s, "http://", 7)) { e.port = 80; h = s + 7; } else { f->why = "bad url"; return 0; }
    size_t hl = strcspn(h, "/?#"); const char *co = memchr(h, ':', hl); size_t nl = co ? (size_t)(co - h) : hl;
    if (!nl || nl >= sizeof e.host || memchr(h, '[', hl) || memchr(h, '@', hl)) { f->why = "bad url"; return 0; }
    memcpy(e.host, h, nl); if (co) { e.port = atoi(co + 1); if (e.port <= 0 || e.port > 65535) { f->why = "bad url"; return 0; } }
    const char *path = h + hl; size_t pn = strcspn(path, "#"); const char *q = memchr(path, '?', pn); size_t qn = q ? pn - (q - path) - 1 : 0; if (q) pn = q - path;
    Hdr hs[64]; int nh = 0; for (size_t i = 0; i < f->hdrs.n && nh < 64;) { const char *l = f->hdrs.p + i; size_t ln = strlen(l); i += ln + 1; const char *c = memchr(l, ':', ln); if (!c || c == l) continue;
        size_t vn = ln - (c - l) - 1; const char *v = c + 1; while (vn && *v == ' ') v++, vn--;
        if ((c - l == 4 && !strncasecmp(l, "host", 4)) || (c - l == 14 && !strncasecmp(l, "content-length", 14))) continue; hs[nh++] = (Hdr){ l, (size_t)(c - l), (const u8 *)v, vn }; }
    Buf rq = { 0 }; build_req(&e, f->method, (const u8 *)(pn ? path : "/"), pn ? pn : 1, (const u8 *)(q ? q + 1 : ""), qn, hs, nh, (const u8 *)f->body.p, f->body.n, &rq);
    char tmp[4200]; f->sfd = -1; if (f->save[0]) { snprintf(tmp, sizeof tmp, "%s.part", f->save); f->sfd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); if (f->sfd < 0) { free(rq.p); f->why = "save"; return 0; } }
    f->tr = cli_http(f, &e, &rq); free(rq.p);
    if (f->sfd >= 0) { if (close(f->sfd) && !f->tr) f->tr = 4; if (f->tr || rename(tmp, f->save)) { unlink(tmp); if (!f->tr) f->tr = 4; } }
    if (f->tr && !f->why) f->why = f->tr == 1 ? "connect" : f->tr == 2 ? "timeout" : f->tr == 4 ? "save" : "protocol";
    return 0; }
static int cli_hok(i64 b) { i64 n = *(i64 *)b; const char *p = (const char *)b + 8; for (i64 i = 0; i < n; i++) if (p[i] == '\r' || p[i] == '\n' || !p[i]) return 0; return 1; }
static i64 cli_fetch(i64 a, const int *hidx, Def *R, const int *ridx) {
    i64 n = *(i64 *)a, res = arena_block(n, 0); CliFx *fx = xcalloc(n + 1, sizeof *fx);
    for (i64 i = 0; i < n; i++) { i64 e = ((i64 *)a)[1 + i]; CliFx *f = &fx[i]; f->tmo = 30000;
        if (hidx[0] >= 0 && !cli_cpath(FLD(e, hidx[0]), f->url)) f->why = "bad url"; else if (hidx[0] < 0) f->why = "bad url";
        snprintf(f->method, sizeof f->method, "GET"); if (hidx[1] >= 0) { i64 m = FLD(e, hidx[1]), mn = *(i64 *)m; if (mn > 0) { if (mn > 15 || !cli_hok(m)) f->why = "bad method"; else { memcpy(f->method, (char *)m + 8, mn); f->method[mn] = 0; } } }
        if (hidx[2] >= 0) { i64 h = FLD(e, hidx[2]), hn = *(i64 *)h; for (i64 k = 0; k < hn; k++) { i64 l = ((i64 *)h)[1 + k]; if (!cli_hok(l)) { f->why = "bad header"; continue; } bput(&f->hdrs, (char *)l + 8, *(i64 *)l); bput(&f->hdrs, "", 1); } }
        if (hidx[3] >= 0) { i64 b = FLD(e, hidx[3]); bput(&f->body, (char *)b + 8, *(i64 *)b); }
        if (hidx[5] >= 0 && *(i64 *)FLD(e, hidx[5]) && !cli_cpath(FLD(e, hidx[5]), f->save)) f->why = "save";
        if (hidx[4] >= 0 && FLD(e, hidx[4]) > 0) f->tmo = FLD(e, hidx[4]) > 600000 ? 600000 : (int)FLD(e, hidx[4]); }
    int tls = 0; for (i64 i = 0; i < n; i++) tls |= !fx[i].why && !strncmp(fx[i].url, "https://", 8); if (tls) cl_ca_load();
    for (i64 i0 = 0; i0 < n; i0 += 64) { pthread_t th[64]; int on[64] = { 0 };
        for (i64 i = i0; i < n && i < i0 + 64; i++) if (!fx[i].why) on[i - i0] = !pthread_create(&th[i - i0], NULL, cli_fetch1, &fx[i]) || (cli_fetch1(&fx[i]), 0);
        for (i64 i = i0; i < n && i < i0 + 64; i++) if (on[i - i0]) pthread_join(th[i - i0], NULL); }
    for (i64 i = 0; i < n; i++) { CliFx *f = &fx[i]; i64 e = arena_block(R->nf, 0); int ok = !f->why;
        if (ridx[0] >= 0) FLD(e, ridx[0]) = ok; if (ridx[1] >= 0) FLD(e, ridx[1]) = ok ? f->r.status : 0;
        if (ridx[2] >= 0) { int nl = 0; const char *p = ok ? f->r.hdr : "", *z = p + (ok ? f->r.hl : 0); for (const char *q = p; q < z; q++) nl += *q == '\n';
            i64 h = arena_block(nl, 0); int k = 0;
            for (const char *q = p; q < z && k < nl;) { const char *eol = memchr(q, '\n', z - q); if (!eol) break; size_t ln = eol - q; if (ln && q[ln - 1] == '\r') ln--;
                if (ln) { i64 b = cli_bytes(q, ln, 0); char *c = (char *)b + 8; for (size_t j = 0; j < ln && c[j] != ':'; j++) c[j] = tolower((u8)c[j]); ((i64 *)h)[1 + k++] = b; } q = eol + 1; }
            *(i64 *)h = k; FLD(e, ridx[2]) = h; }
        if (ridx[3] >= 0) FLD(e, ridx[3]) = cli_bytes(ok && f->r.body.p ? f->r.body.p : "", ok ? f->r.body.n : 0, 0);
        if (ridx[5] >= 0) FLD(e, ridx[5]) = ok ? f->saved : 0;
        if (ridx[4] >= 0) FLD(e, ridx[4]) = cli_bytes(f->why ? f->why : "", f->why ? strlen(f->why) : 0, 0);
        ((i64 *)res)[1 + i] = e; free(f->hdrs.p); free(f->body.p); free(f->r.body.p); free(f->raw.p); }
    free(fx); return res;
}
/* dial: one TCP exchange per entry, all of a step's at once (a thread each, 64 at a time): connect (IPv4 or IPv6, the
 * resolver's order), send, optionally shut the sending half (so a server that reads to EOF answers), then read until
 * the peer closes, max bytes or the timeout.  What arrived is kept on a timeout, so line protocols that keep the
 * connection open still give their answer; error says what stopped it ("" when the peer closed). */
#ifdef MSG_NOSIGNAL
#define CLI_NOSIG MSG_NOSIGNAL
#else
#define CLI_NOSIG 0 /* macOS: SO_NOSIGPIPE below */
#endif
typedef struct { char host[256]; int port, tmo, shut, tls; size_t max; Buf send, got; const char *why; char werr[160]; } CliDial;
/* tls: the exchange inside TLS (AWS-LC, or the in-tree client in lite builds) to host, its chain checked against the
 * trust store ($SSL_CERT_FILE or the system's) and its name; shut sends close_notify after the bytes; a handshake or record
 * failure is the error, as fetch reports it */
static void cli_dial_tls(CliDial *d, int fd, double end) {
    Tls *t = tls_new(d->host); size_t wo = 0; int queued = 0; char buf[65536];
    for (;;) {
        if (t->st < 0) { snprintf(d->werr, sizeof d->werr, "tls: %s", t->err ? t->err : "failed"); d->why = d->werr; break; }
        if (t->st == 3 && !queued) { if (d->send.n) tls_send(t, d->send.p, d->send.n); queued = 1; if (d->shut) tls_close(t); }
        if (t->app.n) { size_t take = d->got.n + t->app.n > d->max ? d->max - d->got.n : t->app.n; bput(&d->got, t->app.p, take); t->app.n = 0; if (d->got.n >= d->max) { d->why = "max"; break; } }
        if (t->st == 4) break;
        int ms = (int)((end - now()) * 1e3); if (ms <= 0) { d->why = "timeout"; break; }
        struct pollfd p = { fd, (short)(POLLIN | (wo < t->out.n ? POLLOUT : 0)), 0 }; int k = poll(&p, 1, ms); if (k < 0 && errno == EINTR) continue; if (k <= 0) { d->why = "timeout"; break; }
        if ((p.revents & POLLOUT) && wo < t->out.n) { ssize_t w = send(fd, t->out.p + wo, t->out.n - wo, CLI_NOSIG); if (w < 0 && errno != EAGAIN && errno != EINTR) { d->why = "send"; break; }
            if (w > 0) wo += w; if (wo == t->out.n) wo = t->out.n = 0; }
        if (p.revents & (POLLIN | POLLHUP | POLLERR)) { ssize_t g = recv(fd, buf, sizeof buf, 0); if (g < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (g < 0) { d->why = "reset"; break; } if (g == 0) break; tls_feed(t, (const u8 *)buf, g); } }
    tls_free(t); }
static void *cli_dial1(void *u) { CliDial *d = u; struct addrinfo hi = { 0 }, *ai = NULL; char ps[16]; snprintf(ps, sizeof ps, "%d", d->port); hi.ai_socktype = SOCK_STREAM;
    double end = now() + d->tmo / 1e3; struct sockaddr_un su = { 0 }; struct addrinfo ua = { 0 }; int ux = d->host[0] == '/'; /* a path: a Unix socket */
    if (ux) { su.sun_family = AF_UNIX; strcpy(su.sun_path, d->host); ua.ai_family = AF_UNIX; ua.ai_addr = (struct sockaddr *)&su; ua.ai_addrlen = sizeof su; ai = &ua; }
    else if (getaddrinfo(d->host, ps, &hi, &ai) || !ai) { d->why = "resolve"; return 0; }
    int fd = -1; for (struct addrinfo *a = ai; a && fd < 0; a = a->ai_next) { fd = socket(a->ai_family, SOCK_STREAM, 0); if (fd < 0) continue; fcntl(fd, F_SETFL, O_NONBLOCK); fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
        { int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one); }
#endif
       
        if (connect(fd, a->ai_addr, a->ai_addrlen) && errno != EINPROGRESS) { close(fd); fd = -1; continue; }
        struct pollfd p = { fd, POLLOUT, 0 }; int ms = (int)((end - now()) * 1e3); int e = 0; socklen_t el = sizeof e;
        if (ms <= 0 || poll(&p, 1, ms) <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el) || e) { close(fd); fd = -1; if (ms <= 0 || now() >= end) break; } }
    if (!ux) freeaddrinfo(ai); if (fd < 0) { d->why = now() >= end ? "timeout" : "connect"; return 0; }
    if (d->tls) { cli_dial_tls(d, fd, end); close(fd); return 0; }
    size_t off = 0; char buf[65536]; int wdone = !d->send.n;
    if (wdone && d->shut) shutdown(fd, SHUT_WR);
    for (;;) { int ms = (int)((end - now()) * 1e3); if (ms <= 0) { d->why = "timeout"; break; }
        struct pollfd p = { fd, (short)(POLLIN | (wdone ? 0 : POLLOUT)), 0 }; int k = poll(&p, 1, ms); if (k < 0 && errno == EINTR) continue; if (k <= 0) { d->why = "timeout"; break; }
        if (!wdone && (p.revents & POLLOUT)) { ssize_t w = send(fd, d->send.p + off, d->send.n - off, CLI_NOSIG); if (w < 0 && errno != EAGAIN && errno != EINTR) { d->why = "send"; break; }
            if (w > 0) off += w; if (off == d->send.n) { wdone = 1; if (d->shut) shutdown(fd, SHUT_WR); } }
        if (p.revents & (POLLIN | POLLHUP | POLLERR)) { ssize_t g = recv(fd, buf, sizeof buf, 0); if (g < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (g < 0) { d->why = "reset"; break; } if (g == 0) break; size_t take = d->got.n + g > d->max ? d->max - d->got.n : (size_t)g; bput(&d->got, buf, take);
            if (d->got.n >= d->max) { d->why = "max"; break; } } }
    close(fd); return 0; }
static i64 cli_dial(i64 a, const int *tidx, Def *X, const int *xidx) {
    i64 n = *(i64 *)a, res = arena_block(n, 0); CliDial *dx = xcalloc(n + 1, sizeof *dx);
    for (i64 i = 0; i < n; i++) { i64 e = ((i64 *)a)[1 + i]; CliDial *d = &dx[i]; d->tmo = 10000; d->max = 32 << 20;
        if (tidx[0] < 0 || !cli_cpath(FLD(e, tidx[0]), d->host) || strlen(d->host) > 253) d->why = "bad host";
        d->port = tidx[1] >= 0 ? (int)FLD(e, tidx[1]) : 0; if ((d->port <= 0 || d->port > 65535) && d->host[0] != '/') d->why = "bad port";
        if (d->host[0] == '/' && strlen(d->host) >= sizeof ((struct sockaddr_un *)0)->sun_path) d->why = "bad host";
        if (tidx[2] >= 0) { i64 b = FLD(e, tidx[2]); bput(&d->send, (char *)b + 8, *(i64 *)b); }
        if (tidx[3] >= 0 && FLD(e, tidx[3]) > 0) d->tmo = FLD(e, tidx[3]) > 600000 ? 600000 : (int)FLD(e, tidx[3]);
        if (tidx[4] >= 0 && FLD(e, tidx[4]) > 0 && FLD(e, tidx[4]) < (i64)d->max) d->max = FLD(e, tidx[4]); d->shut = tidx[5] >= 0 && FLD(e, tidx[5]);
        d->tls = tidx[6] >= 0 && FLD(e, tidx[6]); if (d->tls && d->host[0] == '/') d->why = "bad host"; }
    for (i64 i = 0; i < n; i++) if (dx[i].tls && !dx[i].why) { cl_ca_load(); break; } /* once, before the threads share the trust store */
    for (i64 i0 = 0; i0 < n; i0 += 64) { pthread_t th[64]; int on[64] = { 0 };
        for (i64 i = i0; i < n && i < i0 + 64; i++) if (!dx[i].why) on[i - i0] = !pthread_create(&th[i - i0], NULL, cli_dial1, &dx[i]) || (cli_dial1(&dx[i]), 0);
        for (i64 i = i0; i < n && i < i0 + 64; i++) if (on[i - i0]) pthread_join(th[i - i0], NULL); }
    for (i64 i = 0; i < n; i++) { CliDial *d = &dx[i]; i64 e = arena_block(X->nf, 0); const char *w = d->why ? d->why : "";
        int ok = !d->why || !strcmp(w, "timeout") || !strcmp(w, "max") || !strcmp(w, "reset") ? d->got.n > 0 || !d->why : 0; /* connected and heard back, or closed cleanly */
        if (xidx[0] >= 0) FLD(e, xidx[0]) = ok; if (xidx[1] >= 0) FLD(e, xidx[1]) = cli_bytes(d->got.p ? d->got.p : "", d->got.n, 0); if (xidx[2] >= 0) FLD(e, xidx[2]) = cli_bytes(w, strlen(w), 0);
        ((i64 *)res)[1 + i] = e; free(d->send.p); free(d->got.p); }
    free(dx); return res;
}
/* work: a step's (work (arr W)) is mapped by the program's ENTRY.work ((w W)) R in forked children, up to jobs at once
 * (default: the machine's processors), items handed out by a shared counter; each result comes back as a frame
 * (index, length, the value flattened by its type) and the next step sees (done (arr R)) in the order of work.  The
 * worker is a pure function, so the result is the one a sequential map gives, whatever the scheduling; only time and
 * memory change.  Sharing inside a result is not kept (a DAG comes back as a tree). */
static void cli_ser(Buf *b, i64 v, int t) {
    if (tkind[t] == 0 || t == T_F64) { bput(b, &v, 8); return; }
    i64 n = *(i64 *)v; bput(b, &n, 8);
    if (tkind[t] == 1) { bput(b, (const char *)v + 8, n); return; }
    Def *r = tkind[t] == 3 ? defs[telem[t]] : NULL;
    if (r && r->nv) { i64 tag = ((i64 *)v)[1]; bput(b, &tag, 8); for (int i = 0; i < r->vnf[tag]; i++) cli_ser(b, ((i64 *)v)[2 + i], r->vfty[tag][i]); return; }
    for (i64 i = 0; i < n; i++) cli_ser(b, ((i64 *)v)[1 + i], r ? r->fty[i] : telem[t]);
}
static i64 cli_get8(const u8 **p, const u8 *e) { i64 v; if (e - *p < 8) die("run: a worker's result is truncated"); memcpy(&v, *p, 8); *p += 8; return v; }
static i64 cli_deser(const u8 **p, const u8 *e, int t) {
    i64 v = cli_get8(p, e); if (tkind[t] == 0 || t == T_F64) return v;
    if (v < 0 || v > e - *p + (tkind[t] == 1 ? 0 : (i64)1 << 40)) die("run: a worker's result is malformed");
    if (tkind[t] == 1) { i64 b = arena_block(v, 1); memcpy((u8 *)b + 8, *p, v); *p += v; return b; }
    i64 b = arena_block(v, 0); memset((i64 *)b + 1, 0, 8 * v); Def *r = tkind[t] == 3 ? defs[telem[t]] : NULL;
    if (r && r->nv) { i64 tag = cli_get8(p, e); if (tag < 0 || tag >= r->nv || v < 1 + r->vnf[tag]) die("run: a worker's result is malformed"); ((i64 *)b)[1] = tag;
        for (int i = 0; i < r->vnf[tag]; i++) ((i64 *)b)[2 + i] = cli_deser(p, e, r->vfty[tag][i]); return b; }
    for (i64 i = 0; i < v; i++) ((i64 *)b)[1 + i] = cli_deser(p, e, r ? r->fty[i] : telem[t]);
    return b;
}
static void cli_wall(int fd, const void *s, size_t n) { const char *p = s; while (n) { ssize_t w = write(fd, p, n); if (w < 0 && errno == EINTR) continue; if (w <= 0) _exit(5); p += w; n -= w; } }
static i64 cli_work(i64 a, Def *wk, int Rt, int jobs) {
    i64 n = *(i64 *)a, res = arena_block(n, 0);
    if (jobs < 1) { long c = sysconf(_SC_NPROCESSORS_ONLN); jobs = c > 0 ? (int)c : 1; } if (jobs > 256) jobs = 256; if (jobs > n) jobs = (int)n;
    if (jobs <= 1) { /* in this process, each result flattened as a worker's would be, so one item's scratch is freed before the next */
        u64 mark = arena_ctl[0]; Buf b = { 0 }; size_t *at = xmalloc((n + 1) * sizeof(size_t));
        for (i64 i = 0; i < n; i++) { i64 x = ((i64 *)a)[1 + i]; at[i] = b.n; cli_ser(&b, call_fn(wk, &x, 0), Rt); arena_ctl[0] = mark; } at[n] = b.n;
        for (i64 i = 0; i < n; i++) { const u8 *q = (const u8 *)b.p + at[i]; ((i64 *)res)[1 + i] = cli_deser(&q, (const u8 *)b.p + at[i + 1], Rt); }
        free(b.p); free(at); return res; }
    i64 *ctr = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0); if (ctr == MAP_FAILED) die("run: mmap"); *ctr = 0;
    int fds[256]; pid_t pids[256]; Buf got[256]; memset(got, 0, sizeof got); fflush(stdout); fflush(stderr);
    for (int c = 0; c < jobs; c++) { int pp[2]; if (pipe(pp)) die("run: pipe"); pid_t pid = fork(); if (pid < 0) die("run: fork");
        if (!pid) { close(pp[0]); for (int k = 0; k < c; k++) close(fds[k]); u64 mark = arena_ctl[0]; Buf b = { 0 };
            for (;;) { i64 i = __atomic_fetch_add(ctr, 1, __ATOMIC_RELAXED); if (i >= n) break;
                i64 x = ((i64 *)a)[1 + i], r = call_fn(wk, &x, 0); b.n = 0; bput(&b, &i, 8); bput(&b, &i, 8); cli_ser(&b, r, Rt);
                i64 len = (i64)b.n - 16; memcpy(b.p + 8, &len, 8); cli_wall(pp[1], b.p, b.n); arena_ctl[0] = mark; }
            _exit(0); }
        close(pp[1]); fds[c] = pp[0]; pids[c] = pid; }
    int open_ = jobs; char buf[65536];
    while (open_) { struct pollfd pf[256]; int who[256], np = 0; for (int c = 0; c < jobs; c++) if (fds[c] >= 0) { who[np] = c; pf[np++] = (struct pollfd){ fds[c], POLLIN, 0 }; }
        if (poll(pf, np, -1) < 0) { if (errno == EINTR) continue; die("run: poll"); }
        for (int k = 0; k < np; k++) if (pf[k].revents) { int c = who[k]; ssize_t r = read(fds[c], buf, sizeof buf);
            if (r > 0) bput(&got[c], buf, r); else if (r == 0 || errno != EINTR) { close(fds[c]); fds[c] = -1; open_--; } } }
    int bad = 0; for (int c = 0; c < jobs; c++) { int st; if (waitpid(pids[c], &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st)) bad = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st); }
    munmap(ctr, 4096); if (bad) die("run: %s stopped (exit %d)%s", sym_name[wk->sym], bad, bad == 3 ? ": it trapped (arena exhausted or an array too long)" : "");
    u8 *seen = xcalloc(n + 1, 1);
    for (int c = 0; c < jobs; c++) { const u8 *p = (const u8 *)got[c].p, *e = p + got[c].n;
        while (p < e) { i64 i = cli_get8(&p, e), len = cli_get8(&p, e); if (i < 0 || i >= n || len < 0 || len > e - p || seen[i]) die("run: a worker's result is malformed");
            const u8 *q = p; ((i64 *)res)[1 + i] = cli_deser(&q, p + len, Rt); if (q != p + len) die("run: a worker's result is malformed"); p += len; seen[i] = 1; }
        free(got[c].p); }
    for (i64 i = 0; i < n; i++) if (!seen[i]) die("run: %s gave no result for item %lld", sym_name[wk->sym], (long long)i);
    free(seen); return res;
}
/* raw: the terminal on stdin reads key by key without echo (no ICANON, ECHO, IXON, ICRNL; ISIG stays, so ^C still
 * stops the program) until a step asks for it back; whatever happens, the settings it had are restored on the way out
 * (exit, and SIGINT/SIGTERM/SIGHUP, which restore and then die by the same signal) */
static struct termios cli_tio; static int cli_tio_saved, cli_tio_raw;
static void cli_cooked(void) { if (cli_tio_raw) { tcsetattr(0, TCSAFLUSH, &cli_tio); cli_tio_raw = 0; } }
static void cli_tio_sig(int sig) { cli_cooked(); signal(sig, SIG_DFL); raise(sig); }
/* signals: a program with a (signals int) input hears of SIGINT 1, SIGTERM 2, SIGHUP 4, SIGWINCH 8, SIGUSR1 16, SIGUSR2 32
 * at its next step instead of dying, so it can stop its children, answer its connections and save its work; a wait
 * (sleep, pull, wait) ends early when one arrives.  The same signal again before a step has seen the first kills as
 * usual (terminal restored), so a program that never looks can still be stopped with a second ^C. */
static int cli_sig_on;
static const int cli_signo[] = { SIGINT, SIGTERM, SIGHUP, SIGWINCH, SIGUSR1, SIGUSR2 };
static void cli_sig(int sig) { int b = 0; for (int i = 0; i < 6; i++) if (cli_signo[i] == sig) b = 1 << i;
    if ((__atomic_fetch_or(&cli_sigs, b, __ATOMIC_SEQ_CST) & b) && sig != SIGWINCH && sig != SIGUSR1 && sig != SIGUSR2) { cli_cooked(); signal(sig, SIG_DFL); raise(sig); } }
static void cli_sig_init(void) { struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = cli_sig; sigemptyset(&sa.sa_mask); /* no SA_RESTART: a blocked read or poll returns */
    for (int i = 0; i < 6; i++) sigaction(cli_signo[i], &sa, NULL); cli_sig_on = 1; }
static void cli_raw(int on) {
    if (!on) { cli_cooked(); return; } if (cli_tio_raw || !isatty(0)) return;
    if (!cli_tio_saved) { if (tcgetattr(0, &cli_tio)) return; cli_tio_saved = 1; atexit(cli_cooked); if (!cli_sig_on) { signal(SIGINT, cli_tio_sig); signal(SIGTERM, cli_tio_sig); signal(SIGHUP, cli_tio_sig); } }
    struct termios t = cli_tio; t.c_lflag &= ~(ICANON | ECHO | IEXTEN); t.c_iflag &= ~(IXON | ICRNL); t.c_cc[VMIN] = 1; t.c_cc[VTIME] = 0;
    if (!tcsetattr(0, TCSAFLUSH, &t)) cli_tio_raw = 1;
}
static int cli_main(Def *d, int argc, char **argv) {
    arena_ctl[2] = rc_allowed(); /* a program's loops reclaim their garbage: nothing outside the arena points into it */
    arena_cap();
    CliIn I = { 0 }; CliOut O = { 0 }; I.r = cli_rec(d->pty[0]); O.r = cli_rec(d->rty);
    if (!I.r || !O.r) die("run: a program entry is (def %s ((x I)) O ...) over two records", sym_name[d->sym]);
    I.args = I.env = I.in = I.now = I.entropy = I.step = I.state = I.files = I.wrote = I.dirs = I.removed = I.made = I.renamed = I.stats = I.ran = I.chunk = I.eof = I.fetched = I.done = I.chmodded = I.linked = I.dialed = I.spans = I.kids = I.tty = I.cols = I.rows = I.sigs = I.clock = I.pid = I.locked = I.listening = I.conns = -1;
    O.out = O.err = O.code = O.again = O.state = O.read = O.write = O.list = O.remove = O.mkdir = O.rename = O.stat = O.exec = O.pull = O.fetch = O.jobs = O.work = O.chmod = O.symlink = O.dial = O.span = O.sleep = O.partial = O.start = O.feed = O.kill = O.wait = O.listen = O.reply = O.raw = O.lock = O.unlock = -1;
    int fidx[3], gidx[5], aidx[3], sidx2[5], eidx[3], kidx[6], lidx2[2], ridx2[3], cidx2[5], widx[3], didx[4], midx[2], lidx[2], cidx[2], tidx[7], xidx[3], sidx[7], pidx[5], qidx[4], hidx[6], ridx[6];
    static const char *hn5[] = { "url", "method", "headers", "body", "timeout", "save" }, *rn5[] = { "ok", "status", "headers", "body", "error", "size" };
    static const char *fn[] = { "path", "ok", "data" }, *wn[] = { "path", "data", "append" }, *dn[] = { "path", "ok", "names", "kinds" };
    static const int ft[] = { T_BYTES, T_INT, T_BYTES }, wt[] = { T_BYTES, T_BYTES, T_INT };
    static const char *mn[] = { "from", "to" }, *sn[] = { "path", "ok", "kind", "size", "mtime", "mode", "target" }, *cn[] = { "path", "mode" }, *tn6[] = { "host", "port", "send", "timeout", "max", "shut", "tls" }, *xn[] = { "ok", "data", "error" }, *pn[] = { "argv", "stdin", "env", "dir", "timeout" }, *qn[] = { "code", "out", "err", "timedout" };
    static const int mt[] = { T_BYTES, T_BYTES }, st5[] = { T_BYTES, T_INT, T_INT, T_INT, T_INT, T_INT, T_BYTES }, ct[] = { T_BYTES, T_INT }, tt6[] = { T_BYTES, T_INT, T_BYTES, T_INT, T_INT, T_INT, T_INT }, xt[] = { T_INT, T_BYTES, T_BYTES }, qt[] = { T_INT, T_BYTES, T_BYTES, T_INT };
    for (int i = 0; i < I.r->nf; i++) { const char *n = sym_name[I.r->fname[i]]; int t = I.r->fty[i];
        if (!strcmp(n, "args") && cli_ty_arr_bytes(t)) I.args = i; else if (!strcmp(n, "env") && cli_ty_arr_bytes(t)) I.env = i;
        else if (!strcmp(n, "stdin") && t == T_BYTES) I.in = i; else if (!strcmp(n, "now") && t == T_INT) I.now = i;
        else if (!strcmp(n, "entropy") && t == T_BYTES) I.entropy = i;
        else if (!strcmp(n, "tty") && t == T_INT) I.tty = i; else if (!strcmp(n, "cols") && t == T_INT) I.cols = i; else if (!strcmp(n, "rows") && t == T_INT) I.rows = i; else if (!strcmp(n, "step") && t == T_INT) I.step = i;
        else if (!strcmp(n, "signals") && t == T_INT) I.sigs = i;
        else if (!strcmp(n, "locked") && tkind[t] == 2 && telem[t] == T_INT) I.locked = i;
        else if (!strcmp(n, "clock") && t == T_INT) I.clock = i; else if (!strcmp(n, "pid") && t == T_INT) I.pid = i;
        else if (!strcmp(n, "state")) I.state = i; else if (!strcmp(n, "files")) { I.files = i; cli_elem(t, n, fn, ft, 3, fidx); }
        else if (!strcmp(n, "wrote") && tkind[t] == 2 && telem[t] == T_INT) I.wrote = i;
        else if (!strcmp(n, "dirs")) { int dt[] = { T_BYTES, T_INT, arr_of(T_BYTES), arr_of(T_INT) }; I.dirs = i; cli_elem(t, n, dn, dt, 4, didx); }
        else if ((!strcmp(n, "removed") || !strcmp(n, "made") || !strcmp(n, "renamed")) && tkind[t] == 2 && telem[t] == T_INT) *(n[0] == 'r' ? n[2] == 'm' ? &I.removed : &I.renamed : &I.made) = i;
        else if (!strcmp(n, "stats")) { I.stats = i; cli_elem(t, n, sn, st5, 7, sidx); }
        else if (!strcmp(n, "ran")) { I.ran = i; cli_elem(t, n, qn, qt, 4, qidx); }
        else if (!strcmp(n, "chunk") && t == T_BYTES) I.chunk = i; else if (!strcmp(n, "eof") && t == T_INT) I.eof = i;
        else if (!strcmp(n, "fetched")) { int rt[] = { T_INT, T_INT, arr_of(T_BYTES), T_BYTES, T_BYTES, T_INT }; I.fetched = i; cli_elem(t, n, rn5, rt, 6, ridx); }
        else if (!strcmp(n, "done") && tkind[t] == 2) I.done = i;
        else if (!strcmp(n, "dialed")) { I.dialed = i; cli_elem(t, n, xn, xt, 3, xidx); }
        else if (!strcmp(n, "kids")) { static const char *kn[] = { "id", "out", "err", "done", "code", "timedout" }; static const int kt[] = { T_INT, T_BYTES, T_BYTES, T_INT, T_INT, T_INT }; I.kids = i; cli_elem(t, n, kn, kt, 6, kidx); }
        else if (!strcmp(n, "listening") && tkind[t] == 2 && telem[t] == T_INT) I.listening = i;
        else if (!strcmp(n, "conns")) { static const char *cn2[] = { "id", "port", "peer", "data", "closed" }; static const int ct2[] = { T_INT, T_INT, T_BYTES, T_BYTES, T_INT }; I.conns = i; cli_elem(t, n, cn2, ct2, 5, cidx2); }
        else if (!strcmp(n, "spans")) { static const char *gn[] = { "path", "ok", "at", "data", "size" }; static const int gt[] = { T_BYTES, T_INT, T_INT, T_BYTES, T_INT }; I.spans = i; cli_elem(t, n, gn, gt, 5, gidx); }
        else if ((!strcmp(n, "chmodded") || !strcmp(n, "linked")) && tkind[t] == 2 && telem[t] == T_INT) *(n[0] == 'c' ? &I.chmodded : &I.linked) = i;
        else die("run: input record %s has field %s; a program gets only (args (arr bytes)) (env (arr bytes)) (stdin bytes) (now int) (entropy bytes) (step int) (state T) (files (arr F)) (wrote (arr int)) (dirs (arr D)) (removed made renamed (arr int)) (stats (arr S)) (ran (arr Q)) (chunk bytes) (eof int) (fetched (arr R)) (done (arr R)) (chmodded linked (arr int)) (dialed (arr X)) (spans (arr G)) (kids (arr K)) (listening (arr int)) (conns (arr C)) (tty cols rows signals clock pid int) (locked (arr int))", sym_name[I.r->sym], n); }
    for (int i = 0; i < O.r->nf; i++) { const char *n = sym_name[O.r->fname[i]]; int t = O.r->fty[i];
        if (!strcmp(n, "out") && t == T_BYTES) O.out = i; else if (!strcmp(n, "err") && t == T_BYTES) O.err = i;
        else if (!strcmp(n, "code") && t == T_INT) O.code = i; else if (!strcmp(n, "again") && t == T_INT) O.again = i;
        else if (!strcmp(n, "state")) O.state = i; else if (!strcmp(n, "read") && cli_ty_arr_bytes(t)) O.read = i;
        else if (!strcmp(n, "list") && cli_ty_arr_bytes(t)) O.list = i; else if (!strcmp(n, "write")) { O.write = i; cli_elem(t, n, wn, wt, 3, widx); }
        else if (!strcmp(n, "remove") && cli_ty_arr_bytes(t)) O.remove = i; else if (!strcmp(n, "mkdir") && cli_ty_arr_bytes(t)) O.mkdir = i;
        else if (!strcmp(n, "lock") && cli_ty_arr_bytes(t)) O.lock = i; else if (!strcmp(n, "unlock") && cli_ty_arr_bytes(t)) O.unlock = i;
        else if (!strcmp(n, "stat") && cli_ty_arr_bytes(t)) O.stat = i; else if (!strcmp(n, "rename")) { O.rename = i; cli_elem(t, n, mn, mt, 2, midx); }
        else if (!strcmp(n, "exec")) { int ptys[] = { arr_of(T_BYTES), T_BYTES, arr_of(T_BYTES), T_BYTES, T_INT }; O.exec = i; cli_elem(t, n, pn, ptys, 5, pidx); }
        else if (!strcmp(n, "pull") && t == T_INT) O.pull = i; else if (!strcmp(n, "sleep") && t == T_INT) O.sleep = i; else if (!strcmp(n, "partial") && t == T_INT) O.partial = i; else if (!strcmp(n, "raw") && t == T_INT) O.raw = i; else if (!strcmp(n, "jobs") && t == T_INT) O.jobs = i;
        else if (!strcmp(n, "fetch")) { int ht[] = { T_BYTES, T_BYTES, arr_of(T_BYTES), T_BYTES, T_INT, T_BYTES }; O.fetch = i; cli_elem(t, n, hn5, ht, 6, hidx); }
        else if (!strcmp(n, "work") && tkind[t] == 2) O.work = i;
        else if (!strcmp(n, "chmod")) { O.chmod = i; cli_elem(t, n, cn, ct, 2, cidx); } else if (!strcmp(n, "symlink")) { O.symlink = i; cli_elem(t, n, mn, mt, 2, lidx); }
        else if (!strcmp(n, "dial")) { O.dial = i; cli_elem(t, n, tn6, tt6, 7, tidx); }
        else if (!strcmp(n, "start")) { int ptys[] = { arr_of(T_BYTES), T_BYTES, arr_of(T_BYTES), T_BYTES, T_INT }; O.start = i; cli_elem(t, n, pn, ptys, 5, sidx2); }
        else if (!strcmp(n, "feed")) { static const char *en[] = { "id", "data", "close" }; static const int et[] = { T_INT, T_BYTES, T_INT }; O.feed = i; cli_elem(t, n, en, et, 3, eidx); }
        else if (!strcmp(n, "kill") && tkind[t] == 2 && telem[t] == T_INT) O.kill = i; else if (!strcmp(n, "wait") && t == T_INT) O.wait = i;
        else if (!strcmp(n, "listen")) { static const char *ln2[] = { "host", "port" }; static const int lt2[] = { T_BYTES, T_INT }; O.listen = i; cli_elem(t, n, ln2, lt2, 2, lidx2); }
        else if (!strcmp(n, "reply")) { static const char *rn2[] = { "id", "data", "close" }; static const int rt2[] = { T_INT, T_BYTES, T_INT }; O.reply = i; cli_elem(t, n, rn2, rt2, 3, ridx2); }
        else if (!strcmp(n, "span")) { static const char *an[] = { "path", "at", "len" }; static const int at[] = { T_BYTES, T_INT, T_INT }; O.span = i; cli_elem(t, n, an, at, 3, aidx); }
        else die("run: output record %s has field %s; the runtime reads only (out bytes) (err bytes) (code int) (again int) (state T) (read (arr bytes)) (write (arr W)) (list (arr bytes)) (remove mkdir stat (arr bytes)) (rename (arr M)) (exec (arr P)) (jobs int) (pull int) (fetch (arr H)) (work (arr W)) (chmod (arr C)) (symlink (arr M)) (dial (arr T)) (span (arr S)) (sleep int) (partial int) (start (arr P)) (feed (arr F)) (kill (arr int)) (wait int) (listen (arr L)) (reply (arr R)) (raw int) (lock unlock (arr bytes))", sym_name[O.r->sym], n); }
    int sty = -1;
    if (I.state >= 0 || O.state >= 0) { if (I.state < 0 || O.state < 0 || I.r->fty[I.state] != O.r->fty[O.state]) die("run: state must be a field of both records, of the same type");
        sty = I.r->fty[I.state]; } /* a db in the state is kept out of the arena like a commit (db_keep), and released with its generation */
    if ((I.files >= 0) != (O.read >= 0) || (I.wrote >= 0) != (O.write >= 0) || (I.dirs >= 0) != (O.list >= 0))
        die("run: files goes with read, wrote with write and dirs with list: name both or neither");
    if ((I.removed >= 0) != (O.remove >= 0) || (I.made >= 0) != (O.mkdir >= 0) || (I.renamed >= 0) != (O.rename >= 0) || (I.stats >= 0) != (O.stat >= 0) || (I.ran >= 0) != (O.exec >= 0) || (I.chunk >= 0) != (O.pull >= 0) || (I.fetched >= 0) != (O.fetch >= 0))
        die("run: removed goes with remove, made with mkdir, renamed with rename, stats with stat, ran with exec, chunk with pull and fetched with fetch: name both or neither");
    if ((I.done >= 0) != (O.work >= 0) || (I.chmodded >= 0) != (O.chmod >= 0) || (I.linked >= 0) != (O.symlink >= 0) || (I.dialed >= 0) != (O.dial >= 0) || (I.spans >= 0) != (O.span >= 0) || (I.kids >= 0) != (O.start >= 0)) die("run: done goes with work, chmodded with chmod, linked with symlink, dialed with dial, spans with span and kids with start: name both or neither");
    if ((O.feed >= 0 || O.kill >= 0) && O.start < 0) die("run: feed and kill need start (and kids)");
    if (I.sigs >= 0) cli_sig_init();
    if (O.wait >= 0 && O.start < 0 && O.listen < 0) die("run: wait needs start (and kids) or listen (and conns)");
    if ((I.listening >= 0) != (O.listen >= 0) || (I.conns >= 0) != (O.listen >= 0) || (O.reply >= 0 && O.listen < 0)) die("run: listen goes with listening and conns (and reply)");
    Def *wk = NULL; if (O.work >= 0) { char wn[512]; snprintf(wn, sizeof wn, "%s.work", sym_name[d->sym]); int ws = intern(wn, strlen(wn)); wk = ws >= 0 ? defs[ws] : NULL;
        int Wt = telem[O.r->fty[O.work]], Rt = telem[I.r->fty[I.done]];
        if (!wk || wk->kind != D_FN || wk->np != 1 || wk->pty[0] != Wt || wk->rty != Rt) die("run: work needs a worker (def %s ((w W)) R ...), W the element of work and R of done", wn);
        if (cli_has_db(Wt, 0) || cli_has_db(Rt, 0)) die("run: work and done cannot hold a db"); }
    /* what lives for the whole run: arguments, environment, stdin (heap generation that is never freed) */
    cli_cur = 0; i64 args = 0, env = 0, in = 0;
    if (I.args >= 0) { args = cli_block(argc, 0); for (int i = 0; i < argc; i++) ((i64 *)args)[1 + i] = cli_bytes(argv[i], strlen(argv[i]), 1); }
    if (I.env >= 0) { extern char **environ; int n = 0; while (environ[n]) n++; char **e = xmalloc((n + 1) * sizeof(char *)); memcpy(e, environ, n * sizeof(char *));
        qsort(e, n, sizeof(char *), cli_strcmp); env = cli_block(n, 0); for (int i = 0; i < n; i++) ((i64 *)env)[1 + i] = cli_bytes(e[i], strlen(e[i]), 1); free(e); }
    if (I.in >= 0) { in = cli_readb(0, NULL, 1); if (in < 0) in = cli_bytes("", 0, 1); }
    cli_ng[0] = 0; cli_bp[0] = cli_be[0] = 0; cli_cur = 1; /* generation 0 above is permanent: forget its blocks so no keep frees them */
    i64 state = sty >= 0 ? cli_zero(sty, 0) : 0, files = 0, wrote = 0, dirs = 0, removed = 0, made = 0, renamed = 0, stats = 0, ran = 0, chunk = 0, fetched = 0, done = 0, chmodded = 0, linked = 0, locked = 0, dialed = 0, spans = 0, kids = 0, lsn = 0, conns = 0; int eof = 0;
    const char *ms = getenv("PURE_MAX_STEPS"); i64 max = ms ? atoll(ms) : 100000000; int Fty = I.files >= 0 ? telem[I.r->fty[I.files]] : 0, Dty = I.dirs >= 0 ? telem[I.r->fty[I.dirs]] : 0;
    for (i64 step = 0;; step++) {
        if (step >= max) { fprintf(stderr, "pure: program ran %lld steps (PURE_MAX_STEPS)\n", (long long)max); return 4; }
        arena_reset(); i64 x = arena_block(I.r->nf, 0);
        if (I.args >= 0) FLD(x, I.args) = args; if (I.env >= 0) FLD(x, I.env) = env; if (I.in >= 0) FLD(x, I.in) = in;
        if (I.now >= 0) { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); FLD(x, I.now) = (i64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000; }
        if (I.entropy >= 0) { u8 r[32]; if (getentropy(r, 32)) die("run: getentropy"); FLD(x, I.entropy) = cli_bytes((const char *)r, 32, 0); }
        if (I.tty >= 0) FLD(x, I.tty) = !!isatty(0) | !!isatty(1) << 1 | !!isatty(2) << 2;
        if (I.cols >= 0 || I.rows >= 0) { /* the terminal's size, asked each step so a resize shows: stdout's, else stderr's or stdin's; 0 without one */
            struct winsize ws = { 0 }; int ok = !ioctl(1, TIOCGWINSZ, &ws) || !ioctl(2, TIOCGWINSZ, &ws) || !ioctl(0, TIOCGWINSZ, &ws);
            if (I.cols >= 0) FLD(x, I.cols) = ok ? ws.ws_col : 0; if (I.rows >= 0) FLD(x, I.rows) = ok ? ws.ws_row : 0; }
        if (I.clock >= 0) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); FLD(x, I.clock) = (i64)ts.tv_sec * 1000000000 + ts.tv_nsec; }
        if (I.pid >= 0) FLD(x, I.pid) = getpid();
        if (I.sigs >= 0) FLD(x, I.sigs) = __atomic_exchange_n(&cli_sigs, 0, __ATOMIC_SEQ_CST);
        if (I.step >= 0) FLD(x, I.step) = step; if (I.state >= 0) FLD(x, I.state) = state;
        if (I.files >= 0) FLD(x, I.files) = files ? files : arena_block(0, 0);
        if (I.wrote >= 0) FLD(x, I.wrote) = wrote ? wrote : arena_block(0, 0);
        if (I.dirs >= 0) FLD(x, I.dirs) = dirs ? dirs : arena_block(0, 0);
        if (I.locked >= 0) FLD(x, I.locked) = locked ? locked : arena_block(0, 0);
        if (I.removed >= 0) FLD(x, I.removed) = removed ? removed : arena_block(0, 0); if (I.made >= 0) FLD(x, I.made) = made ? made : arena_block(0, 0);
        if (I.renamed >= 0) FLD(x, I.renamed) = renamed ? renamed : arena_block(0, 0); if (I.stats >= 0) FLD(x, I.stats) = stats ? stats : arena_block(0, 0);
        if (I.ran >= 0) FLD(x, I.ran) = ran ? ran : arena_block(0, 0); if (I.chunk >= 0) FLD(x, I.chunk) = chunk ? chunk : arena_block(0, 1); if (I.eof >= 0) FLD(x, I.eof) = eof;
        if (I.fetched >= 0) FLD(x, I.fetched) = fetched ? fetched : arena_block(0, 0); if (I.done >= 0) FLD(x, I.done) = done ? done : arena_block(0, 0);
        if (I.chmodded >= 0) FLD(x, I.chmodded) = chmodded ? chmodded : arena_block(0, 0); if (I.linked >= 0) FLD(x, I.linked) = linked ? linked : arena_block(0, 0);
        if (I.dialed >= 0) FLD(x, I.dialed) = dialed ? dialed : arena_block(0, 0); if (I.spans >= 0) FLD(x, I.spans) = spans ? spans : arena_block(0, 0); if (I.kids >= 0) FLD(x, I.kids) = kids ? kids : arena_block(0, 0);
        if (I.listening >= 0) FLD(x, I.listening) = lsn ? lsn : arena_block(0, 0); if (I.conns >= 0) FLD(x, I.conns) = conns ? conns : arena_block(0, 0);
        if (dbg_rec) dbg_record(d, 0, x, 0); /* PURE_RECORD: each step's input, for pure debug --replay */
        i64 o = call_fn(d, &x, 0);
        if (O.out >= 0) cli_put(1, FLD(o, O.out)); if (O.err >= 0) cli_put(2, FLD(o, O.err));
        int again = O.again >= 0 && FLD(o, O.again);
        if (!again) { cli_cooked(); cli_kid_end(); if (O.reply >= 0) { cli_reply(FLD(o, O.reply), ridx2); cli_net_end(); } return O.code >= 0 ? (int)(FLD(o, O.code) & 255) : 0; }
        /* effects: writes in order, then reads and listings; their results go to the next step (in the arena, copied with the state) */
        cli_each(o, O.unlock, cli_unlock); i64 lkd = cli_each(o, O.lock, cli_lock);
        i64 mk = cli_each(o, O.mkdir, cli_mkdir), rmv = 0, rnm = 0;
        i64 w = O.write >= 0 ? FLD(o, O.write) : 0, nw = w ? *(i64 *)w : 0; i64 wr = arena_block(nw, 0);
        for (i64 i = 0; i < nw; i++) { i64 e = ((i64 *)w)[1 + i], p = FLD(e, widx[0]), b = widx[1] >= 0 ? FLD(e, widx[1]) : 0; int app = widx[2] >= 0 && FLD(e, widx[2]);
            char path[4096]; i64 pn = *(i64 *)p; int ok = 0;
            if (pn > 0 && pn < (i64)sizeof path && !memchr((char *)p + 8, 0, pn)) { memcpy(path, (char *)p + 8, pn); path[pn] = 0;
                int fd = open(path, O_WRONLY | O_CREAT | (app ? O_APPEND : O_TRUNC), 0644);
                if (fd >= 0) { ok = 1; if (b) { const char *s = (const char *)b + 8; i64 n = *(i64 *)b; while (n > 0) { ssize_t r = write(fd, s, n); if (r < 0 && errno == EINTR) continue; if (r <= 0) { ok = 0; break; } s += r; n -= r; } }
                    if (close(fd)) ok = 0; } }
            ((i64 *)wr)[1 + i] = ok; }
        if (O.rename >= 0) { i64 a = FLD(o, O.rename), n = *(i64 *)a; rnm = arena_block(n, 0);
            for (i64 i = 0; i < n; i++) { i64 e = ((i64 *)a)[1 + i]; char f[4096], t[4096]; ((i64 *)rnm)[1 + i] = midx[0] >= 0 && midx[1] >= 0 && cli_cpath(FLD(e, midx[0]), f) && cli_cpath(FLD(e, midx[1]), t) && !rename(f, t); } }
        rmv = cli_each(o, O.remove, cli_remove);
        i64 lnk = 0, chm = 0; /* after the removes, so a link can replace an old one; symlink(from, to): a link at to whose target is from, as ln -s from to */
        if (O.symlink >= 0) { i64 a = FLD(o, O.symlink), n = *(i64 *)a; lnk = arena_block(n, 0);
            for (i64 i = 0; i < n; i++) { i64 e = ((i64 *)a)[1 + i]; char f[4096], t[4096]; ((i64 *)lnk)[1 + i] = lidx[0] >= 0 && lidx[1] >= 0 && cli_cpath(FLD(e, lidx[0]), f) && cli_cpath(FLD(e, lidx[1]), t) && !symlink(f, t); } }
        if (O.chmod >= 0) { i64 a = FLD(o, O.chmod), n = *(i64 *)a; chm = arena_block(n, 0);
            for (i64 i = 0; i < n; i++) { i64 e = ((i64 *)a)[1 + i]; char f[4096]; i64 m = cidx[1] >= 0 ? FLD(e, cidx[1]) : 0;
                ((i64 *)chm)[1 + i] = cidx[0] >= 0 && m >= 0 && m <= 07777 && cli_cpath(FLD(e, cidx[0]), f) && !chmod(f, (mode_t)m); } }
        i64 rn = 0; if (O.exec >= 0) rn = cli_execs(FLD(o, O.exec), pidx, defs[telem[telem[I.r->fty[I.ran]]]], qidx, O.jobs >= 0 ? (int)FLD(o, O.jobs) : 1);
        i64 fe = O.fetch >= 0 ? cli_fetch(FLD(o, O.fetch), hidx, defs[telem[telem[I.r->fty[I.fetched]]]], ridx) : 0;
        i64 dl = O.dial >= 0 ? cli_dial(FLD(o, O.dial), tidx, defs[telem[telem[I.r->fty[I.dialed]]]], xidx) : 0;
        i64 wd = wk ? cli_work(FLD(o, O.work), wk, telem[I.r->fty[I.done]], O.jobs >= 0 ? (int)FLD(o, O.jobs) : 0) : 0;
        i64 ln = O.listen >= 0 ? cli_listen(FLD(o, O.listen), lidx2) : 0; if (O.reply >= 0) cli_reply(FLD(o, O.reply), ridx2);
        if (O.start >= 0) cli_kid_start(FLD(o, O.start), sidx2); if (O.feed >= 0) cli_kid_feed(FLD(o, O.feed), eidx); if (O.kill >= 0) cli_kid_kill(FLD(o, O.kill));
        if (O.sleep >= 0) { i64 ms = FLD(o, O.sleep); if (ms > 86400000) ms = 86400000; /* a pause after the actions, before what the next step observes (reads, listings, stats, stdin): polling, retries with backoff */
            if (ms > 0) { struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 }; while (!cli_sigs && nanosleep(&ts, &ts) && errno == EINTR) {} } }
        i64 rd = O.read >= 0 ? FLD(o, O.read) : 0, nr = rd ? *(i64 *)rd : 0; i64 fs = 0;
        if (I.files >= 0) { Def *F = defs[telem[Fty]]; fs = arena_block(nr, 0);
            for (i64 i = 0; i < nr; i++) { i64 p = ((i64 *)rd)[1 + i], pn = *(i64 *)p, e = arena_block(F->nf, 0); char path[4096];
                i64 b = -1; if (pn > 0 && pn < (i64)sizeof path && !memchr((char *)p + 8, 0, pn)) { memcpy(path, (char *)p + 8, pn); path[pn] = 0; b = cli_readb(-1, path, 0); }
                if (fidx[0] >= 0) FLD(e, fidx[0]) = p; if (fidx[1] >= 0) FLD(e, fidx[1]) = b >= 0; if (fidx[2] >= 0) FLD(e, fidx[2]) = b >= 0 ? b : cli_bytes("", 0, 0);
                ((i64 *)fs)[1 + i] = e; } }
        i64 ls = O.list >= 0 ? FLD(o, O.list) : 0, nl = ls ? *(i64 *)ls : 0, ds = 0;
        if (I.dirs >= 0) { Def *D = defs[telem[Dty]]; ds = arena_block(nl, 0);
            for (i64 i = 0; i < nl; i++) { i64 p = ((i64 *)ls)[1 + i], pn = *(i64 *)p, e = arena_block(D->nf, 0); char path[4096]; DIR *dr = NULL; int cnt = 0, cap = 0; char **names = NULL;
                if (pn > 0 && pn < (i64)sizeof path && !memchr((char *)p + 8, 0, pn)) { memcpy(path, (char *)p + 8, pn); path[pn] = 0; dr = opendir(path); }
                if (dr) { struct dirent *de; while ((de = readdir(dr))) { if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
                        if (cnt == cap) names = realloc(names, (cap = cap ? 2 * cap : 64) * sizeof(char *)); size_t nl = strlen(de->d_name); char *nm = xmalloc(nl + 2);
                        nm[0] = de->d_type == DT_DIR ? 'd' : de->d_type == DT_UNKNOWN ? '?' : 'f'; memcpy(nm + 1, de->d_name, nl + 1); names[cnt++] = nm; } closedir(dr); } /* the kind from d_type, lstat only where the file system leaves it unknown */
                qsort(names, cnt, sizeof(char *), cli_namecmp); i64 a = arena_block(cnt, 0), kd = arena_block(cnt, 0);
                for (int k = 0; k < cnt; k++) { ((i64 *)a)[1 + k] = cli_bytes(names[k] + 1, strlen(names[k] + 1), 0);
                    if (didx[3] >= 0) { int dir = names[k][0] == 'd'; if (names[k][0] == '?') { char full[8192]; struct stat st; snprintf(full, sizeof full, "%s/%s", path, names[k] + 1); dir = !lstat(full, &st) && S_ISDIR(st.st_mode); } ((i64 *)kd)[1 + k] = dir; }
                    free(names[k]); } free(names);
                if (didx[0] >= 0) FLD(e, didx[0]) = p; if (didx[1] >= 0) FLD(e, didx[1]) = dr != NULL; if (didx[2] >= 0) FLD(e, didx[2]) = a; if (didx[3] >= 0) FLD(e, didx[3]) = kd; ((i64 *)ds)[1 + i] = e; } }
        i64 sts = 0; if (O.stat >= 0) { i64 a = FLD(o, O.stat), n = *(i64 *)a; Def *S = defs[telem[telem[I.r->fty[I.stats]]]]; sts = arena_block(n, 0);
            for (i64 i = 0; i < n; i++) { i64 p = ((i64 *)a)[1 + i], e = arena_block(S->nf, 0); char path[4096]; struct stat st; int ok = cli_cpath(p, path) && !lstat(path, &st);
                i64 v[7] = { p, ok, !ok ? 0 : S_ISREG(st.st_mode) ? 0 : S_ISDIR(st.st_mode) ? 1 : S_ISLNK(st.st_mode) ? 2 : 3, ok ? st.st_size : 0, 0, ok ? st.st_mode & 07777 : 0, 0 };
                if (sidx[6] >= 0) { char tg[4096]; ssize_t k = ok && S_ISLNK(st.st_mode) ? readlink(path, tg, sizeof tg) : -1; v[6] = cli_bytes(tg, k > 0 ? (size_t)k : 0, 0); }
#if defined(__APPLE__)
                if (ok) v[4] = (i64)st.st_mtimespec.tv_sec * 1000 + st.st_mtimespec.tv_nsec / 1000000;
#else
                if (ok) v[4] = (i64)st.st_mtim.tv_sec * 1000 + st.st_mtim.tv_nsec / 1000000;
#endif
                for (int k = 0; k < 7; k++) if (sidx[k] >= 0) FLD(e, sidx[k]) = v[k]; ((i64 *)sts)[1 + i] = e; } }
        i64 sps = 0; if (O.span >= 0) { i64 a = FLD(o, O.span), n = *(i64 *)a; Def *G = defs[telem[telem[I.r->fty[I.spans]]]]; sps = arena_block(n, 0);
            for (i64 i = 0; i < n; i++) { i64 e = ((i64 *)a)[1 + i], g = arena_block(G->nf, 0), p = aidx[0] >= 0 ? FLD(e, aidx[0]) : arena_block(0, 1);
                i64 v[5] = { p, 0, 0, 0, 0 }; cli_span(p, aidx[1] >= 0 ? FLD(e, aidx[1]) : 0, aidx[2] >= 0 ? FLD(e, aidx[2]) : 0, v);
                for (int k = 0; k < 5; k++) if (gidx[k] >= 0) FLD(g, gidx[k]) = v[k]; ((i64 *)sps)[1 + i] = g; } }
        i64 kd = 0, cs = 0; if (I.kids >= 0 || I.conns >= 0) { cli_kid_poll(O.wait >= 0 ? FLD(o, O.wait) : 0);
            if (I.kids >= 0) kd = cli_kid_report(defs[telem[telem[I.r->fty[I.kids]]]], kidx); if (I.conns >= 0) cs = cli_conn_report(defs[telem[telem[I.r->fty[I.conns]]]], cidx2); }
        if (O.raw >= 0) cli_raw(FLD(o, O.raw) != 0);
        i64 ck = 0; if (O.pull >= 0) { i64 want = FLD(o, O.pull); if (want < 0) want = 0; if (want > (1 << 30)) want = 1 << 30; ck = arena_block(want, 1); i64 got = 0;
            int some = O.partial >= 0 && FLD(o, O.partial); /* partial: whatever the first read brings (a line typed at a terminal), not the full count */
            while (got < want && !eof && !(cli_sigs && I.sigs >= 0)) { ssize_t r = read(0, (char *)ck + 8 + got, want - got); if (r < 0 && errno == EINTR) { if (cli_sigs) break; continue; } if (r <= 0) { eof = 1; break; } got += r; if (some) break; }
            *(i64 *)ck = got; }
        /* everything the next step sees, copied out of the arena as one generation (the previous one is freed) */
        {   int old = cli_cur; cli_cur ^= 1; cli_mcap = 1024; cli_mused = 0; cli_memo = calloc(2 * cli_mcap, sizeof(i64));
            if (sty >= 0) state = cli_copy(FLD(o, O.state), sty);
            files = I.files >= 0 ? cli_copy(fs, I.r->fty[I.files]) : 0;
            wrote = I.wrote >= 0 ? cli_copy(wr, I.r->fty[I.wrote]) : 0;
            dirs = I.dirs >= 0 ? cli_copy(ds, I.r->fty[I.dirs]) : 0;
            removed = I.removed >= 0 ? cli_copy(rmv, I.r->fty[I.removed]) : 0; made = I.made >= 0 ? cli_copy(mk, I.r->fty[I.made]) : 0;
            renamed = I.renamed >= 0 ? cli_copy(rnm, I.r->fty[I.renamed]) : 0; stats = I.stats >= 0 ? cli_copy(sts, I.r->fty[I.stats]) : 0;
            ran = I.ran >= 0 ? cli_copy(rn, I.r->fty[I.ran]) : 0; chunk = I.chunk >= 0 ? cli_copy(ck, T_BYTES) : 0; fetched = I.fetched >= 0 ? cli_copy(fe, I.r->fty[I.fetched]) : 0; done = I.done >= 0 ? cli_copy(wd, I.r->fty[I.done]) : 0;
            locked = I.locked >= 0 ? cli_copy(lkd ? lkd : arena_block(0, 0), I.r->fty[I.locked]) : 0;
            chmodded = I.chmodded >= 0 ? cli_copy(chm, I.r->fty[I.chmodded]) : 0; linked = I.linked >= 0 ? cli_copy(lnk, I.r->fty[I.linked]) : 0;
            dialed = I.dialed >= 0 ? cli_copy(dl, I.r->fty[I.dialed]) : 0; spans = I.spans >= 0 ? cli_copy(sps, I.r->fty[I.spans]) : 0; kids = I.kids >= 0 ? cli_copy(kd, I.r->fty[I.kids]) : 0;
            lsn = I.listening >= 0 ? cli_copy(ln ? ln : arena_block(0, 0), I.r->fty[I.listening]) : 0; conns = I.conns >= 0 ? cli_copy(cs, I.r->fty[I.conns]) : 0;
            free(cli_memo); for (size_t i = 0; i < cli_ng[old]; i++) free(cli_gen[old][i]); cli_ng[old] = 0; cli_bp[old] = cli_be[old] = 0;
            for (size_t i = 0; i < cli_nd[old]; i++) db_release(cli_dbs[old][i]); cli_nd[old] = 0; }
    }
}
/* ---- pure build on a program entry: a bundle.  The executable is this pure binary with the program appended:
 * each file's path and text, the entry's name, then the payload length and a magic trailer.  Started, it finds
 * the trailer, loads the files from memory, compiles them (no code cache on disk) and runs the entry as pure run
 * would, with argv[1..] as args.  So the shipped program is the source the tests ran, compiled by the same
 * compiler; the native ELF (src/elf.c) is still int-only.  Bundles run where pure runs (Linux, macOS). */
static const char bundle_magic[8] = { 'P', 'U', 'R', 'E', 'B', 'N', 'D', '1' };
static void bput32(Buf *b, u32 v) { bput(b, &v, 4); }
static int bundle_write(char **files, int nf, const char *entry, const char *out) {
    char self[4096]; if (os_self_exe(self, sizeof self)) die("build: cannot find the pure executable");
    size_t n; char *exe = read_file(self, &n);
    { size_t k = n; if (n > 16 && !memcmp(exe + n - 8, bundle_magic, 8)) { u64 pl; memcpy(&pl, exe + n - 16, 8); k = n - 16 - pl; } n = k; } /* never nest a bundle */
    Buf b = { 0 }; bput(&b, exe, n); free(exe); size_t p0 = b.n;
    /* only the forms the entry needs: its static closure (definitions, records), the expansions that make any of
     * them, and every template (instances are made again when a kept form names them).  Tests, claims and unused
     * library code stay out, so a run parses and compiles what it can execute and nothing else. */
    u8 *keep = xcalloc(MAXSYM, 1); int *st = xmalloc(MAXSYM * sizeof(int)), sp = 0, root = intern(entry, strlen(entry));
    if (root >= 0 && defs[root]) { keep[root] = 1; st[sp++] = root; }
    { char wn[512]; snprintf(wn, sizeof wn, "%s.work", entry); int w = intern(wn, strlen(wn)); if (w >= 0 && defs[w] && !keep[w]) { keep[w] = 1; st[sp++] = w; } } /* a program's worker (work) */
    while (sp) { Def *d = defs[st[--sp]]; if (!d) continue; for (int i = 0; i < d->ncallees; i++) { int c = d->callees[i]; if (c >= 0 && !keep[c]) { keep[c] = 1; st[sp++] = c; } } }
    bput32(&b, nf);
    for (int i = 0; i < nf; i++) { bput32(&b, strlen(files[i])); bput(&b, files[i], strlen(files[i]));
        Buf t = { 0 }; LdFile *L = ld_file && i < ld_n ? &ld_file[i] : NULL;
        if (!L || !L->t) { size_t m; char *r = read_file(files[i], &m); bput(&t, r, m); free(r); }
        else for (int k = 0; k < L->nf; k++) { int y = L->f[k].sym, use = y == -1 || (y >= 0 && keep[y]);
            if (y <= -2) { LdForm *f = &ld_forms[-2 - y]; for (int j = 0; j < f->nsyms && !use; j++) use = keep[f->syms[j]]; }
            if (use) { bput(&t, L->t + L->f[k].off, L->f[k].n); bput(&t, "\n", 1); } }
        u64 mm = t.n; bput(&b, &mm, 8); bput(&b, t.p, t.n); free(t.p); }
    free(keep); free(st);
    bput32(&b, strlen(entry)); bput(&b, entry, strlen(entry)); u64 pl = b.n - p0; bput(&b, &pl, 8); bput(&b, bundle_magic, 8);
    int fd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0755); if (fd < 0) die("build: cannot write %s", out);
    for (size_t o = 0; o < b.n;) { ssize_t r = write(fd, b.p + o, b.n - o); if (r <= 0) die("build: write %s", out); o += r; } fchmod(fd, 0755); close(fd);
    int size = (int)b.n; free(b.p); return size;
}
static int bundle_main(int argc, char **argv) { /* -1: this executable is pure itself, not a bundle */
    char self[4096]; if (os_self_exe(self, sizeof self)) return -1;
    int fd = open(self, O_RDONLY); if (fd < 0) return -1; struct stat st; char tr[16];
    if (fstat(fd, &st) || st.st_size < 16 || pread(fd, tr, 16, st.st_size - 16) != 16 || memcmp(tr + 8, bundle_magic, 8)) { close(fd); return -1; }
    u64 pl; memcpy(&pl, tr, 8); if (pl > (u64)st.st_size - 16) { close(fd); return -1; }
    char *p = xmalloc(pl); if (pread(fd, p, pl, st.st_size - 16 - pl) != (ssize_t)pl) die("bundle: read"); close(fd);
    setenv("PURE_CACHE", "off", 1); pack_open(); sym_init(); runtime_init(); db_init();
    const char *q = p; u32 nf; memcpy(&nf, q, 4); q += 4; char **paths = xmalloc(nf * sizeof(char *)); char **texts = xmalloc(nf * sizeof(char *)); u64 *lens = xmalloc(nf * 8);
    for (u32 i = 0; i < nf; i++) { u32 k; memcpy(&k, q, 4); q += 4; paths[i] = strndup(q, k); q += k; memcpy(&lens[i], q, 8); q += 8; texts[i] = (char *)q; q += lens[i]; }
    u32 k; memcpy(&k, q, 4); q += 4; char *entry = strndup(q, k);
    ld_paths = paths; ld_n = nf; ld_fh = xcalloc(nf, sizeof(H)); ld_st = xcalloc(nf, sizeof(struct stat)); if (!def_file) def_file = xcalloc(MAXSYM, sizeof *def_file);
    for (u32 i = 0; i < nf; i++) { ld_fi = i; load_forms(texts[i], lens[i], paths[i]); ld_fi = -1; } /* texts stay: definitions point into them */
    load_finish(); compile_all(0, NULL);
    Def *d = defs[intern(entry, strlen(entry))]; if (!d || d->kind != D_FN) die("bundle: no function %s", entry);
    return cli_main(d, argc - 1, argv + 1);
}

/* ---- pure build on a program entry, as a compiled image: the runtime alone (build/pure-rt, this source built with
 * PURE_RT: no reader, type checker, code generator, prover or drivers, which the linker then drops) with the
 * program's machine code appended.  The payload holds the symbol names in id order (interned first, as the code
 * pack's syms file is, so every slot id the code names is the same), the type tables, the records, and each
 * function of the entry's closure (and its worker's) as the production code this compiler generated: the code a
 * test of production code runs.  Generated code is position-independent and names only the slot table, so the
 * runtime copies it into its code region and stores its address in the slot; primitives are installed by db_init
 * as everywhere.  The image targets the machine of the runtime beside this compiler. */
static int image_needs_cx; static char image_rt_used[4400];
static const char image_magic[8] = { 'P', 'U', 'R', 'E', 'I', 'M', 'G', '1' };
static void iput(Buf *b, i64 v) { int32_t x = (int32_t)v; bput(b, &x, 4); }
static void iputs(Buf *b, const int *a, int n) { for (int i = 0; i < n; i++) iput(b, a ? a[i] : 0); }
static int image_crypto(const u8 *keep, Def *root) { /* the closure reaches crypto (AWS-LC) or a fetch (TLS) */
    static const char *cx[] = { "mac", "presign", "sig-verify", "sign", "public-key", "hmac-sha256", "sha256", "sha256-more", "sha256-end", "md5", "hmac-md5", "sha1", "hmac-sha1", "mac-sha1", "p256-ecdh", "p256-public", "aes128gcm", "encrypt", "decrypt", "decrypt-hkdf384", "encrypt-hkdf384", "gcm-seal", "gcm-open", 0 };
    for (int i = 0; cx[i]; i++) { int y = intern(cx[i], strlen(cx[i])); if (keep[y]) return 1; }
    Def *O = cli_rec(root->rty); for (int i = 0; O && i < O->nf; i++) if (!strcmp(sym_name[O->fname[i]], "fetch")) return 1;
    return 0;
}
static int image_write(const char *entry, const char *out, const char *rt0) {
    int root0 = intern(entry, strlen(entry)); char rt[4300]; snprintf(rt, sizeof rt, "%s", rt0);
    { u8 *k = xcalloc(MAXSYM, 1); int *st = xmalloc(MAXSYM * sizeof(int)), sp = 0; k[root0] = 1; st[sp++] = root0;
      char wn[512]; snprintf(wn, sizeof wn, "%s.work", entry); int w = intern(wn, strlen(wn)); if (defs[w] && !k[w]) { k[w] = 1; st[sp++] = w; }
      while (sp) { Def *d = defs[st[--sp]]; if (!d) continue; for (int i = 0; i < d->ncallees; i++) { int c = d->callees[i]; if (c >= 0 && !k[c]) { k[c] = 1; st[sp++] = c; } } }
      /* no crypto and no TLS reachable: the runtime built without AWS-LC (its in-tree crypto is never reached, and it refuses an image that says otherwise) */
      image_needs_cx = image_crypto(k, defs[root0]); char lite[4400]; snprintf(lite, sizeof lite, "%s-lite", rt0);
      if (!image_needs_cx && !access(lite, R_OK)) snprintf(rt, sizeof rt, "%s", lite); free(k); free(st); }
    size_t n; char *exe = read_file(rt, &n); if (!exe) die("build: no runtime at %s (make builds it: build/pure-rt)", rt);
    if (n > 16 && !memcmp(exe + n - 8, image_magic, 8)) die("build: %s already holds a program", rt);
    Buf b = { 0 }; bput(&b, exe, n); free(exe); size_t p0 = b.n;
    u8 *keep = xcalloc(MAXSYM, 1); int *st = xmalloc(MAXSYM * sizeof(int)), sp = 0, root = intern(entry, strlen(entry));
    char wn[512]; snprintf(wn, sizeof wn, "%s.work", entry); int w = intern(wn, strlen(wn));
    keep[root] = 1; st[sp++] = root; if (defs[w] && defs[w]->kind == D_FN) { keep[w] = 1; st[sp++] = w; }
    while (sp) { Def *d = defs[st[--sp]]; if (!d) continue; for (int i = 0; i < d->ncallees; i++) { int c = d->callees[i]; if (c >= 0 && !keep[c]) { keep[c] = 1; st[sp++] = c; } } }
    /* names of definitions the image leaves out only hold their ids: a placeholder that no source name can spell */
    iput(&b, nsym); for (int i = 0; i < nsym; i++) { Def *d = defs[i]; char ph[16]; const char *nm = sym_name[i];
        if (d && !keep[i] && !d->native && d->kind != D_REC) { snprintf(ph, sizeof ph, "\x01%x", i); nm = ph; }
        int l = strlen(nm); iput(&b, l); bput(&b, nm, l); }
    iput(&b, ntypes); iputs(&b, tkind, ntypes); iputs(&b, telem, ntypes);
    int nd = 0, code = 0; for (int i = 0; i < nsym; i++) { Def *d = defs[i]; nd += d && (d->kind == D_REC || (keep[i] && d->kind == D_FN && !d->native)); }
    iput(&b, nd);
    for (int i = 0; i < nsym; i++) { Def *d = defs[i]; if (!d || !(d->kind == D_REC || (keep[i] && d->kind == D_FN && !d->native))) continue;
        if (d->fix) die("build: %s is a fixture; a compiled image holds no fixtures", sym_name[i]);
        iput(&b, i); iput(&b, d->kind); iput(&b, d->np); iputs(&b, d->pty, 6); iput(&b, d->rty);
        iput(&b, d->nf); iputs(&b, d->fname, d->nf); iputs(&b, d->fty, d->nf);
        iput(&b, d->nv); iputs(&b, d->vname, d->nv); iputs(&b, d->vnf, d->nv);
        for (int v = 0; v < d->nv; v++) { iputs(&b, d->vfname[v], d->vnf[v]); iputs(&b, d->vfty[v], d->vnf[v]); }
        if (d->kind == D_FN) { compile_def(d, 0); iput(&b, d->codelen[0]); bput(&b, d->code[0], d->codelen[0]); code += d->codelen[0]; } else iput(&b, 0); }
    prod_sync(); iput(&b, root); iput(&b, image_needs_cx); snprintf(image_rt_used, sizeof image_rt_used, "%s", rt);
    u64 pl = b.n - p0; bput(&b, &pl, 8); bput(&b, image_magic, 8);
    int fd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0755); if (fd < 0) die("build: cannot write %s", out);
    for (size_t o = 0; o < b.n;) { ssize_t r = write(fd, b.p + o, b.n - o); if (r <= 0) die("build: write %s", out); o += r; } fchmod(fd, 0755); close(fd);
    free(keep); free(st); int size = (int)b.n; free(b.p); (void)code; return size;
}
static int32_t iget(const char **q, const char *e) { int32_t v; if (e - *q < 4) die("image: truncated"); memcpy(&v, *q, 4); *q += 4; return v; }
static int *igets(const char **q, const char *e, int n) { if (n < 0 || n > MAXT) die("image: malformed"); int *a = xmalloc((n + 1) * sizeof(int)); for (int i = 0; i < n; i++) a[i] = iget(q, e); return a; }
static int image_main(int argc, char **argv) { /* -1: no image here */
    char self[4096]; if (os_self_exe(self, sizeof self)) return -1;
    int fd = open(self, O_RDONLY); if (fd < 0) return -1; struct stat st; char tr[16];
    if (fstat(fd, &st) || st.st_size < 16 || pread(fd, tr, 16, st.st_size - 16) != 16 || memcmp(tr + 8, image_magic, 8)) { close(fd); return -1; }
    u64 pl; memcpy(&pl, tr, 8); if (pl > (u64)st.st_size - 16) { close(fd); return -1; }
    char *p = xmalloc(pl); if (pread(fd, p, pl, st.st_size - 16 - pl) != (ssize_t)pl) die("image: read"); close(fd);
    const char *q = p, *e = p + pl; int ns = iget(&q, e); if (ns < 0 || ns > MAXSYM) die("image: malformed");
    if (!sym_ht) { sym_htcap = 4096; while (sym_htcap < 4 * ns) sym_htcap *= 2; } /* sized to the image's names: an 8 MB table costs a page fault per name */
    for (int i = 0; i < ns; i++) { int l = iget(&q, e); if (l < 0 || l > e - q) die("image: malformed"); if (intern(q, l) != i) die("image: symbol ids differ from this runtime's"); q += l; }
    sym_init(); runtime_init(); db_init(); if (nsym != ns) die("image: symbol ids differ from this runtime's");
    int nt = iget(&q, e); if (nt < 4 || nt > MAXT) die("image: malformed"); ntypes = nt; for (int i = 0; i < nt; i++) tkind[i] = iget(&q, e); for (int i = 0; i < nt; i++) telem[i] = iget(&q, e);
    int nd = iget(&q, e);
    for (int k = 0; k < nd; k++) { Def *d = xcalloc(1, sizeof *d); d->sym = iget(&q, e); if (d->sym < 0 || d->sym >= ns) die("image: malformed");
        d->kind = iget(&q, e); d->np = iget(&q, e); for (int i = 0; i < 6; i++) d->pty[i] = iget(&q, e); d->rty = iget(&q, e);
        d->nf = iget(&q, e); d->fname = igets(&q, e, d->nf); d->fty = igets(&q, e, d->nf);
        d->nv = iget(&q, e); d->vname = igets(&q, e, d->nv); d->vnf = igets(&q, e, d->nv);
        if (d->nv) { d->vfname = xmalloc(d->nv * sizeof(int *)); d->vfty = xmalloc(d->nv * sizeof(int *)); for (int v = 0; v < d->nv; v++) { d->vfname[v] = igets(&q, e, d->vnf[v]); d->vfty[v] = igets(&q, e, d->vnf[v]); } }
        int cl = iget(&q, e); if (cl < 0 || cl > e - q) die("image: malformed");
        if (cl) { d->code[0] = install((const u8 *)q, cl); d->codelen[0] = cl; slots[0][d->sym] = (u64)d->code[0]; q += cl; }
        defs[d->sym] = d; }
    int root = iget(&q, e), cx = iget(&q, e);
#ifdef PURE_RT_LITE
    if (cx) die("image: this program uses crypto or HTTPS, but its runtime was built without AWS-LC");
#endif
    (void)cx; Def *d = root >= 0 && root < ns ? defs[root] : NULL; if (!d || d->kind != D_FN) die("image: no entry");
    return cli_main(d, argc - 1, argv + 1); /* p stays: nothing points into it, but the run is short-lived */
}
