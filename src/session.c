/* ------------------------------------------------------------ session: the edit loop
 * `pure session FILE EDITS`: load FILE, compile, run every test, then apply each top-level form in
 * EDITS as one edit (a new or replacement def/test/prove).  Per edit: parse, hash (convert, shallow
 * hash, store checks), codegen, slot patch, select, run, and optionally an equivalence proof and a
 * full rerun that checks selection was sound.
 *
 * Invariant between edits: every test's trace is fresh (each entry's recorded shallow hash equals
 * the current definition's).  So after one edit to f, the stale tests are exactly the tests whose
 * trace contains f, and they are stale only because of f.
 *
 * Early cutoff: if f is proved equal to its previous version on every input (with all callees at
 * their current definitions), every stale test would compute the same result, so none is rerun.
 * Their traces then take f's new hash plus the new body's static closure: the new body may call
 * definitions the old one did not, and a later edit to those must still select the test.
 *
 * Cost model: a proof is only worth its time if it is cheaper than the reruns it would save.  Every test
 * records the time of its last run, so the price R of rerunning the selected tests is known before
 * deciding.  Trying a proof costs about c (the median of the session's recent attempts) and saves R with
 * probability p (the share of attempts that proved equality, Laplace-smoothed), so it is tried only when
 * p*R > c, and under a deadline of R (encoding included): past it the solver gives up and the tests
 * rerun.  An edit therefore never costs more than about 2R, a cutoff always costs less than R, and when
 * reruns take microseconds no proof is started.  --prove-always drops the model (no deadline, every edit).
 *
 * Background proofs (the default; --serial-proofs is the order above): the proof runs on a second thread while
 * this one reruns the selected tests, and the first to finish decides.  A proof of equality stops the reruns
 * where they are: the tests already rerun keep their exact new traces, the rest extend theirs as above, so
 * the invariant holds either way.  Reruns that finish first cancel the proof (the own solver checks a flag
 * between conflicts).  An edit then costs about min(R, proof) instead of R + proof when the proof fails, so
 * the model only asks whether the proof is expected to finish before the reruns: c < R, with c predicted
 * from the size of the definitions' closure (the median cost per closure member of recent attempts, times
 * this edit's closure size), since a proof's encoding and solving grow with what it has to define. */
static double pc_ring[32], pc_size[32]; static int pc_n, pc_tries, pc_wins;
static double median(double *v, int n) { double s[32]; memcpy(s, v, n * sizeof(double));
    for (int i = 1; i < n; i++) for (int j = i; j && s[j - 1] > s[j]; j--) { double t = s[j]; s[j] = s[j - 1]; s[j - 1] = t; }
    return s[n / 2]; }
static double proof_cost(void) { int n = pc_n < 32 ? pc_n : 32; return n ? median(pc_ring, n) : 0; } /* median of the last 32 attempts; 0 before the first, so the first is always tried */
static double proof_cost_for(int size) { /* the same, scaled to this edit's closure size */
    int n = pc_n < 32 ? pc_n : 32; if (!n) return 0; double r[32]; for (int i = 0; i < n; i++) r[i] = pc_ring[i] / (pc_size[i] > 0 ? pc_size[i] : 1);
    return median(r, n) * (size > 0 ? size : 1); }
/* the proof thread: one job at a time, handed over under pj_m; pj_done is read without the lock while tests run */
#include <pthread.h>
static pthread_mutex_t pj_m = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t pj_c = PTHREAD_COND_INITIALIZER;
static Def *pj_a, *pj_b; static double pj_deadline, pj_secs; static int pj_r, pj_go; static volatile int pj_done; static char pj_cex[4096]; static int pj_started;
static void *pj_main(void *u) { (void)u;
    for (;;) { pthread_mutex_lock(&pj_m); while (!pj_go) pthread_cond_wait(&pj_c, &pj_m); pj_go = 0; pthread_mutex_unlock(&pj_m);
        double t0 = now(); pj_cex[0] = 0; int r = prove_equiv(pj_a, pj_b, pj_cex, sizeof pj_cex, pj_deadline); pj_secs = now() - t0;
        pthread_mutex_lock(&pj_m); pj_r = r; __atomic_store_n(&pj_done, 1, __ATOMIC_RELEASE); pthread_cond_broadcast(&pj_c); pthread_mutex_unlock(&pj_m); }
    return 0;
}
static void pj_start(Def *a, Def *b, double deadline) {
    if (!pj_started) { pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, (size_t)1 << 30); /* the solver recurses as deep as the main thread may (z3_start) */
        sigset_t all, old; sigfillset(&all); pthread_sigmask(SIG_BLOCK, &all, &old); /* traps in test code stay with the main thread */
        pthread_t t; if (pthread_create(&t, &at, pj_main, 0)) die("session: cannot start the proof thread"); pthread_sigmask(SIG_SETMASK, &old, 0); pj_started = 1; }
    pthread_mutex_lock(&pj_m); pj_a = a; pj_b = b; pj_deadline = deadline; pj_done = 0; pj_go = 1; pthread_cond_broadcast(&pj_c); pthread_mutex_unlock(&pj_m);
}
static int pj_wait(int cancel) { /* the proof's verdict; cancel: ask the own solver to stop now */
    if (cancel) sv_cancel = 1;
    pthread_mutex_lock(&pj_m); while (!pj_done) pthread_cond_wait(&pj_c, &pj_m); pthread_mutex_unlock(&pj_m);
    sv_cancel = 0; return pj_r;
}
static int has_z3(void) {
    const char *p = getenv("PATH"); if (!p) return 0; char buf[4096];
    while (*p) { const char *e = strchr(p, ':'); int n = e ? e - p : (int)strlen(p);
        snprintf(buf, sizeof buf, "%.*s/z3", n, p); if (n && !access(buf, X_OK)) return 1; p += n + (e != NULL); }
    return 0;
}
static int *sel_buf; static u32 *sel_mark, sel_epoch;
static int select_tests(int sym, int newtest) {
    if (!sel_buf) { sel_buf = xmalloc(MAXSYM * sizeof(int)); sel_mark = xcalloc(MAXSYM, 4); }
    if (ntests > MAXSYM) die("too many tests");
    sel_epoch++; int n = 0;
    if (rtest) for (int q = 0; q < nrtest[sym]; q++) { int ti = rtest[sym][q];
        if (sel_mark[ti] == sel_epoch) continue; sel_mark[ti] = sel_epoch; if (stale(&tests[ti])) sel_buf[n++] = ti; }
    if (newtest >= 0 && sel_mark[newtest] != sel_epoch) { sel_mark[newtest] = sel_epoch; sel_buf[n++] = newtest; }
    return n;
}
/* the early-cutoff trace update for test ti after an equivalence-proved edit to sym */
static void extend_trace(int ti, int sym) {
    Test *t = &tests[ti]; int n = closure(sym); qsort(tc_out, n, sizeof(int), icmp);
    int *tr = xmalloc((t->ntrace + n) * sizeof(int) + 1); H *sh = xmalloc((t->ntrace + n) * sizeof(H) + 1); int m = 0, i = 0, j = 0;
    while (i < t->ntrace || j < n) {
        int s;
        if (j >= n || (i < t->ntrace && t->trace[i] < tc_out[j])) { s = t->trace[i++]; tr[m] = s; sh[m++] = s == sym ? defs[s]->sh : t->trace_sh[i - 1]; continue; }
        s = tc_out[j++]; if (i < t->ntrace && t->trace[i] == s) i++;
        else { int dup = 0; for (int q = 0; q < nrtest[s]; q++) if (rtest[s][q] == ti) { dup = 1; break; } if (!dup) rtest_add(s, ti); }
        tr[m] = s; sh[m++] = defs[s]->sh;
    }
    free(t->trace); free(t->trace_sh); t->trace = tr; t->trace_sh = sh; t->ntrace = m;
    db_reads_widen(ti); /* the recorded read set is the old body's */
}
/* ground truth: rerun everything without touching recorded state.  Every result must match the
 * recorded one, and every definition executed must be in the recorded trace with its current hash
 * (otherwise a later edit could be missed). */
static int check_all(void) {
    int bad = 0; prod_sync();
    /* installed code must be what the current store compiles to: a stale inlined copy would rerun wrong yet agree with itself.
     * The keys are recomputed with the inliner's memos cleared, so a stale memo shows up too. */
    for (int i = 0; i < nall; i++) { Def *d = defs[all_syms[i]]; d->esz_ok = d->ik_ok = 0; }
    for (int i = 0; i < nall; i++) { Def *d = defs[all_syms[i]]; for (int t = 0; t < 2; t++) if (d->code[t] && !d->fix && !heq(code_key(d, HOST, t), d->ckey[t])) { bad++; printf("  UNSOUND: stale code for %s\n", sym_name[d->sym]); } }
    for (int ti = 0; ti < ntests; ti++) { Test *t = &tests[ti]; int n; i64 r = exec_traced(t, &n);
        if (r != t->result) { bad++; printf("  UNSOUND: %s gives %lld, recorded %lld\n", sym_name[t->sym], (long long)r, (long long)t->result); continue; }
        for (int k = 0; k < n; k++) { int s = tc_hit[k], j = trace_has(t, s);
            if (j < 0 || !heq(t->trace_sh[j], defs[s]->sh)) { bad++; printf("  UNSOUND: %s executed %s, missing from its trace\n", sym_name[t->sym], sym_name[s]); break; } }
        if (!db_reads_match(ti)) { bad++; printf("  UNSOUND: %s read the database outside its recorded read set\n", sym_name[t->sym]); } }
    return bad;
}
static int dcmp(const void *a, const void *b) { double x = *(double *)a, y = *(double *)b; return (x > y) - (x < y); }
enum { T_PARSE, T_HASH, T_GEN, T_PATCH, T_SEL, T_RUN, T_PROOF, T_FULL, T_EDIT, NT };
static const char *tnames[NT] = { "parse", "hash", "codegen", "patch", "select", "run", "proof", "full", "edit" };
static int session(char **files, int nfiles, const char *edits, int check, int proofs, int serial) { /* proofs: 0 off, 1 cost model, 2 always; serial: prove, then rerun */
    size_t n;
    double t0 = now(); load_files(files, nfiles); double tload = now() - t0;
    double tc; int bytes = compile_all(0, &tc); double tc1; bytes += compile_all(1, &tc1); register_tests();
    t0 = now(); int fail = 0; for (int i = 0; i < ntests; i++) { run_or_restore(i); fail += !tests[i].ok; } tcx_flush(); double trun = now() - t0;
    printf("load %d defs %.3f ms; compile %.3f ms (%d bytes; cache %llu hits, %llu misses; %llu from pack, opened in %.3f ms); %d tests %.3f ms (%llu results reused), %d failing\n",
           nall, tload * 1e3, (tc + tc1) * 1e3, bytes, (unsigned long long)cache_hits, (unsigned long long)cache_misses, (unsigned long long)pack_loaded, pack_secs * 1e3, ntests, trun * 1e3, (unsigned long long)tcx_hits, fail);
    pack_flush();
    const char *ps = getenv("PURE_SOLVER"); /* only the z3 backend needs the binary up front */
    if (proofs && ps && !strcmp(ps, "z3") && !has_z3()) { proofs = 0; printf("z3 not on PATH: no early cutoff\n"); }
    if (proofs) z3_start();
    char *es = read_file(edits, &n); set_fix_dir(edits); rp = es; rend = es + n;
    int ne = 0, nrej = 0, sel_total = 0, full_total = 0, ncut = 0, ntry = 0, bad = 0, nskip = 0, nlate = 0;
    double tproof = 0, saved = 0, wasted = 0; /* proof time; reruns avoided; failed proof time */
    double *ts[NT]; int nts[NT] = { 0 }; for (int k = 0; k < NT; k++) ts[k] = xmalloc(sizeof(double) * (n / 4 + 1));
    int gedit = -1; Buf gbuf = { 0 }; Generic gsave; (void)gsave;
    for (;;) {
        skipws(); if (rp >= rend) break; ne++;
        double t[NT] = { 0 }, a = now(), e0 = a; /* edit: the whole edit as the agent waits for it, without the soundness check */
        SX *x = readx(); double b = now(); t[T_PARSE] = b - a;
        const char *xh = x->k == 2 && x->n >= 1 && x->kid[0]->k == 1 ? sym_name[x->kid[0]->sym] : "";
        if (!strcmp(xh, "migration") || !strcmp(xh, "codec") || !strcmp(xh, "cached")) { nrej++; printf("#%d (%s ...): rejected (not editable in a session yet: reload the program); store unchanged\n", ne, xh); continue; }
        if (!strcmp(xh, "generic")) { /* a new template; instances are made when an edit names them (src/generic.c) */
            SX *b = x->n == 3 ? x->kid[2] : NULL; int nm = b && b->k == 2 && b->n >= 2 && b->kid[1]->k == 1 ? b->kid[1]->sym : -1;
            if (nm < 0) { nrej++; printf("#%d (generic ...): rejected ((generic (T ...) FORM)); store unchanged\n", ne); continue; }
            Generic *G = gen_find(sym_name[nm], strlen(sym_name[nm]));
            if (!G) { gen_register(x); printf("#%d generic %s: registered\n", ne, sym_name[nm]); continue; }
            /* a changed template: its instances are re-made from the new text and edited as one group below */
            gsave = *G; gen_editing = 1; gen_register(x); gen_editing = 0; G = gen_find(sym_name[nm], strlen(sym_name[nm]));
            gbuf = (Buf){ 0 }; if (!gen_reinstance(nm, &gbuf)) { printf("#%d generic %s: replaced (no instances yet)\n", ne, sym_name[nm]); continue; }
            gedit = nm; }
        if (gedit < 0) { int a0 = nall; const char *s0 = x->src; /* instances the edit names are loaded, compiled and linked first */
            if (gen_pending(x, edits)) { rp = s0; x = readx(); xh = x->k == 2 && x->n >= 1 && x->kid[0]->k == 1 ? sym_name[x->kid[0]->sym] : ""; }
            for (int i = a0; i < nall; i++) { Def *d = defs[all_syms[i]]; if (d->kind == D_FN) { code_for(d, 0); code_for(d, 1); slots[0][d->sym] = (u64)d->code[0]; slots[1][d->sym] = (u64)d->code[1]; } } }
        if (!strcmp(xh, "table") || gedit >= 0) { /* one edit of every definition the table expands to (docs/tables.md), or of a template's instances; all or none */
            Buf g = { 0 }; int tsym; const char *kind = gedit >= 0 ? "generic" : "table";
            if (gedit >= 0) { g = gbuf; tsym = gedit; } else { tb_editing = 1; tb_pending = -1; expand_form(x, &g); tb_editing = 0; tsym = tbls[tb_pending].sym; } /* g.p stays: defs point into it */
            const char *srp = rp, *srend = rend; rp = g.p; rend = g.p + g.n; int nd = 0, cap = 64, nested = 0; Def **ds = xmalloc(cap * sizeof(Def *));
            for (;;) { skipws(); if (rp >= rend) break; SX *y = readx(); if (y->k == 2 && y->n >= 1 && y->kid[0]->k == 1 && (!strcmp(sym_name[y->kid[0]->sym], "codec") || !strcmp(sym_name[y->kid[0]->sym], "table"))) { nested = 1; break; }
                if (nd == cap) ds = realloc(ds, (cap *= 2) * sizeof(Def *)); ds[nd++] = parse_def(y); }
            rp = srp; rend = srend;
            int ok = !nested && put_group(ds, nd); if (nested) err = "the expansion holds a form that expands again";
            a = now(); t[T_HASH] = a - b;
            if (!ok) { nrej++; tb_pending = -1; if (gedit >= 0) *gen_find(sym_name[gedit], strlen(sym_name[gedit])) = gsave; gedit = -1;
                printf("#%d %s %s: rejected (%s); store unchanged\n", ne, kind, sym_name[tsym], err); free(ds); continue; }
            if (gedit < 0) tb_commit(); gedit = -1;
            int nrb = ndirty, nnew = 0, nchg = 0;
            for (int i = 0; i < nd; i++) { Def *d = ds[i]; int fn = d->kind == D_FN, tst = d->kind == D_TEST, rec = d->kind == D_REC; nnew += !d->prev; nchg += d->prev && !heq(d->prev->sh, d->sh);
                if (fn) code_for(d, 0); if (fn || tst) code_for(d, 1);
                if (rec) for (int k = 0; k < nrdeps[d->sym]; k++) { Def *u = defs[rdeps[d->sym][k]]; if (u->kind == D_FN || u->kind == D_TEST) { code_for(u, 1); slots[1][u->sym] = (u64)u->code[1]; } }
                if (fn || rec) reinline(d->sym);
                if (fn) slots[0][d->sym] = (u64)d->code[0]; if (fn || tst) slots[1][d->sym] = (u64)d->code[1]; }
            nrb = ndirty - nrb; b = now(); t[T_GEN] = b - a;
            /* selection: the tests whose trace holds any definition of the edit; each test is stale only through them */
            int *sel = xmalloc((ntests + nd + 1) * sizeof(int)), ns = 0; u8 *pick = xcalloc(ntests + nd + 1, 1);
            for (int i = 0; i < nd; i++) { int nt = ds[i]->kind == D_TEST && !test_of_sym[ds[i]->sym] ? add_test(ds[i]->sym) : -1; int m = select_tests(ds[i]->sym, nt);
                for (int q = 0; q < m; q++) if (!pick[sel_buf[q]]) { pick[sel_buf[q]] = 1; sel[ns++] = sel_buf[q]; } }
            a = now(); t[T_SEL] = a - b;
            int nf = 0; for (int i = 0; i < ns; i++) { Test *tt = &tests[sel[i]]; int was = tt->ok || !tt->trace; run_test(sel[i]); if (!tt->ok && was) nf++; }
            b = now(); t[T_RUN] = b - a; sel_total += ns; full_total += ntests;
            int np = 0, npr = 0; if (proofs) for (int i = 0; i < nd; i++) if (ds[i]->kind == D_PROVE && (!ds[i]->prev || !heq(ds[i]->prev->sh, ds[i]->sh) || nchg)) { char cex[4096]; np++; npr += prove(ds[i], cex, sizeof cex) == 1; }
            if (np) { a = now(); t[T_PROOF] = a - b; }
            t[T_EDIT] = now() - e0;
            int ebad = 0; if (check) { double c = now(); ebad = check_all(); t[T_FULL] = now() - c; bad += ebad; }
            printf("#%d %s %s: %d definitions (%d new, %d changed): expand+check %.1f codegen %.1f select %.1f (%d of %d) run %.1f us", ne, kind, sym_name[tsym], nd, nnew, nchg, t[T_HASH] * 1e6, t[T_GEN] * 1e6, t[T_SEL] * 1e6, ns, ntests, t[T_RUN] * 1e6);
            if (np) printf("; %d of %d claims proved (%.2f ms)", npr, np, t[T_PROOF] * 1e3);
            if (nrb) printf("; %d inlining callers to rebuild", nrb); if (nf) printf("; %d newly failing", nf);
            if (check) printf("; full rerun %.1f us %s", t[T_FULL] * 1e6, ebad ? "UNSOUND" : "agrees");
            printf("\n"); for (int k = 0; k < NT; k++) if (k != T_PROOF || t[k] > 0) ts[k][nts[k]++] = t[k];
            free(sel); free(pick); free(ds); pack_flush(); continue;
        }
        Def *d = parse_def(x); Def *old = defs[d->sym];
        int ok = !(old && old->kind != d->kind); if (!ok) err = "an edit cannot change a definition's kind";
        if (ok) ok = put_def(d, 1);
        a = now(); t[T_HASH] = a - b;
        if (!ok) { nrej++; printf("#%d %s: rejected (%s); store unchanged\n", ne, sym_name[d->sym], err); continue; }
        int fix = d->fix != 0, fn = d->kind == D_FN && !fix, tst = d->kind == D_TEST, rec = d->kind == D_REC;
        u64 miss0 = cache_misses; int nrb = ndirty;
        if (fn) code_for(d, 0); if (fn || tst) code_for(d, 1);
        if (rec) for (int i = 0; i < nrdeps[d->sym]; i++) { Def *u = defs[rdeps[d->sym][i]]; /* field offsets live in the users' code */
            if (u->kind == D_FN || u->kind == D_TEST) { code_for(u, 1); slots[1][u->sym] = (u64)u->code[1]; } }
        if (fn || rec) reinline(d->sym); /* inlined bodies live in the inliners' production code, rebuilt before it next runs */
        nrb = ndirty - nrb;
        b = now(); t[T_GEN] = b - a;
        if (fn || fix) slots[0][d->sym] = (u64)d->code[0]; if (fn || tst || fix) slots[1][d->sym] = (u64)d->code[1];
        a = now(); t[T_PATCH] = a - b;
        int nt = -1; if (tst && !test_of_sym[d->sym]) nt = add_test(d->sym);
        int nsel = fn || tst || rec || fix ? select_tests(d->sym, nt) : 0, nsel0 = nsel;
        const char *how = ""; char extra[4200] = "";
        /* a fixture edit: the selected tests are stale only through the fixture (the invariant above), so one
         * whose read set misses every changed key computes the same result and reruns nowhere */
        if (fix && nsel && old && old->fix) { int nd = db_diff(old->froot, d->froot), k = 0;
            for (int i = 0; i < nsel; i++) { int ti = sel_buf[i]; if (db_reads_meet(ti)) sel_buf[k++] = ti; else { Test *tt = &tests[ti]; int j = trace_has(tt, d->sym); if (j >= 0) tt->trace_sh[j] = d->sh; } }
            snprintf(extra, sizeof extra, "%d keys changed, %d of %d read one", nd, k, nsel); how = " data diff:"; nsel = k; nsel0 = k;
            if (old->froot != d->froot) { db_release(old->froot); old->froot = 0; } }
        b = now(); t[T_SEL] = b - a;
        double R = 0; for (int i = 0; i < nsel; i++) R += tests[sel_buf[i]].secs;
        int csz = nsel && fn && old && proofs ? closure(d->sym) : 0;
        double pc = serial ? proof_cost() : proof_cost_for(csz), pw = (pc_wins + 1.0) / (pc_tries + 2.0);
        int bg = 0, nf = 0, nrun = 0;
        if (nsel && fn && old && proofs == 1 && (serial ? pw * R <= pc : R <= pc)) { nskip++; how = " proof skipped"; snprintf(extra, sizeof extra, serial ? "(reruns %.1f us x p %.2f <= proof %.1f us)" : "(reruns %.1f us <= predicted proof %.1f us)", R * 1e6, serial ? pw : pc * 1e6, pc * 1e6); }
        else if (nsel && fn && old && proofs) {
            ntry++; char cex[4096] = ""; int r;
            if (serial) { r = prove_equiv(old, d, cex, sizeof cex, proofs == 1 ? R : 0); a = now(); t[T_PROOF] = a - b; b = a; }
            else { /* reruns here, the proof on its thread; the first to finish decides */
                bg = 1; pj_start(old, d, proofs == 1 ? R : 0);
                for (; nrun < nsel && !(__atomic_load_n(&pj_done, __ATOMIC_ACQUIRE) && pj_r == 1); nrun++) { Test *tt = &tests[sel_buf[nrun]]; int was = tt->ok || !tt->trace; run_test(sel_buf[nrun]); if (!tt->ok && was) nf++; }
                r = pj_wait(nrun == nsel && proofs == 1); a = now(); t[T_RUN] = a - b; t[T_PROOF] = pj_secs; b = a; memcpy(cex, pj_cex, sizeof cex); }
            tproof += t[T_PROOF];
            pc_ring[pc_n % 32] = t[T_PROOF]; pc_size[pc_n % 32] = csz; pc_n++; pc_tries++; pc_wins += r == 1;
            if (r == 1) { for (int i = nrun; i < nsel; i++) extend_trace(sel_buf[i], d->sym); ncut += nrun < nsel; saved += bg ? 0 : R; how = bg ? nrun < nsel ? " proved equal first" : " reruns finished first" : " proved equal, reran none";
                if (bg) { double s = 0; for (int i = nrun; i < nsel; i++) s += tests[sel_buf[i]].secs; saved += s; snprintf(extra, sizeof extra, "(reran %d of %d)", nrun, nsel); } nsel = bg ? nrun : 0; }
            else { wasted += t[T_PROOF]; how = r == 0 ? " differs" : r == -1 ? " outside fragment" : proofs == 1 && (bg ? nrun == nsel : t[T_PROOF] >= R) ? (bg ? " reruns finished first" : " over deadline") : " unknown"; nlate += proofs == 1 && r == -2; }
            if (r == 0) snprintf(extra, sizeof extra, "%s", cex);
            if (proofs == 1) snprintf(extra + strlen(extra), sizeof extra - strlen(extra), " (deadline %.1f us)", R * 1e6);
        }
        if (!bg) { for (int i = 0; i < nsel; i++) { Test *tt = &tests[sel_buf[i]]; int was = tt->ok || !tt->trace; run_test(sel_buf[i]); if (!tt->ok && was) nf++; }
            a = now(); t[T_RUN] = a - b; }
        sel_total += nsel; full_total += ntests;
        if (d->kind == D_PROVE && proofs) { char cex[4096] = ""; int r = prove(d, cex, sizeof cex); a = now(); t[T_PROOF] = a - b; b = a;
            how = r == 1 ? " claim proved" : r == 0 ? " claim REFUTED" : r == -1 ? " claim outside fragment" : " claim unknown"; snprintf(extra, sizeof extra, "%s", cex); }
        t[T_EDIT] = now() - e0;
        int ebad = 0; if (check) { double c = now(); ebad = check_all(); t[T_FULL] = now() - c; bad += ebad; }
        printf("#%d %s%s: parse %.1f hash %.1f codegen %.1f%s patch %.2f select %.1f (%d of %d) run %.1f us",
               ne, old ? "" : "new ", sym_name[d->sym], t[T_PARSE] * 1e6, t[T_HASH] * 1e6, t[T_GEN] * 1e6, cache_misses == miss0 && (fn || tst) ? " (cached)" : "",
               t[T_PATCH] * 1e6, t[T_SEL] * 1e6, nsel0, ntests, t[T_RUN] * 1e6);
        if (*how && fix) printf(";%s %s", how, extra); else if (*how) printf(";%s %s (%.2f ms)", how, extra, t[T_PROOF] * 1e3);
        if (nrb) printf("; %d inlining callers to rebuild", nrb);
        if (nf) printf("; %d newly failing", nf);
        if (check) printf("; full rerun %.1f us %s", t[T_FULL] * 1e6, ebad ? "UNSOUND" : "agrees");
        printf("\n");
        for (int k = 0; k < NT; k++) if (k != T_PROOF || t[k] > 0) ts[k][nts[k]++] = t[k];
        pack_flush();
    }
    printf("%d edits (%d rejected): reran %d tests where a full rerun would run %d; %d of %d equivalence proofs cut off reruns",
           ne, nrej, sel_total, full_total, ncut, ntry);
    if (proofs) printf(" (%d skipped by the cost model, %d unknown or over deadline); proofs %.1f ms, of which failed %.1f ms; reruns avoided %.1f ms",
                       nskip, nlate, tproof * 1e3, wasted * 1e3, saved * 1e3);
    if (check) printf("; selection %s", bad ? "UNSOUND" : "sound on every edit");
    printf("\nmedian/mean us:");
    for (int k = 0; k < NT; k++) { if (!nts[k]) continue; qsort(ts[k], nts[k], sizeof(double), dcmp); double s = 0; for (int i = 0; i < nts[k]; i++) s += ts[k][i];
        printf(" %s %.1f/%.1f", tnames[k], ts[k][nts[k] / 2] * 1e6, s / nts[k] * 1e6); }
    printf("\n");
    return bad != 0;
}
