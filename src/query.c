/* ------------------------------------------------------------ pure query: questions to a live database (docs/query.md)
 * pure query FILES --db DIR [--at SEQ] [--key NAME=FILE]... [EXPR...]
 * Each EXPR is evaluated with d bound to one snapshot of the database (read-only: the store is opened without its
 * write lock, beside a running pure serve), in the program's own production code, and printed by type.  Without EXPR,
 * standard input is a console: one form per line (a form may span lines until its parentheses close); (def ...)
 * adds a helper for the forms after it.  A snapshot is a value, so nothing a query does can change the database,
 * and every query of one run sees the same state.  Each form is first tried in a forked child, so a type error, a
 * trap or an exhausted arena costs that form only. */
static i64 q_root; static int q_n, q_ok = 1;
static Def *q_parse(const char *src, size_t n) { const char *srp = rp, *srend = rend; rp = src; rend = src + n; SX *x = readx(); Def *d = x ? parse_def(x) : 0; rp = srp; rend = srend; return d; }
static int q_head_def(const char *s, size_t n) { size_t i = 0; while (i < n && isspace((u8)s[i])) i++; return n - i > 5 && !strncmp(s + i, "(def ", 5); }
static int q_add_def(const char *s, size_t n, int loud) { /* a helper: checked and compiled like a loaded definition */
    Def *d = q_parse(s, n); if (!d || d->kind != D_FN) { if (loud) fprintf(stderr, "query: not a definition\n"); return 0; }
    if (defs[d->sym]) { if (loud) fprintf(stderr, "query: %s is already defined\n", sym_name[d->sym]); return 0; }
    if (!put_def(d, 1)) { if (loud) fprintf(stderr, "query: %s: %s\n", sym_name[d->sym], err ? err : "rejected"); return 0; }
    compile_def(d, 0); return 1;
}
static int q_eval(const char *s, size_t n) { /* in a child: prints the value or why there is none */
    Buf b = { 0 }; bprintf(&b, "(def %%q%d ((d db)) ", q_n); bput(&b, s, n); bput(&b, ")", 1);
    Def *d = q_parse(b.p, b.n); if (!d) { fprintf(stderr, "query: cannot read the form\n"); return 0; }
    err = 0; if (!check_calls(d->body)) { fprintf(stderr, "query: %s\n", err ? err : "bad call"); return 0; }
    d->rty = T_INT; d->lty = xcalloc(d->nloc + 1, sizeof(int)); tc_lty = d->lty; tc_sym = d->sym; tc_line = 0; terr = 0; for (int i = 0; i < d->np; i++) tc_lty[i] = d->pty[i]; int t = tc(d->body);
    if (t < 0) { fprintf(stderr, "query: %s\n", terr ? terr : "type error"); return 0; }
    d->rty = t; if (!put_def(d, 1)) { fprintf(stderr, "query: %s\n", err ? err : terr ? terr : "rejected"); return 0; }
    compile_def(d, 0); arena_reset(); db_rlog_reset(); blob_reset();
    i64 v = ((i64(*)(i64))d->code[0])(q_root); print_val(stdout, v, t); fputc('\n', stdout); return 1;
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
static int query_main(int argc, char **argv) {
    const char *dir = 0; u64 at = 0; int first = -1;
    for (int i = 3; i < argc; i++) { if (!strcmp(argv[i], "--db") && i + 1 < argc) dir = argv[++i]; else if (!strcmp(argv[i], "--at") && i + 1 < argc) at = strtoull(argv[++i], 0, 10);
        else if (!strcmp(argv[i], "--key") && i + 1 < argc) mac_add_key(argv[++i]); else if (!strncmp(argv[i], "--", 2)) usage(); else { first = i; break; } }
    if (!dir) die("usage: pure query FILES --db DIR [--at SEQ] [--key NAME=FILE]... [EXPR...]");
    mac_serving = 1; double tc0; compile_all(0, &tc0); q_root = dbstore_open(dir, 0, 0, at, 1);
    fprintf(stderr, "query: %s at seq %llu\n", dir, (unsigned long long)dbs->seq);
    if (first >= 0) { for (int i = first; i < argc; i++) q_form(argv[i], strlen(argv[i])); return !q_ok; }
    Buf f = { 0 }; char *line = 0; size_t cap = 0; ssize_t k;
    while ((k = getline(&line, &cap, stdin)) >= 0) { bput(&f, line, k); if (q_depth(f.p, f.n) > 0) continue;
        size_t i = 0; while (i < f.n && isspace((u8)f.p[i])) i++; if (i < f.n && f.p[i] != ';') q_form(f.p, f.n); f.n = 0; }
    if (f.n && q_depth(f.p, f.n) > 0) { fprintf(stderr, "query: the input ends inside a form\n"); q_ok = 0; }
    free(line); free(f.p); return !q_ok;
}
