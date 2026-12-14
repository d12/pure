/* ------------------------------------------------------------ pure watch FILES [--no-prove]: tests and proofs on every save
 * The companion of `pure serve --reload` (docs/reload.md): the same files, the same reload (src/reload.c: kernel file
 * events, only the changed forms parsed, one all-or-none install checked with every user), and then what `pure session`
 * does for an edit: the traced code of what changed is rebuilt, the tests whose trace holds a changed definition rerun
 * (selection is exact: a test is a pure function of the code it executes), and the claims that reach a changed
 * definition are proved again.  A save that is refused (syntax, types, a removed definition still in use) says why, with
 * the file and line, and nothing else changes.  Results land in $PURE_CACHE/tests as `pure test` records them, so the
 * next `pure test` restores them.  Each save prints one line, then a line per failing test or claim. */
static void test_why_fork(int sym); /* src/drivers.c */
static int wt_proofs = 1; static int *wt_sel; static u8 *wt_pick; static int *wt_cl; static u32 *wt_seen, wt_ep;
static const char *wt_where(int sym, char *b, size_t n) { Def *d = defs[sym]; int f = def_file ? def_file[sym] : 0;
    if (f && d && d->line) snprintf(b, n, " (%s:%d)", ld_paths[f - 1], d->line); else *b = 0; return b; }
static int wt_claims(int from, int *out, int no) { /* the claims whose closure holds sym: a walk up the reverse dependencies */
    int *st = xmalloc((nall + 1) * sizeof(int)), sp = 0; if (wt_seen[from] != wt_ep) { wt_seen[from] = wt_ep; st[sp++] = from; }
    while (sp) { int s = st[--sp]; Def *d = defs[s]; if (d && d->kind == D_PROVE) out[no++] = s;
        for (int k = 0; k < nrdeps[s]; k++) { int u = rdeps[s][k]; if (wt_seen[u] != wt_ep) { wt_seen[u] = wt_ep; st[sp++] = u; } } }
    free(st); return no;
}
static void wt_prove(int *cl, int ncl, Def **ch, int nch);
static void wt_after(int nc) {
    double t0 = now(); int ns = 0, ncl = 0;
    if (!wt_sel) { wt_sel = xmalloc(MAXSYM * sizeof(int)); wt_pick = xcalloc(MAXSYM, 1); wt_cl = xmalloc(MAXSYM * sizeof(int)); wt_seen = xcalloc(MAXSYM, 4); }
    wt_ep++;
    for (int i = 0; i < nc; i++) { Def *d = rl_ds[i]; int fn = d->kind == D_FN && !d->fix, tst = d->kind == D_TEST;
        if (fn || tst) { code_for(d, 1); slots[1][d->sym] = (u64)d->code[1]; }
        if (d->fix) slots[1][d->sym] = (u64)d->code[1];
        if (d->kind == D_REC) for (int k = 0; k < nrdeps[d->sym]; k++) { Def *u = defs[rdeps[d->sym][k]]; /* field offsets live in the users' traced code too */
            if (u && (u->kind == D_FN || u->kind == D_TEST) && !u->fix) { code_for(u, 1); slots[1][u->sym] = (u64)u->code[1]; } }
        int nt = tst && !test_of_sym[d->sym] ? add_test(d->sym) : -1, m = select_tests(d->sym, nt);
        for (int q = 0; q < m; q++) if (!wt_pick[sel_buf[q]]) { wt_pick[sel_buf[q]] = 1; wt_sel[ns++] = sel_buf[q]; }
        if (wt_proofs) ncl = wt_claims(d->sym, wt_cl, ncl); }
    double t1 = now(); int nrun = 0, nfail = 0; char w[600];
    for (int i = 0; i < ns; i++) { int ti = wt_sel[i]; wt_pick[ti] = 0; Test *t = &tests[ti]; Def *d = defs[t->sym]; if (!d || d->kind != D_TEST) continue; /* removed */
        run_test(ti); tcx_put(ti); nrun++; if (!t->ok) nfail++; }
    tcx_flush(); double t2 = now();
    printf("%.12s: %d definitions changed, %llu forms parsed; reran %d of %d tests in %.2f ms", rl_hex, nc, (unsigned long long)rl_parsed, nrun, ntests, (t2 - t1) * 1e3);
    if (nrun) printf(nfail ? ": %d FAILING" : ": all pass", nfail); printf(" (reload %.2f ms)\n", rl_last_ms + (t1 - t0) * 1e3);
    for (int i = 0; i < ns; i++) { Test *t = &tests[wt_sel[i]]; Def *d = defs[t->sym]; if (d && d->kind == D_TEST && !t->ok) { printf("  FAIL %s => %lld%s\n", sym_name[t->sym], (long long)t->result, wt_where(t->sym, w, sizeof w)); test_why_fork(t->sym); } }
    fflush(stdout);
    if (ncl) wt_prove(wt_cl, ncl, rl_ds, nc);
}
/* claims are proved in a child process: a fork is a snapshot of the store as of this save, so proving never holds up
 * the next save (proofs take seconds where tests take milliseconds), and a later save stops the proofs of the earlier one */
static pid_t wt_child;
/* Early cutoff for claims (pure session's, applied to proofs): a changed function proved equal to its previous version on
 * every input, with every callee at its current definition, cannot change a claim's truth.  A claim that reaches no
 * other change keeps the verdict its closure had before the save; that verdict is looked up in the proof cache with the
 * previous versions put back for the moment, and recorded under the claim's new key, so `pure prove` and
 * tools/verify.py reuse it too.  Only a proved verdict is carried over; anything else is proved again. */
static u8 *wt_eq, *wt_chg;
static int wt_reaches(int sym, u8 *seen, int want_other) { /* does sym's closure hold a change (want_other: one not proved equal) */
    if (seen[sym]) return 0; seen[sym] = 1; Def *d = defs[sym]; if (!d) return 0;
    if (wt_chg[sym] && (!want_other || !wt_eq[sym])) return 1;
    for (int i = 0; i < d->ncallees; i++) if (wt_reaches(d->callees[i], seen, want_other)) return 1;
    return 0;
}
static int wt_old_verdict(Def *c, Def **ch, int nch) { /* c's recorded verdict with the functions proved equal at their previous versions */
    prove_cached(c); /* summaries it needs are proved first, in the current store */
    for (int i = 0; i < nch; i++) if (wt_eq[ch[i]->sym]) defs[ch[i]->sym] = ch[i]->prev;
    for (int i = 0; i < nall; i++) if (defs[all_syms[i]]) defs[all_syms[i]]->mk_state = 0;
    int r = prove_cached(c);
    for (int i = 0; i < nch; i++) if (wt_eq[ch[i]->sym]) defs[ch[i]->sym] = ch[i];
    for (int i = 0; i < nall; i++) if (defs[all_syms[i]]) defs[all_syms[i]]->mk_state = 0;
    return r;
}
/* claims are proved in a child process: a fork is a snapshot of the store as of this save, so proving never holds up
 * the next save (proofs take seconds where tests take milliseconds), and a later save stops the proofs of the earlier one */
static void wt_prove(int *cl, int ncl, Def **ch, int nch) {
    if (wt_child > 0) { kill(wt_child, SIGKILL); waitpid(wt_child, 0, 0); wt_child = 0; } /* a verdict lands in the proof cache in one write, or not at all */
    fflush(stdout); pid_t pid = fork(); if (pid < 0) { printf("  claims not proved: cannot fork\n"); return; } if (pid) { wt_child = pid; return; }
    z3_start(); int bad = 0, kept = 0, neq = 0; double t3 = now(); char w[600];
    if (nch) { wt_eq = xcalloc(MAXSYM, 1); wt_chg = xcalloc(MAXSYM, 1); u8 *seen = xcalloc(MAXSYM, 1);
        for (int i = 0; i < nch; i++) { Def *d = ch[i]; wt_chg[d->sym] = 1; Def *o = d->prev; char cex[4096];
            if (d->kind == D_FN && !d->fix && !d->native && o && o->kind == D_FN && !o->fix && !o->native && prove_equiv(o, d, cex, sizeof cex, 5.0) == 1) { wt_eq[d->sym] = 1; neq++; } }
        if (neq) for (int i = 0; i < ncl; i++) { Def *c = defs[cl[i]]; if (wt_chg[c->sym]) continue;
            memset(seen, 0, MAXSYM); if (wt_reaches(c->sym, seen, 1)) continue;
            if (wt_old_verdict(c, ch, nch) == 1 && strncmp(sym_name[c->sym], "wrong-", 6)) { prove_cache_put(c, 1); kept++; cl[i] = -1; } }
        free(seen); }
    for (int i = 0; i < ncl; i++) { if (cl[i] < 0) continue; Def *d = defs[cl[i]]; char cex[4096] = ""; int r = prove(d, cex, sizeof cex);
        int wrong = !strncmp(sym_name[d->sym], "wrong-", 6), bnd = !strncmp(sym_name[d->sym], "bounded-", 8); /* make prove's rules: wrong-* refuted, bounded-* bounded or proved */
        if (wrong ? r != 0 : bnd ? r != 1 && r != 2 : r != 1) { bad++; printf("  %.12s: CLAIM %s %s%s %s\n", rl_hex, sym_name[d->sym], r == 1 ? "proved (expected refuted)" : r == 2 ? "bounded" : r == 0 ? "REFUTED" : r == -1 ? "outside fragment" : "unknown", wt_where(d->sym, w, sizeof w), r == 0 && !wrong ? cex : ""); fflush(stdout); } }
    printf("  %.12s: %d claims proved in %.1f ms", rl_hex, ncl - kept, (now() - t3) * 1e3);
    if (kept) printf(", %d kept (%d changed definition%s proved equal to the previous version)", kept, neq, neq == 1 ? "" : "s");
    printf(": %s\n", bad ? "SOME FAIL" : "all hold"); fflush(stdout); _exit(0);
}
static int watch_main(int proofs) {
    double tc, tc1; compile_all(0, &tc); compile_all(1, &tc1); pack_flush(); register_tests();
    double t0 = now(); int fail = 0; char w[600];
    for (int i = 0; i < ntests; i++) { run_or_restore(i); fail += !tests[i].ok; } tcx_flush();
    printf("watching %d files: %d definitions, %d tests in %.1f ms (%llu results reused), %d failing\n", ld_n, nall, ntests, (now() - t0) * 1e3, (unsigned long long)tcx_hits, fail);
    for (int i = 0; i < ntests; i++) if (!tests[i].ok) { printf("  FAIL %s => %lld%s\n", sym_name[tests[i].sym], (long long)tests[i].result, wt_where(tests[i].sym, w, sizeof w)); test_why_fork(tests[i].sym); }
    wt_proofs = proofs; fflush(stdout);
    if (proofs) { int *cl = xmalloc((nall + 1) * sizeof(int)), n = 0; for (int i = 0; i < nall; i++) if (defs[all_syms[i]]->kind == D_PROVE) cl[n++] = all_syms[i]; if (n) wt_prove(cl, n, 0, 0); free(cl); }
    rl_on = 1; rl_who = "pure watch"; rl_after = wt_after; rl_setup(); rl_watch(-1);
    if (rl_wfd < 0) printf("no file events here: looking at the files every %d ms\n", rl_poll);
    setvbuf(stderr, 0, _IONBF, 0); fflush(stdout);
    for (;;) {
        if (rl_wfd >= 0) { struct pollfd p = { rl_wfd, POLLIN, 0 }; int to = 1000 - (int)((now() - rl_full) * 1e3); poll(&p, 1, to < 0 ? 0 : to); }
        else usleep(rl_poll * 1000);
        if (wt_child > 0 && waitpid(wt_child, 0, WNOHANG) == wt_child) wt_child = 0;
        fflush(stdout); rl_check(0); fflush(stdout);
    }
}
