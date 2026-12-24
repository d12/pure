/* ------------------------------------------------------------ pure query: questions to a live database (docs/query.md)
 * pure query FILES --db DIR [--at SEQ] [--changes] [--key NAME=FILE]... [EXPR...]
 * Each EXPR is evaluated with d bound to one snapshot of the database (read-only: the store is opened without its
 * write lock, beside a running pure serve), in the program's own production code, and printed by type.  Without EXPR,
 * standard input is a console: one form per line (a form may span lines until its parentheses close); (def ...)
 * adds a helper for the forms after it.  A snapshot is a value, so nothing a query does can change the database,
 * and every query of one run sees the same state.  Each form is first tried in a forked child, so a type error, a
 * trap or an exhausted arena costs that form only.  With --changes a form of type db prints what it changes instead of
 * the value: one line [+KEY VALUE ... -KEY ...], hex, in key order (tools/shadow.py compares writes by it). */
static i64 q_root; static int q_n, q_ok = 1, q_changes;
static Def *q_parse(const char *src, size_t n) { const char *srp = rp, *srend = rend; rp = src; rend = src + n; SX *x = readx(); Def *d = x ? parse_def(x) : 0; rp = srp; rend = srend; return d; }
static int q_head_def(const char *s, size_t n) { size_t i = 0; while (i < n && isspace((u8)s[i])) i++; return n - i > 5 && !strncmp(s + i, "(def ", 5); }
static int q_add_def(const char *s, size_t n, int loud) { /* a helper: checked and compiled like a loaded definition */
    Def *d = q_parse(s, n); if (!d || d->kind != D_FN) { if (loud) fprintf(stderr, "query: not a definition\n"); return 0; }
    if (defs[d->sym]) { if (loud) fprintf(stderr, "query: %s is already defined\n", sym_name[d->sym]); return 0; }
    if (!put_def(d, 1)) { if (loud) fprintf(stderr, "query: %s: %s\n", sym_name[d->sym], err ? err : "rejected"); return 0; }
    compile_def(d, 0); return 1;
}
static Def *q_compile(const char *s, size_t n, int *ty) { /* (def %qN ((d db)) FORM), checked and compiled; 0 says why on stderr */
    Buf b = { 0 }; bprintf(&b, "(def %%q%d ((d db)) ", q_n); bput(&b, s, n); bput(&b, ")", 1);
    Def *d = q_parse(b.p, b.n); if (!d) { fprintf(stderr, "query: cannot read the form\n"); return 0; }
    err = 0; if (!check_calls(d->body)) { fprintf(stderr, "query: %s\n", err ? err : "bad call"); return 0; }
    d->rty = T_INT; d->lty = xcalloc(d->nloc + 1, sizeof(int)); tc_lty = d->lty; tc_sym = d->sym; tc_line = 0; terr = 0; for (int i = 0; i < d->np; i++) tc_lty[i] = d->pty[i]; int t = tc(d->body);
    if (t < 0) { fprintf(stderr, "query: %s\n", terr ? terr : "type error"); return 0; }
    d->rty = t; if (!put_def(d, 1)) { fprintf(stderr, "query: %s\n", err ? err : terr ? terr : "rejected"); return 0; }
    compile_def(d, 0); arena_reset(); db_rlog_reset(); blob_reset(); *ty = t; return d;
}
static void q_hex(char c, i64 b) { putchar(c); for (i64 i = 0; i < *(i64 *)b; i++) printf("%02x", ((u8 *)b)[8 + i]); }
static void q_print(i64 v, int t) {
    if (!q_changes || t != T_DB) { print_val(stdout, v, t); fputc('\n', stdout); return; }
    int n = db_diff(q_root, v); putchar('[');
    for (int i = 0; i < n; i++) { i64 k = db_dk[i], b = db_find(v, k); if (i) putchar(' '); q_hex(b ? '+' : '-', k); if (b) q_hex(' ', b); }
    puts("]");
}
static int q_eval(const char *s, size_t n) { /* in a child: prints the value or why there is none */
    int t; Def *d = q_compile(s, n, &t); if (!d) return 0;
    if (getenv("PURE_EXEC_TRACE")) { /* traced code (never inlined) marks what ran: tools/replay.py reruns a trace only when that changed */
        compile_def(d, 1); volatile u8 *tr = (u8 *)TRACE; int nc = closure(d->sym); for (int i = 0; i < nc; i++) tr[tc_out[i]] = 0;
        i64 v = ((i64(*)(i64))d->code[1])(q_root); int h = 0; for (int i = 0; i < nc; i++) if (tr[tc_out[i]] && tc_out[i] != d->sym) tc_hit[h++] = tc_out[i];
        exec_note(tc_hit, h); q_print(v, t); return 1; }
    i64 v = ((i64(*)(i64))d->code[0])(q_root); q_print(v, t); return 1;
}
static void q_form(const char *s, size_t n) {
    int def = q_head_def(s, n); fflush(stdout); fflush(stderr); pid_t p = fork();
    if (p == 0) { int ok = def ? q_add_def(s, n, 1) : q_eval(s, n); fflush(stdout); fflush(stderr); _exit(ok ? 0 : 1); }
    int st = 0; if (p < 0 || waitpid(p, &st, 0) < 0) die("query: fork failed");
    if (WIFSIGNALED(st)) fprintf(stderr, "query: the form trapped (signal %d): an arena or array limit, or a bug\n", WTERMSIG(st));
    int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0; if (!ok) q_ok = 0;
    if (ok && def) q_add_def(s, n, 0); /* known good: now for every later form */
    q_n++;
}
static int q_depth(const char *s, size_t n) { /* parentheses still open, outside strings and comments */
    int d = 0, str = 0; for (size_t i = 0; i < n; i++) { char c = s[i];
        if (str) { if (c == '\\') i++; else if (c == '"') str = 0; } else if (c == '"') str = 1; else if (c == ';') { while (i < n && s[i] != '\n') i++; } else if (c == '(') d++; else if (c == ')') d--; }
    return d;
}
/* ---- pure query --write EXPR: an audited change.  EXPR is a db (d the current version, e.g. a call of one of the
 * program's own operations); the keys it changes are listed, and only --commit --why TEXT commits them, as one
 * transaction holding also an audit entry (who, why, the expression, how many keys) under the reserved prefix
 * "\0audit\0", so the record of a change cannot be lost without the change.  Locally the store's write lock is
 * taken (a running pure serve holds it: stop it, or use --primary); with --primary the primary's commit lock is held
 * while EXPR runs on a copy caught up to it, as pure migrate does (src/dbnet.c, dn_hold). */
static const char Q_AUD[] = "\0audit\0";
static void q_key(FILE *f, i64 k) { i64 n = *(i64 *)k; const u8 *p = (u8 *)k + 8; fputc('"', f);
    for (i64 i = 0; i < n && i < 96; i++) { if (p[i] >= 32 && p[i] < 127 && p[i] != '"' && p[i] != '\\') fputc(p[i], f); else fprintf(f, "\\x%02x", p[i]); }
    fprintf(f, n > 96 ? "...\"" : "\""); }
static int q_write(const char *dir, const char *expr, int commit, const char *why, int lock_s) {
    if (commit && (!why || !*why)) die("query: --commit needs --why TEXT (it is kept in the audit log)");
    u64 ls = 0; if (dn_paddr) ls = dn_hold(dir, lock_s, "query"); else { char p[4200]; snprintf(p, sizeof p, "%s/data", dir); int fd = open(p, O_RDONLY); /* a running server holds the write lock: say what to do instead of waiting */
        if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB)) die("query: %s is in use (a running pure serve or pure db serve holds it): stop it, or write through the primary with --primary HOST:PORT", dir);
        if (fd >= 0) close(fd); dbstore_open(dir, 0, 1, 0, 1); dbs_lock(); }
    DbSnap v = dbs_cur(); int t; Def *d = q_compile(expr, strlen(expr), &t); int ok = d && t == T_DB;
    if (d && t != T_DB) fprintf(stderr, "query: --write needs an expression of type db (the database after the change)\n");
    if (!ok) { if (dn_paddr) dn_unlock(); else dbs_unlock(); return 1; }
    i64 nd = ((i64(*)(i64))d->code[0])(v.root); u64 mark = arena_ctl[0]; int n = db_diff(v.root, nd); arena_ctl[0] = mark;
    for (int i = 0; i < n; i++) { i64 k = db_dk[i], a = db_find(v.root, k), b = db_find(nd, k);
        fputs(!a ? "+ " : !b ? "- " : "~ ", stdout); q_key(stdout, k);
        if (a && b) printf(" %lld -> %lld bytes\n", (long long)*(i64 *)a, (long long)*(i64 *)b); else printf(" %lld bytes\n", (long long)*(i64 *)(a ? a : b)); }
    if (!n) { fprintf(stderr, "query: no key changes; nothing to commit\n"); if (dn_paddr) dn_unlock(); else dbs_unlock(); return 0; }
    if (!commit) { fprintf(stderr, "query: %d key%s would change at seq %llu; nothing was committed (add --commit --why TEXT)\n", n, n == 1 ? "" : "s", (unsigned long long)v.seq);
        if (dn_paddr) dn_unlock(); else dbs_unlock(); return 0; }
    { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); u64 us = (u64)ts.tv_sec * 1000000 + ts.tv_nsec / 1000; u8 kb[16]; memcpy(kb, Q_AUD, 7);
      for (int i = 0; i < 8; i++) kb[7 + i] = (u8)(us >> (56 - 8 * i)); const char *by = getenv("PURE_AUDIT_BY"); if (!by || !*by) by = getenv("USER"); if (!by) by = "unknown";
      Buf a = { 0 }; bprintf(&a, "at=%llu\nby=%s\nwhy=%s\nbase=%llu\nkeys=%d\nexpr=%s\n", (unsigned long long)us, by, why, (unsigned long long)v.seq, n, expr);
      nd = db_put(nd, bytes_new(kb, 15), bytes_new((u8 *)a.p, a.n)); free(a.p); }
    u64 c; if (dn_paddr) c = dn_put(ls, v.root, nd, lock_s, "query", 0); else { c = dbs_commit(v.root, nd); if (c == DBS_FULL) die("query: disk full: nothing committed"); if (c) dbs_sync(c); dbs_unlock(); }
    fprintf(stderr, "query: committed as %llu (%d key%s and the audit entry)\n", (unsigned long long)c, n, n == 1 ? "" : "s"); return 0;
}
static int q_audit(void) { /* the audit log, oldest first */
    i64 lo = bytes_new((const u8 *)Q_AUD, 7); i64 r = db_rank(q_root, lo), m = db_count(q_root);
    for (i64 i = r; i < m; i++) { i64 k = db_nth(q_root, i, 0); if (!k || *(i64 *)k < 7 || memcmp((u8 *)k + 8, Q_AUD, 7)) break;
        i64 v = db_find(q_root, k); if (v) { fwrite((u8 *)v + 8, 1, *(i64 *)v, stdout); fputc('\n', stdout); } }
    return 0;
}
static int query_main(int argc, char **argv) {
    const char *dir = 0, *wexpr = 0, *why = 0; u64 at = 0; int first = -1, commit = 0, audit = 0, lock_s = 10;
    for (int i = 3; i < argc; i++) { if (!strcmp(argv[i], "--db") && i + 1 < argc) dir = argv[++i]; else if (!strcmp(argv[i], "--at") && i + 1 < argc) at = strtoull(argv[++i], 0, 10);
        else if (!strcmp(argv[i], "--key") && i + 1 < argc) mac_add_key(argv[++i]); else if (!strcmp(argv[i], "--write") && i + 1 < argc) wexpr = argv[++i];
        else if (!strcmp(argv[i], "--commit")) commit = 1; else if (!strcmp(argv[i], "--why") && i + 1 < argc) why = argv[++i]; else if (!strcmp(argv[i], "--audit")) audit = 1; else if (!strcmp(argv[i], "--changes")) q_changes = 1;
        else if (!strcmp(argv[i], "--primary") && i + 1 < argc) dn_paddr = argv[++i]; else if (!strcmp(argv[i], "--db-key") && i + 1 < argc) dn_load_key(argv[++i]);
        else if (!strcmp(argv[i], "--db-ca") && i + 1 < argc) dn_tls_ca(argv[++i]); else if (!strcmp(argv[i], "--lock-s") && i + 1 < argc) { lock_s = atoi(argv[++i]); if (lock_s < 1) lock_s = 1; }
        else if (!strncmp(argv[i], "--", 2)) usage(); else { first = i; break; } }
    if (!dir) die("usage: pure query FILES --db DIR [--at SEQ] [--changes] [--key NAME=FILE]... [EXPR...] | --write EXPR [--commit --why TEXT] [--primary HOST:PORT] | --audit");
    if ((commit || why) && !wexpr) die("query: --commit and --why go with --write EXPR");
    if (dn_paddr && !wexpr) die("query: --primary is for --write (reads use a replica's or server's own directory)");
    mac_serving = 1; double tc0; compile_all(0, &tc0);
    if (getenv("PURE_EXEC_TRACE")) compile_all(1, 0); /* once, before the forms' children fork (tools/replay.py --one-process sends thousands) */
    if (wexpr) { if (first >= 0 || at || audit) die("query: --write takes one expression and no --at or --audit"); return q_write(dir, wexpr, commit, why, lock_s); }
    q_root = dbstore_open(dir, 0, 0, at, 1);
    fprintf(stderr, "query: %s at seq %llu\n", dir, (unsigned long long)dbs->seq);
    if (audit) return q_audit();
    if (first >= 0) { for (int i = first; i < argc; i++) q_form(argv[i], strlen(argv[i])); return !q_ok; }
    Buf f = { 0 }; char *line = 0; size_t cap = 0; ssize_t k;
    while ((k = getline(&line, &cap, stdin)) >= 0) { bput(&f, line, k); if (q_depth(f.p, f.n) > 0) continue;
        size_t i = 0; while (i < f.n && isspace((u8)f.p[i])) i++; if (i < f.n && f.p[i] != ';') q_form(f.p, f.n); f.n = 0; }
    if (f.n && q_depth(f.p, f.n) > 0) { fprintf(stderr, "query: the input ends inside a form\n"); q_ok = 0; }
    free(line); free(f.p); return !q_ok;
}
