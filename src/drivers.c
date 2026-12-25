/* Command-line drivers. */
static void usage(void) { die("usage: pure fmt [--check] FILES | pure lsp | pure dap | pure debug FILES (EXPR | --test NAME | --replay FILE) [--depth N] | pure run FILES FN [ARGS...] | pure test FILES [--reads] | pure prove FILES | pure disasm FILES FN | pure map FILES [NAME | PREFIX. ...] | pure build FILES FN -o OUT [--target linux|macos] | pure wasm FILES -o OUT.wasm [--step ENTRY] [FN...] [--watch] | pure wasm-check FILES | pure session FILES EDITS [--no-check] [--no-prove | --prove-always] [--serial-proofs] | pure watch FILES [--no-prove] | pure version FILES | pure merkle FILES | pure shallow FILES | pure migrate FILES --db DIR [--check] [--key NAME=FILE]... [--primary HOST:PORT [--db-key FILE] [--db-ca FILE] [--lock-s N]] | pure load FILES --db DIR --rows FN=PATH... [--key NAME=FILE]... [--batch N] [--no-valid] | pure sql FILES --db DIR SQL | pure query FILES --db DIR [--at SEQ] [--key NAME=FILE]... [EXPR...] [--write EXPR [--commit --why TEXT] [--primary HOST:PORT] | --audit] | pure changes FILES --db DIR [--since SEQ --with FN] [--key NAME=FILE]... | pure calls FILES [--db DIR] [--config FILE]... [--files NAME=DIR]... [--key NAME=FILE]... FN < FRAMES | pure serve FILES ENTRY [--reload [--reload-ms N] [--reload-wait-ms N] | --swap] [--port N] [--cache-mb N] [--frame FN] [--trap FN] [--push FN] [--health-port N] [--log FILE] [--log-rate N] [--log-format FN] [--limit NAME=N/MS]... [--workers N] [--key NAME=FILE]... [--files NAME=DIR]... [--endpoint NAME=https://HOST[:PORT] | NAME=HOST:PORT | NAME=public]... [--allow-net CIDR]... [--sign NAME=aws4:REGION:SERVICE | NAME=bearer:ENVVAR | NAME=header:HEADER:ENVVAR | NAME=form:FIELD:ENVVAR | NAME=oauth2:TOKEN_URL | NAME=gcp-sa:FILE[:SCOPE]]... [--ca FILE] [--max-steps N] [--violations FILE] [--db DIR] [--config FILE]... [--tick FN [--tick-ms N] [--jobs N] [--tick-workers N]] [--blobs DIR] [--blob-ttl SECONDS] [--max-spool BYTES] [--drain-ms N] [--max-conns N] [--idle-ms N] [--read-ms N] [--metrics FILE] [--pid-file FILE] [--takeover] (docs/deploy.md) | pure backup (export|verify|restore|list) ... | pure db serve --db DIR [--port P] [--bind ADDR] [--key FILE] [--tls-cert FILE --tls-key FILE] | pure db replica --db DIR --follow HOST:PORT [--port P] [--key FILE] [--tls-ca FILE] (pure serve ... --db DIR --primary HOST:PORT [--follow HOST:PORT] [--db-key FILE] [--db-ca FILE] [--stale-reads]: docs/db-server.md)\nFILES: one or more .pure files, loaded into one store (each name defined once across them)\n(code cache: $PURE_CACHE, default .pure-cache; PURE_CACHE=off disables)"); }
/* Why a test failed: its body is read again and walked down the path that made it 0: the first false operand of an
 * and, the branch an if took, the body of a let (kept as a prefix, so every subexpression evaluated is closed).  At the
 * first expression that is none of those, it and each operand that is not a literal are evaluated, each as a
 * zero-parameter definition of the type the checker infers, and printed.  Runs only after a failure, outside the
 * test (whose trace and recorded result are unchanged), so it costs nothing on a passing run. */
typedef struct WN { char *t; int n, nk, head; struct WN **k; const char *o; } WN; /* o: where it was read (src/debug.c maps it to a line) */
static WN *why_tree(SX *x) { WN *w = xcalloc(1, sizeof *w); w->t = strndup(x->src, x->srclen); w->n = x->srclen; w->head = -1; w->o = x->src;
    if (x->k == 2) { w->nk = x->n; w->k = xcalloc(x->n + 1, sizeof(WN *)); for (int i = 0; i < x->n; i++) w->k[i] = why_tree(x->kid[i]); if (x->n && x->kid[0]->k == 1) w->head = x->kid[0]->sym; }
    return w; }
static Buf why_pre; static int why_close, why_n; static const char *why_ind = "";
static int why_eval(WN *e, i64 *out, int *ty) { /* 0 if it cannot be evaluated alone */
    Buf b = { 0 }; bprintf(&b, "(def %%why ()  "); bput(&b, why_pre.p, why_pre.n); bput(&b, e->t, e->n); for (int i = 0; i < why_close; i++) bput(&b, ")", 1); bput(&b, ")", 1);
    const char *srp = rp, *srend = rend; rp = b.p; rend = b.p + b.n; SX *x = readx(); Def *d = parse_def(x); rp = srp; rend = srend;
    d->rty = T_INT; d->lty = xcalloc(d->nloc + 1, sizeof(int)); tc_lty = d->lty; tc_sym = d->sym; tc_line = 0; int t = tc(d->body);
    if (t < 0) return 0; d->rty = t; if (!put_def(d, 1)) return 0; compile_def(d, 1); /* traced: what pure test compiled for every callee */
    arena_reset(); db_rlog_reset(); dbw_reset(); blob_reset(); *out = ((i64(*)(void))d->code[1])(); *ty = t; why_n++; return 1;
}
static void why_show(const char *lead, WN *e, i64 v, int ty) {
    char *m = 0; size_t mn = 0; FILE *f = open_memstream(&m, &mn); print_val(f, v, ty); fclose(f);
    printf("%s%s%.*s%s = %.*s%s\n", why_ind, lead, e->n > 120 ? 117 : e->n, e->t, e->n > 120 ? "..." : "", mn > 300 ? 297 : (int)mn, m, mn > 300 ? "..." : ""); free(m);
}
static void why_walk(WN *e) {
    i64 v; int ty; const char *h = e->head >= 0 ? sym_name[e->head] : "";
    if (!strcmp(h, "and") && e->nk >= 3) { for (int i = 1; i < e->nk - 1; i++) if (why_eval(e->k[i], &v, &ty) && v == 0) { why_walk(e->k[i]); return; } why_walk(e->k[e->nk - 1]); return; }
    if (!strcmp(h, "if") && e->nk >= 4 && e->nk % 2 == 0) { /* (if c1 e1 c2 e2 ... else): the arm taken */
        for (int i = 1; i + 2 < e->nk; i += 2) { if (!why_eval(e->k[i], &v, &ty)) break; if (v) { why_walk(e->k[i + 1]); return; } if (i + 4 > e->nk) { why_walk(e->k[e->nk - 1]); return; } } }
    if (!strcmp(h, "let") && e->nk == 4 && e->k[1]->head < 0 && !e->k[1]->nk) { size_t n0 = why_pre.n; bprintf(&why_pre, "(let %.*s %.*s ", e->k[1]->n, e->k[1]->t, e->k[2]->n, e->k[2]->t); why_close++;
        why_walk(e->k[3]); why_pre.n = n0; why_close--; return; }
    if (why_eval(e, &v, &ty)) why_show("  false: ", e, v, ty); else printf("%s  false: %.*s\n", why_ind, e->n > 120 ? 120 : e->n, e->t);
    for (int i = e->head >= 0 ? 1 : 0; i < e->nk; i++) { WN *a = e->k[i]; if (!a->nk && (a->t[0] == '"' || a->t[0] == '-' || (a->t[0] >= '0' && a->t[0] <= '9'))) continue;
        if (why_eval(a, &v, &ty)) why_show("    ", a, v, ty); }
}
static void test_why(int sym) {
    if (!test_src || !test_src[sym] || getenv("PURE_WHY")) return; /* PURE_WHY=off (any value): only FAIL lines */
    const char *t = test_src[sym], *srp = rp, *srend = rend; rp = t; rend = t + strlen(t); WN *w = why_tree(readx()); rp = srp; rend = srend;
    why_pre.n = 0; why_close = 0; why_walk(w);
}
/* pure watch: the explanation adds definitions, so it runs in a child and the watched store stays as it was */
static void test_why_fork(int sym) { fflush(stdout); pid_t p = fork(); if (p == 0) { why_ind = "  "; test_why(sym); fflush(stdout); _exit(0); } if (p > 0) waitpid(p, NULL, 0); }
/* PURE_TRACE=FILE (tools/verify.py, docs/agent-loop.md): what this run's output can depend on, for selecting browser checks.
 * One block, appended in one write beside the lines tools/deptrace.c logs: P and the files loaded, then D NAME MERKLE for
 * each definition used, then E.  A Merkle hash covers the definition and everything it calls, so a block still matches
 * after an edit that touched only tests, claims, comments or definitions this run never used. */
static void trace_note(int *syms, int n, char **extra, int nextra) {
    const char *p = getenv("PURE_TRACE"); if (!p || !*p) return;
    Buf b = { 0 }; bprintf(&b, "P");
    for (int i = 0; i < ld_n + nextra; i++) { const char *f = i < ld_n ? ld_paths[i] : extra[i - ld_n]; char r[PATH_MAX]; bprintf(&b, " %s", realpath(f, r) ? r : f); }
    bprintf(&b, "\n");
    for (int i = 0; i < n; i++) { Def *d = defs[syms[i]]; if (!d) continue; merkle(d); bprintf(&b, "D %s %016llx%016llx\n", sym_name[d->sym], (unsigned long long)d->mk.a, (unsigned long long)d->mk.b); }
    bprintf(&b, "E\n"); int fd = open(p, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (fd >= 0) { if (write(fd, b.p, b.n) != (ssize_t)b.n) {} close(fd); } free(b.p);
}
static void trace_all(const char *cmd) { /* a run's definitions: serve, run and build execute no test or claim */
    if (!getenv("PURE_TRACE") || !strcmp(cmd, "wasm") || !strcmp(cmd, "merkle")) return;
    int code = !strcmp(cmd, "serve") || !strcmp(cmd, "run") || !strcmp(cmd, "build"), *s = xmalloc((nall + 1) * sizeof(int)), n = 0;
    for (int i = 0; i < nall; i++) { Def *d = defs[all_syms[i]]; if (d && !(code && (d->kind == D_TEST || d->kind == D_PROVE))) s[n++] = all_syms[i]; }
    trace_note(s, n, 0, 0); free(s);
}
static int is_pure(const char *s) { size_t n = strlen(s); return n > 5 && !strcmp(s + n - 5, ".pure"); }
/* ---- claims the solver leaves open (unknown, bounded, outside the fragment) are run on random inputs, on the claim's
 * own compiled code: a sample where it is false is a real counterexample (no encoding stands between it and the
 * machine), and samples that hold are evidence, reported as such, never as a proof.  Inputs lean to the edges: 0, +-1,
 * MIN, MAX, powers of two, short and empty blocks, bytes from a small alphabet (so equal strings and prefixes occur).
 * Deterministic: the generator is seeded by the claim's name. */
static u64 smp_s;
static u64 smp_r(void) { smp_s ^= smp_s << 13; smp_s ^= smp_s >> 7; smp_s ^= smp_s << 17; return smp_s; }
static i64 smp_int(int t) {
    u64 k = smp_r() % 16, r = smp_r();
    if (t == T_F64) { static const double fv[] = { 0.0, -0.0, 1.0, -1.0, 0.5, 2.0, 1e300, -1e-300, 3.141592653589793, 1e16 }; double x = k < 10 ? fv[k] : (double)(i64)(r % 2001) - 1000.0 + (k & 1) * 0.25; i64 b; memcpy(&b, &x, 8); return b; }
    switch (k) { case 0: return 0; case 1: return 1; case 2: return -1; case 3: return INT64_MIN; case 4: return INT64_MAX; case 5: return (i64)1 << (r % 63);
    case 6: return ((i64)1 << (r % 63)) - 1; case 7: return (i64)r; default: return (i64)(r % 17) - 8; }
}
static i64 smp_blk(i64 n) { u64 *c = arena_ctl; i64 p = c[0]; c[0] += 8 + 8 * n; if (c[0] > c[1]) die("arena exhausted"); *(i64 *)p = n; return p; }
static int smp_len(int big) { u64 k = smp_r() % 10; return k < 2 ? 0 : k < 7 ? 1 + smp_r() % 4 : k < 9 ? smp_r() % 9 : smp_r() % (big ? 40 : 12); }
static int smp_val(int t, int depth, i64 *out) {
    if (depth > 6) return 0;
    if (tkind[t] == 0) { *out = smp_int(t); return 1; }
    if (t == T_BYTES) { static const u8 al[] = "aab\0\xff\n\" A0"; int n = smp_len(1); u64 *c = arena_ctl; i64 p = c[0]; c[0] += (n + 15) & ~7; if (c[0] > c[1]) die("arena exhausted"); *(i64 *)p = n;
        int wide = smp_r() % 4 == 0; for (int j = 0; j < n; j++) ((u8 *)p)[8 + j] = wide ? (u8)smp_r() : al[smp_r() % 10]; *out = p; return 1; }
    if (tkind[t] == 4) { i64 d = db_empty(); int n = smp_r() % 5; for (int j = 0; j < n; j++) { i64 k, v; if (!smp_val(T_BYTES, depth + 1, &k) || !smp_val(T_BYTES, depth + 1, &v)) return 0; d = db_put(d, k, v); } *out = d; return 1; }
    if (tkind[t] == 3) { Def *r = defs[telem[t]];
        if (r->nv) { int v = smp_r() % r->nv; i64 p = smp_blk(1 + r->vnf[v]); ((i64 *)p)[1] = v; for (int i = 0; i < r->vnf[v]; i++) { i64 x; if (!smp_val(r->vfty[v][i], depth + 1, &x)) return 0; ((i64 *)p)[2 + i] = x; } *out = p; return 1; }
        i64 p = smp_blk(r->nf); for (int i = 0; i < r->nf; i++) { i64 x; if (!smp_val(r->fty[i], depth + 1, &x)) return 0; ((i64 *)p)[1 + i] = x; } *out = p; return 1; }
    if (tkind[t] == 1 || tkind[t] == 2) { int n = depth > 2 ? smp_r() % 3 : smp_len(0); i64 p = smp_blk(n); for (int j = 0; j < n; j++) { i64 x; if (!smp_val(telem[t], depth + 1, &x)) return 0; ((i64 *)p)[1 + j] = x; } *out = p; return 1; }
    return 0;
}
/* -> 1 a counterexample (printed into cex), 0 every sample held, -1 the parameters cannot be generated, -2 a sample ran
 * past the deadline (a loop bound the inputs made huge); *ran: samples run */
static int sample_claim(Def *p, int n, int secs, char *cex, int cexcap, int *ran) {
    *ran = 0; if (n <= 0) return -1;
    if (!compiled_for_cex) { compiled_for_cex = 1; for (int i = 0; i < nall; i++) { Def *d = defs[all_syms[i]]; if (d->kind == D_FN) compile_def(d, 0); } }
    prod_sync(); code_for(p, 0);
    int pn[6] = { 0 }; if (p->src) { const char *srp = rp, *srend = rend; rp = p->src; rend = p->src + strlen(p->src); SX *x = readx(); rp = srp; rend = srend; /* parameter names, for the report */
        if (x && x->k == 2 && x->n > 2 && x->kid[2]->k == 2) for (int i = 0; i < x->kid[2]->n && i < 6; i++) { SX *q = x->kid[2]->kid[i]; pn[i] = q->k == 1 ? q->sym : q->k == 2 && q->n && q->kid[0]->k == 1 ? q->kid[0]->sym : 0; } }
    int fd[2]; if (pipe(fd)) return -1; fflush(stdout); fflush(stderr); pid_t pid = fork(); if (pid < 0) return -1;
    if (!pid) { close(fd[0]); alarm(secs); u64 h = 1469598103934665603ULL; for (const char *q = sym_name[p->sym]; *q; q++) h = (h ^ (u8)*q) * 1099511628211ULL; smp_s = h | 1;
        for (int k = 0; k < n; k++) { arena_reset(); i64 a[6] = { 0 }; for (int i = 0; i < p->np; i++) if (!smp_val(p->pty[i], 0, &a[i])) _exit(12);
            if (write(fd[1], "+", 1) < 0) _exit(13);
            if (call_fn(p, a, 0) == 0) { char *m = 0; size_t mn = 0; FILE *f = open_memstream(&m, &mn);
                for (int i = 0; i < p->np; i++) { if (pn[i]) fprintf(f, "%s%s=", i ? " " : "", sym_name[pn[i]]); else fprintf(f, "%sp%d=", i ? " " : "", i); print_val(f, a[i], p->pty[i]); } fclose(f);
                if (write(fd[1], "!", 1) < 0 || write(fd[1], m, mn) < 0) _exit(13); _exit(10); } }
        _exit(11); }
    close(fd[1]); Buf b = { 0 }; char tmp[4096]; ssize_t k; while ((k = read(fd[0], tmp, sizeof tmp)) > 0) bput(&b, tmp, k); close(fd[0]);
    int st; waitpid(pid, &st, 0); size_t i = 0; while (i < b.n && b.p[i] == '+') i++; *ran = (int)i;
    int r = WIFEXITED(st) && WEXITSTATUS(st) == 10 ? 1 : WIFEXITED(st) && WEXITSTATUS(st) == 11 ? 0 : WIFEXITED(st) && WEXITSTATUS(st) == 12 ? -1 : -2;
    if (r == 1) { size_t m = b.n - i - 1; if (m >= (size_t)cexcap) m = cexcap - 1; memcpy(cex, b.p + i + 1, m); cex[m] = 0; }
    free(b.p); return r;
}
/* "; load: FILES" on a file's first line: those files load before it, transitively, each once (by real path), so
 * `pure test examples/app/feed.pure` needs no hand-built file list.  A path is tried from the working directory,
 * then from each parent of the naming file's directory (the repository root, wherever the command runs). */
static char **ll_out, **ll_seen; static int ll_n, ll_ns;
/* last, the toolchain root (two levels above this executable, build/pure): a program outside the repository names
 * `lib/text.pure` the same way, with no copies and no absolute paths */
static int ll_root(char *out, size_t n) {
    char e[4096], r[PATH_MAX]; if (os_self_exe(e, sizeof e) || !realpath(e, r)) return 0;
    for (int up = 0; up < 2; up++) { char *q = strrchr(r, '/'); if (!q || q == r) return 0; *q = 0; }
    snprintf(out, n, "%s", r); return 1;
}
static char *ll_find(const char *name, const char *from) {
    if (name[0] == '/' || access(name, R_OK) == 0) return strdup(name);
    char dir[PATH_MAX], c[8192]; if (!realpath(from, dir)) snprintf(dir, sizeof dir, "%s", from); char *sl = strrchr(dir, '/');
    if (sl) { *sl = 0;
        for (;;) { snprintf(c, sizeof c, "%s/%s", dir, name); if (access(c, R_OK) == 0) return strdup(c);
            char *q = strrchr(dir, '/'); if (!q || q == dir) break; *q = 0; } }
    if (ll_root(dir, sizeof dir)) { snprintf(c, sizeof c, "%s/%s", dir, name); if (access(c, R_OK) == 0) return strdup(c); }
    return 0;
}
static void ll_add(const char *path, int depth) {
    char rp[PATH_MAX]; if (!realpath(path, rp)) die("cannot read %s", path);
    for (int i = 0; i < ll_ns; i++) if (!strcmp(ll_seen[i], rp)) return;
    ll_seen = realloc(ll_seen, (ll_ns + 1) * sizeof *ll_seen); ll_seen[ll_ns++] = strdup(rp);
    FILE *f = fopen(path, "r"); char line[8192] = ""; if (f) { if (!fgets(line, sizeof line, f)) line[0] = 0; fclose(f); }
    if (depth < 64 && !strncmp(line, "; load: ", 8)) { char *w[256]; int nw = 0;
        for (char *t = strtok(line + 8, " \t\r\n"); t && nw < 256; t = strtok(0, " \t\r\n")) w[nw++] = t;
        for (int i = 0; i < nw; i++) { char *q = ll_find(w[i], path);
            if (!q) die("%s: ; load: %s not found (tried the working directory, each parent of the file's, and the toolchain root)", path, w[i]);
            ll_add(q, depth + 1); free(q); } }
    ll_out = realloc(ll_out, (ll_n + 1) * sizeof *ll_out); ll_out[ll_n++] = strdup(path);
}
static char **load_lines(char **files, int *nf) { /* PURE_LOAD_LINES=0: the files exactly as given */
    const char *e = getenv("PURE_LOAD_LINES"); if (e && *e == '0') return files;
    for (int i = 0; i < *nf; i++) ll_add(files[i], 0); *nf = ll_n; return ll_out;
}
int main(int argc, char **argv) {
#ifdef PURE_RT
    { int r = image_main(argc, argv); if (r >= 0) return r; fprintf(stderr, "pure-rt: the runtime for programs built by pure build; it holds no program\n"); return 2; }
#endif
    { int r = image_main(argc, argv); if (r >= 0) return r; }
    { int r = bundle_main(argc, argv); if (r >= 0) return r; } /* a program built by pure build (src/cli.c) */
    if (argc >= 2 && !strcmp(argv[1], "fmt")) return fmt_main(argc, argv); /* src/fmt.c: no program is loaded */
    if (argc >= 2 && !strcmp(argv[1], "lsp")) return lsp_main();
    if (argc >= 2 && !strcmp(argv[1], "dap")) return dap_main(); /* src/dap.c: the launch request names the files */ /* src/lsp.c: each check loads the files in a child */
    if (argc < 3) usage();
    die_hint = fmt_die_hint; db_wl_why = getenv("PURE_RERUNS") != 0; dbg_rec = getenv("PURE_RECORD"); if (dbg_rec && !*dbg_rec) dbg_rec = 0; if (dbg_rec) mkdir(dbg_rec, 0755);
    if (!strcmp(argv[1], "serve")) arena_size = 1UL << 37; /* address space only: 512 MB for each of host.c's 256 flow slices */
    pack_open(); sym_init(); runtime_init(); db_init();
    dn_argv = xmalloc((argc + 1) * sizeof *argv); memcpy(dn_argv, argv, argc * sizeof *argv); dn_argv[argc] = 0; /* a copy that falls behind restarts itself (src/dbnet.c) */
    if (!strcmp(argv[1], "db")) return dbnet_main(argc, argv); /* no program: the database as a server */
    if (!strcmp(argv[1], "backup")) return backup_main(argc, argv); /* no program: backups of database files (src/backup.c) */
    /* argv[2..] that end in .pure are the files; the remaining arguments shift down so argv[2] is the first of them */
    int nf = 0; while (2 + nf < argc && is_pure(argv[2 + nf])) nf++;
    if (!nf) usage();
    char **files = xmalloc(nf * sizeof(char *)); memcpy(files, argv + 2, nf * sizeof(char *));
    for (int i = 2 + nf; i < argc; i++) argv[i - nf + 1] = argv[i]; argc -= nf - 1;
    char **named = files; int nnamed = nf; files = load_lines(files, &nf);
    if (!strcmp(argv[1], "session")) { if (argc < 4) usage(); int check = 1, proofs = 1, serial = 0;
        for (int i = 4; i < argc; i++) { if (!strcmp(argv[i], "--no-check")) check = 0; else if (!strcmp(argv[i], "--serial-proofs")) serial = 1; else if (!strcmp(argv[i], "--no-prove")) proofs = 0; else if (!strcmp(argv[i], "--prove-always")) proofs = 2; else usage(); }
        return session(files, nf, argv[3], check, proofs, serial); }
    if (!strcmp(argv[1], "version")) { /* the app version pure serve reports: a hash of the files' contents (src/reload.c) */
        H *fh = xmalloc(nf * sizeof(H)); for (int i = 0; i < nf; i++) { size_t n; char *s = read_file(files[i], &n); fh[i] = hbytes(s, n); free(s); }
        char hx[33]; hex_h(files_version(fh, nf), hx); printf("%s\n", hx); return 0; }
    if (!strcmp(argv[1], "wasm")) for (int i = 3; i < argc; i++) if (!strcmp(argv[i], "--watch")) { wasm_watch(files, nf, argc > 4 ? argv[4] : "out.wasm"); break; } /* src/wasm.c: returns in each build's child */
    double t0 = now(); load_files(files, nf); double tload = now() - t0; trace_all(argv[1]);
    if (!strcmp(argv[1], "merkle")) { for (int i = 0; i < nall; i++) { Def *d = defs[all_syms[i]]; if (!d) continue; merkle(d); /* tools/verify.py compares these with a trace */
            printf("%s %016llx%016llx\n", sym_name[d->sym], (unsigned long long)d->mk.a, (unsigned long long)d->mk.b); } return 0; }
    if (!strcmp(argv[1], "shallow")) { /* tools/replay.py: HASH KIND NAME (f function, t test or claim, r record or contract) for every definition, generated ones too, against the lines pure calls answers with */
        for (int s = 0; s < nsym; s++) { Def *d = defs[s]; if (!d) continue;
            printf("%016llx%016llx %c %s\n", (unsigned long long)d->sh.a, (unsigned long long)d->sh.b, d->kind == D_FN ? 'f' : d->kind == D_TEST || d->kind == D_PROVE ? 't' : 'r', sym_name[s]); } return 0; }
    if (!strcmp(argv[1], "map")) return map_main(argc, argv, named, nnamed); /* src/map.c */
    if (!strcmp(argv[1], "watch")) { int proofs = 1; for (int i = 3; i < argc; i++) { if (!strcmp(argv[i], "--no-prove")) proofs = 0; else usage(); } return watch_main(proofs); } /* src/watch.c */
    if (!strcmp(argv[1], "wasm")) return wasm_main(argc, argv); /* src/wasm.c */
    if (!strcmp(argv[1], "wasm-check")) return wasm_check();
    if (!strcmp(argv[1], "debug")) { dbg_rec = 0; return dbg_main(argc, argv); } /* src/debug.c */
    if (!strcmp(argv[1], "run")) {
        if (argc < 4) usage();
        double tc; int bytes = compile_all(0, &tc); pack_flush();
        Def *d = defs[intern(argv[3], strlen(argv[3]))]; if (!d || d->kind != D_FN) die("no function %s", argv[3]);
        if (d->np == 1 && cli_rec(d->pty[0]) && tkind[d->rty] == 3) { fflush(stdout); return cli_main(d, argc - 4, argv + 4); } /* a program (src/cli.c) */
        /* PURE_RUN_REPEAT=R: R calls, each from an empty arena as a served request gets (warm pages); run is their total */
        const char *rp = getenv("PURE_RUN_REPEAT"); int rep = rp ? atoi(rp) : 1; if (rep < 1) rep = 1;
        arena_cap(); arena_ctl[2] = !rp && rc_allowed(); /* loops reclaim their garbage (codegen.c rc_scalar); a repeated run stands for served requests, which do not */
        double t1 = now(); i64 r = 0;
        for (int k = 0; k < rep; k++) { arena_reset(); i64 a[6] = { 0 }; for (int i = 0; i < d->np; i++) a[i] = parse_arg(4 + i < argc ? argv[4 + i] : "", d->pty[i]); r = call_fn(d, a, 0); }
        double tr = now() - t1;
        print_val(stdout, r, d->rty); putchar('\n');
        fprintf(stderr, "load %.3f ms, compile %d defs %.3f ms (%d bytes), run %.3f ms\n", tload * 1e3, nall, tc * 1e3, bytes, tr * 1e3);
    } else if (!strcmp(argv[1], "test")) {
        double tc; compile_all(1, &tc);
        if (getenv("PURE_TEST_PROD") && *getenv("PURE_TEST_PROD") == '1') { prod_tests = 1; compile_all(0, 0); arena_ctl[2] = rc_allowed(); if (getenv("PURE_ARENA_MB")) arena_cap(); }
        pack_flush(); register_tests();
        double t1 = now(); int fail = 0;
        int reads = argc > 3 && !strcmp(argv[3], "--reads"); /* each test's database read set */
        if (reads) tcx_open = 1; /* read sets are only known from a run */
        const char *only = getenv("PURE_TEST_ONLY"); int nrun = 0; /* names or prefixes, comma-separated: run only those tests */
        for (int i = 0; i < ntests; i++) { if (only && !name_in_prefixes(sym_name[tests[i].sym], only)) continue; nrun++; run_or_restore(i); if (reads) db_print_test_reads(i); if (!tests[i].ok) { fail++; char w[600]; printf("FAIL %s => %lld%s\n", sym_name[tests[i].sym], (long long)tests[i].result, wt_where(tests[i].sym, w, sizeof w)); test_why(tests[i].sym); } }
        double tr = now() - t1; double avg = 0; for (int i = 0; i < ntests; i++) if (!only || name_in_prefixes(sym_name[tests[i].sym], only)) avg += tests[i].ntrace;
        tcx_flush();
        printf("%d tests, %d failed; compile %.3f ms, run %.3f ms, mean %.1f definitions executed per test; code cache %llu hits, %llu misses (%llu from pack); %llu results reused\n", nrun, fail, tc * 1e3, tr * 1e3, nrun ? avg / nrun : 0, (unsigned long long)cache_hits, (unsigned long long)cache_misses, (unsigned long long)pack_loaded, (unsigned long long)tcx_hits);
        return fail != 0;
    } else if (!strcmp(argv[1], "prove")) {
        z3_start(); int bad = 0; const char *only = getenv("PURE_PROVE_ONLY"); /* name prefixes, comma-separated: prove only those claims */
        for (int i = 0; i < nall; i++) { Def *d = defs[all_syms[i]]; if (d->kind != D_PROVE || (only && !name_in_prefixes(sym_name[d->sym], only))) continue;
            char cex[4096] = ""; double t1 = now(); char note[200] = ""; const char *e = getenv("PURE_SAMPLES"); int ns = e ? atoi(e) : 1000, r, ran = 0;
            /* first a short run of random inputs (at most 200, 1 s): a false claim the solvers cannot settle would otherwise wait
             * for their timeouts (minutes on whole-page view claims) before the same samples refute it */
            if (prove_cached(d) != 1 && sample_claim(d, ns < 200 ? ns : 200, 1, cex, sizeof cex, &ran) == 1) { snprintf(note, sizeof note, " by random sample %d on the compiled code:", ran); r = 0; }
            else { cex[0] = 0; r = prove(d, cex, sizeof cex); }
            if (!note[0] && (r == 2 || r == -1 || r == -2)) { /* open: random inputs on the compiled claim (PURE_SAMPLES, default 1000; 0: off) */
                int sr = sample_claim(d, ns, 20, cex, sizeof cex, &ran);
                if (sr == 1) { snprintf(note, sizeof note, " by random sample %d on the compiled code:", ran); r = 0; }
                else if (sr == 0) snprintf(note, sizeof note, "; %d random samples hold", ran);
                else if (sr == -2) snprintf(note, sizeof note, "; %d random samples held, then one ran past 20 s", ran > 0 ? ran - 1 : 0); }
            char w[600]; if (r == 1) w[0] = 0; else wt_where(d->sym, w, sizeof w);
            printf("%-28s %s%s %s (%.1f ms)%s\n", sym_name[d->sym], r == 1 ? "proved" : r == 2 ? "bounded (proved for blocks of length <= 8; longer ones need induction)" : r == 0 ? "REFUTED" : r == -1 ? "outside fragment" : r == -3 ? "MISMATCH (solver model not refuted by the machine code: encoding bug)" : "unknown", note, (r == 0 || getenv("PURE_SHOW_MODEL")) ? cex : "", (now() - t1) * 1e3, w);
            bad += r != 1; }
        if (pcx_hits) fprintf(stderr, "%llu verdicts reused from the proof cache\n", (unsigned long long)pcx_hits);
        if (pcx_open) fprintf(stderr, "%llu unknown or outside-fragment verdicts reused for unchanged claims (PURE_PROOF_RETRY=1 asks the solvers again)\n", (unsigned long long)pcx_open);
        if (sv_uc_hits) fprintf(stderr, "%llu solver queries answered from the query cache\n", (unsigned long long)sv_uc_hits);
        return bad != 0;
    } else if (!strcmp(argv[1], "migrate")) { /* src/migrate.c, docs/tables.md */
        const char *dbdir = NULL; int check = 0, lock_s = 60;
        for (int i = 3; i < argc; i++) { if (!strcmp(argv[i], "--db") && i + 1 < argc) dbdir = argv[++i]; else if (!strcmp(argv[i], "--check")) check = 1;
            else if (!strcmp(argv[i], "--primary") && i + 1 < argc) dn_paddr = argv[++i]; else if (!strcmp(argv[i], "--db-key") && i + 1 < argc) dn_load_key(argv[++i]); else if (!strcmp(argv[i], "--db-ca") && i + 1 < argc) dn_tls_ca(argv[++i]); else if (!strcmp(argv[i], "--lock-s") && i + 1 < argc) { lock_s = atoi(argv[++i]); if (lock_s < 1) lock_s = 1; } else if (!strcmp(argv[i], "--key") && i + 1 < argc) mac_add_key(argv[++i]); else usage(); }
        mac_serving = 1; if (dn_paddr) { if (!dbdir) usage(); double tc; compile_all(0, &tc); verify_all = check; return dn_migrate(dbdir, check, lock_s); } return migrate_main(dbdir, check); /* T.valid opens encrypted fields: real keys, as pure serve */
    } else if (!strcmp(argv[1], "calls")) { return calls_main(argc, argv); /* src/calls.c, docs/tooling.md */
    } else if (!strcmp(argv[1], "query")) { return query_main(argc, argv); /* src/query.c, docs/query.md */
    } else if (!strcmp(argv[1], "sql")) { return sql_main(argc, argv); /* src/sql.c, docs/sql.md */
    } else if (!strcmp(argv[1], "changes")) { return changes_main(argc, argv); /* src/changes.c, docs/query.md */
    } else if (!strcmp(argv[1], "load")) { return load_main(argc, argv); /* src/migrate.c, docs/import.md */
    } else if (!strcmp(argv[1], "disasm")) {
        if (argc < 4) usage(); Def *d = defs[intern(argv[3], strlen(argv[3]))]; if (!d) die("no def");
        for (int arch = 0; arch < 2; arch++) { char path[64]; snprintf(path, sizeof path, "/tmp/pure_%s.bin", arch ? "a64" : "x64");
            int len = codegen(d, arch, 0); FILE *f = fopen(path, "wb"); fwrite(cb, 1, len, f); fclose(f);
            printf("== %s, %d bytes: %s\n", arch ? "arm64" : "x86-64", len, path); }
    } else if (!strcmp(argv[1], "serve")) {
        { int k = 4; for (int i = 4; i < argc; i++) if (!strcmp(argv[i], "--reload")) rl_on = 1; else if (!strcmp(argv[i], "--swap")) rl_on = 2; else if (!strcmp(argv[i], "--takeover")) hst_takeover = 1; else if (!strcmp(argv[i], "--stale-reads")) dn_linear = 0; else if (!strcmp(argv[i], "--config-env")) cf_env = 1; else argv[k++] = argv[i]; argc = k; } /* the flags without a value */
        if (argc < 4) usage(); int port = 8080, workers = 1, hport = 0; const char *dbdir = NULL, *trap = NULL, *frm = NULL, *tick = NULL;
        for (int i = 4; i + 1 < argc; i += 2) { if (!strcmp(argv[i], "--port")) port = atoi(argv[i + 1]); else if (!strcmp(argv[i], "--workers")) workers = atoi(argv[i + 1]);
            else if (!strcmp(argv[i], "--endpoint") && fl_nend < 64) fl_end[fl_nend++] = argv[i + 1]; else if (!strcmp(argv[i], "--sign") && fl_nsign < 64) fl_sign[fl_nsign++] = argv[i + 1]; else if (!strcmp(argv[i], "--ca")) snprintf(cl_ca, sizeof cl_ca, "%s", argv[i + 1]); else if (!strcmp(argv[i], "--allow-net")) net_allow(argv[i + 1]); else if (!strcmp(argv[i], "--max-steps")) fl_max = atoi(argv[i + 1]); else if (!strcmp(argv[i], "--db")) dbdir = argv[i + 1]; else if (!strcmp(argv[i], "--health-port")) hport = atoi(argv[i + 1]); else if (!strcmp(argv[i], "--trap")) trap = argv[i + 1]; else if (!strcmp(argv[i], "--frame")) frm = argv[i + 1]; else if (!strcmp(argv[i], "--push")) hst_push_name = argv[i + 1]; else if (!strcmp(argv[i], "--key")) mac_add_key(argv[i + 1]); else if (!strcmp(argv[i], "--files")) fs_add(argv[i + 1]);
            else if (!strcmp(argv[i], "--primary")) dn_paddr = argv[i + 1]; else if (!strcmp(argv[i], "--follow")) dn_faddr = argv[i + 1]; else if (!strcmp(argv[i], "--db-key")) dn_load_key(argv[i + 1]); else if (!strcmp(argv[i], "--db-ca")) dn_tls_ca(argv[i + 1]);
            else if (!strcmp(argv[i], "--log")) lg_open(argv[i + 1]); else if (!strcmp(argv[i], "--log-rate")) lg_rate = atoi(argv[i + 1]) < 1 ? 1 : atoi(argv[i + 1]); else if (!strcmp(argv[i], "--tick")) tick = argv[i + 1]; else if (!strcmp(argv[i], "--tick-ms")) tk_poll = atoi(argv[i + 1]) < 1 ? 1 : atoi(argv[i + 1]); else if (!strcmp(argv[i], "--tick-workers")) tk_nw = atoi(argv[i + 1]) < 1 ? 1 : atoi(argv[i + 1]); else if (!strcmp(argv[i], "--jobs")) tk_max = atoi(argv[i + 1]) < 1 ? 1 : atoi(argv[i + 1]);
            else if (!strcmp(argv[i], "--cache-mb")) memo_budget = (u64)(atoi(argv[i + 1]) < 0 ? 0 : atoi(argv[i + 1])) << 20; /* 0: no caching */
            else if (!strcmp(argv[i], "--blobs")) snprintf(blob_dir, sizeof blob_dir, "%s", argv[i + 1]); else if (!strcmp(argv[i], "--blob-ttl")) blob_ttl = atol(argv[i + 1]);
            else if (!strcmp(argv[i], "--reload-ms")) rl_poll = atoi(argv[i + 1]) < 1 ? 1 : atoi(argv[i + 1]); else if (!strcmp(argv[i], "--reload-wait-ms")) rl_wait = atoi(argv[i + 1]) < 0 ? 0 : atoi(argv[i + 1]);
            else if (!strcmp(argv[i], "--log-format")) lg_fn_name = argv[i + 1];
            else if (!strcmp(argv[i], "--limit")) lm_add(argv[i + 1]);
            else if (!strcmp(argv[i], "--drain-ms")) hst_drain_ms = atoi(argv[i + 1]) < 0 ? 0 : atoi(argv[i + 1]); else if (!strcmp(argv[i], "--max-conns")) hst_max_conns = atoi(argv[i + 1]) < 0 ? 0 : atoi(argv[i + 1]);
            else if (!strcmp(argv[i], "--idle-ms")) hst_idle_ms = atoi(argv[i + 1]); else if (!strcmp(argv[i], "--read-ms")) hst_read_ms = atoi(argv[i + 1]); else if (!strcmp(argv[i], "--pid-file")) hst_pidfile = argv[i + 1]; else if (!strcmp(argv[i], "--metrics")) hst_metrics = argv[i + 1];
            else if (!strcmp(argv[i], "--max-spool")) blob_max_spool = strtoull(argv[i + 1], 0, 10);
            else if (!strcmp(argv[i], "--config")) { if (cf_n == 16) die("at most 16 --config files"); cf_files[cf_n++] = argv[i + 1]; }
            else if (!strcmp(argv[i], "--violations")) { if (!(fl_vlog = fopen(argv[i + 1], "a"))) die("cannot open %s", argv[i + 1]); } else usage(); }
        mac_serving = 1; fx_hedged = 1; return serve(argv[3], port, workers < 1 ? 1 : workers, dbdir, trap, frm, hport, tick);
    } else if (!strcmp(argv[1], "build")) {
#if defined(__APPLE__)
        int target = T_MACOS;
#else
        int target = T_LINUX;
#endif
        if (argc < 6 || strcmp(argv[4], "-o")) usage();
        if (argc >= 8 && !strcmp(argv[6], "--target")) { if (!strcmp(argv[7], "linux")) target = T_LINUX; else if (!strcmp(argv[7], "macos")) target = T_MACOS; else usage(); }
        Def *d = defs[intern(argv[3], strlen(argv[3]))]; if (!d || d->kind != D_FN) die("no function %s", argv[3]);
        if (d->np == 1 && cli_rec(d->pty[0]) && tkind[d->rty] == 3) { /* a program: a bundle of this compiler and the source */
#if defined(__APPLE__)
            if (target != T_MACOS) die("build: a program bundles this pure binary, so it targets this machine only");
#else
            if (target != T_LINUX) die("build: a program bundles this pure binary, so it targets this machine only");
#endif
            int src = 0; for (int i = 6; i < argc; i++) src |= !strcmp(argv[i], "--source");
            char rt[4200]; const char *re = getenv("PURE_RT"); if (re) snprintf(rt, sizeof rt, "%s", re); else { char self[4096]; if (os_self_exe(self, sizeof self)) die("build: cannot find the pure executable"); snprintf(rt, sizeof rt, "%s-rt", self); }
            double t1 = now();
            if (!src && !access(rt, R_OK)) { int size = image_write(argv[3], argv[5], rt);
                fprintf(stderr, "%s: compiled program (runtime %s + machine code, no compiler), %d bytes, built in %.3f ms\n", argv[5], image_rt_used, size, (now() - t1) * 1e3); return 0; }
            int size = bundle_write(files, nf, argv[3], argv[5]);
            fprintf(stderr, "%s: program bundle (this pure binary + %d source files), %d bytes, built in %.3f ms%s\n", argv[5], nf, size, (now() - t1) * 1e3, src ? "" : " (no runtime beside pure: make builds it)"); return 0; }
        int nfn, code; double t1 = now(); int size = build_elf(d, argv[5], &nfn, &code, target);
        fprintf(stderr, "%s: %s, %d bytes (%d of code in %d functions), built in %.3f ms\n", argv[5], target == T_MACOS ? "ARM64 macOS Mach-O (ad-hoc signed)" : "static ARM64 Linux ELF", size, code, nfn, (now() - t1) * 1e3);
    } else usage();
    return 0;
}
