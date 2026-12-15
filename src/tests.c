/* ------------------------------------------------------------ tests with exact traces */
typedef struct { int sym; i64 result; int ok; int *trace; H *trace_sh; int ntrace; double secs; } Test; /* secs: the last traced run, the price of rerunning it */
static Test *tests; static int ntests, captests;
static int *test_of_sym; /* sym -> test index + 1 */
static int **rtest; static int *nrtest, *caprtest; /* sym -> tests whose trace contains it */
static u64 trace_bytes_scanned;
static void rtest_add(int s, int t) {
    if (!rtest) { rtest = xcalloc(MAXSYM, sizeof(int *)); nrtest = xcalloc(MAXSYM, sizeof(int)); caprtest = xcalloc(MAXSYM, sizeof(int)); test_of_sym = xcalloc(MAXSYM, sizeof(int)); }
    if (nrtest[s] == caprtest[s]) { caprtest[s] = caprtest[s] ? caprtest[s] * 2 : 4; rtest[s] = realloc(rtest[s], caprtest[s] * sizeof(int)); }
    rtest[s][nrtest[s]++] = t;
}
static int trace_has(Test *t, int s) { int lo = 0, hi = t->ntrace - 1; while (lo <= hi) { int m = (lo + hi) / 2; if (t->trace[m] == s) return m; if (t->trace[m] < s) lo = m + 1; else hi = m - 1; } return -1; }
typedef i64 (*fn0)(void);
/* static call closure of a definition: every definition a run of it could execute.  Executed
 * definitions are a subset, so the trace table only needs clearing and scanning there; cost is
 * O(closure), independent of how many symbols the program has. */
static u32 *tc_mark, tc_epoch; static int *tc_stack, *tc_out, *tc_hit;
static int closure(int root) {
    if (!tc_mark) { tc_mark = xcalloc(MAXSYM, 4); tc_stack = xmalloc(MAXSYM * sizeof(int)); tc_out = xmalloc(MAXSYM * sizeof(int)); tc_hit = xmalloc(MAXSYM * sizeof(int)); }
    if (++tc_epoch == 0) { memset(tc_mark, 0, MAXSYM * 4); tc_epoch = 1; }
    int sp = 0, n = 0; tc_stack[sp++] = root; tc_mark[root] = tc_epoch;
    while (sp) { int s = tc_stack[--sp]; tc_out[n++] = s; Def *d = defs[s];
        for (int i = 0; i < d->ncallees; i++) { int c = d->callees[i]; if (tc_mark[c] != tc_epoch) { tc_mark[c] = tc_epoch; tc_stack[sp++] = c; } } }
    return n;
}
static int icmp(const void *a, const void *b) { int x = *(int *)a, y = *(int *)b; return (x > y) - (x < y); }
/* run test t traced; executed definitions go to tc_hit[0..*nhit), sorted */
static int prod_tests; /* PURE_TEST_PROD=1: tests run production code (inlined, owned, reclaiming) to check it against the traced results; no traces, nothing recorded */
static i64 exec_traced(Test *t, int *nhit) {
    volatile u8 *tr = (u8 *)TRACE; int n = closure(t->sym);
    for (int i = 0; i < n; i++) tr[tc_out[i]] = 0;
    arena_reset(); db_rlog_reset(); dbw_reset(); blob_reset(); i64 r = ((fn0)defs[t->sym]->code[prod_tests ? 0 : 1])();
    int h = 0; for (int i = 0; i < n; i++) if (tr[tc_out[i]]) tc_hit[h++] = tc_out[i];
    trace_bytes_scanned += n; qsort(tc_hit, h, sizeof(int), icmp); *nhit = h; return r;
}
/* PURE_EXEC_TRACE=FILE (tools/replay.py): the definitions a `pure query` form executed, or a `pure load` row function can
 * reach, each with its shallow hash, appended as "X HASH NAME" lines (a generated name may hold spaces).  The rule `pure test` selects by holds for any run:
 * with the same inputs, a run whose executed definitions all keep their shallow hashes gives the same result (calls
 * resolve statically by name).  Records and contracts are not traced: their caller compares every one (pure merkle). */
static void exec_note(int *syms, int n) {
    const char *p = getenv("PURE_EXEC_TRACE"); if (!p || !*p) return;
    Buf b = { 0 }; for (int i = 0; i < n; i++) { Def *d = defs[syms[i]]; if (!d) continue; bprintf(&b, "X %016llx%016llx %s\n", (unsigned long long)d->sh.a, (unsigned long long)d->sh.b, sym_name[d->sym]); }
    int fd = open(p, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (fd >= 0) { if (write(fd, b.p, b.n) != (ssize_t)b.n) {} close(fd); } free(b.p);
}
static i64 run_test(int ti) {
    Test *t = &tests[ti]; int n; double t0 = now(); i64 r = exec_traced(t, &n); t->secs = now() - t0;
    int *tr = xmalloc(n * sizeof(int) + 1); H *sh = xmalloc(n * sizeof(H) + 1);
    for (int k = 0; k < n; k++) { int s = tc_hit[k]; tr[k] = s; sh[k] = defs[s]->sh;
        /* rtest already lists ti for anything in the previous trace */
        if (trace_has(t, s) >= 0) continue;
        int dup = 0; for (int q = 0; q < nrtest[s]; q++) if (rtest[s][q] == ti) { dup = 1; break; }
        if (!dup) rtest_add(s, ti); }
    free(t->trace); free(t->trace_sh); t->trace = tr; t->trace_sh = sh; t->ntrace = n;
    t->result = r; t->ok = r != 0; db_reads_save(ti); return r;
}
static int add_test(int sym) {
    if (ntests == captests) { captests = captests ? captests * 2 : 256; tests = realloc(tests, captests * sizeof(Test)); }
    memset(&tests[ntests], 0, sizeof(Test)); tests[ntests].sym = sym;
    if (!rtest) rtest_add(0, 0), nrtest[0] = 0;
    test_of_sym[sym] = ntests + 1; return ntests++;
}
/* Test results across processes ($PURE_CACHE/tests).  A test is a pure function of the code it can execute, and
 * its Merkle hash names exactly that code (its body and, transitively, every definition and record it reaches),
 * so a result recorded under the hash of the test and the compiler (PURE_BUILD_ID) is the result a rerun would
 * give, with the same trace.  `pure test` and a session's first run then rerun only tests whose closure changed
 * since any earlier run, as an edit in a session does.  A test that read a fixture database is not recorded: a
 * fixture's hash is its content, but the read set would have to be stored too.  The trace is stored as a bit per
 * member of the test's static closure, in closure() order: equal Merkle hashes mean equal bodies calling equal
 * callees in the same order, so the walk visits corresponding definitions (symbol ids differ between processes,
 * and a renamed callee with the same body has the same hash).  Each restored entry takes the current definition's
 * shallow hash, which is the one a rerun would record. */
static u8 *tcx_buf; static size_t tcx_n; static u32 *tcx_tab; static u32 tcx_cap; static Buf tcx_new; static int tcx_open, tcx_on; static u64 tcx_hits;
static H tcx_key(Test *t) { Def *d = defs[t->sym]; merkle(d); u8 b[25]; memcpy(b, &d->mk, 16); u64 bid = PURE_BUILD_ID; memcpy(b + 16, &bid, 8); b[24] = 'T'; return hbytes(b, 25); }
/* record: key 16, result 8, secs 8, closure size 4, bitset bytes 4, bitset */
static void tcx_index(size_t at) { H k; memcpy(&k, tcx_buf + at, 16); u32 i = (u32)k.a & (tcx_cap - 1); while (tcx_tab[i]) i = (i + 1) & (tcx_cap - 1); tcx_tab[i] = (u32)at + 1; }
static void tcx_load(void) {
    tcx_open = 1; if (!pack_on || getenv("PURE_TEST_CACHE")) return; tcx_on = 1; /* PURE_TEST_CACHE=off (any value): rerun everything */
    char p[1100]; pack_path(p, "tests"); int fd = open(p, O_RDONLY); struct stat st;
    if (fd >= 0 && !fstat(fd, &st) && st.st_size > 0 && st.st_size < (1L << 31)) { flock(fd, LOCK_SH); tcx_buf = xmalloc(st.st_size); ssize_t r = read(fd, tcx_buf, st.st_size); flock(fd, LOCK_UN); tcx_n = r > 0 ? r : 0; }
    if (fd >= 0) close(fd);
    size_t nrec = 0; for (size_t at = 0; at + 40 <= tcx_n; nrec++) { u32 nb; memcpy(&nb, tcx_buf + at + 36, 4); if (at + 40 + nb > tcx_n) break; at += 40 + nb; }
    tcx_cap = 1024; while (tcx_cap < 2 * nrec) tcx_cap *= 2; tcx_tab = xcalloc(tcx_cap, 4);
    for (size_t at = 0, k = 0; k < nrec; k++) { u32 nb; memcpy(&nb, tcx_buf + at + 36, 4); tcx_index(at); at += 40 + nb; }
}
static int tcx_restore(int ti) {
    if (!tcx_open) tcx_load(); if (!tcx_on) return 0;
    Test *t = &tests[ti]; H k = tcx_key(t); u32 at = 0;
    for (u32 i = (u32)k.a & (tcx_cap - 1); tcx_tab[i]; i = (i + 1) & (tcx_cap - 1)) if (!memcmp(tcx_buf + tcx_tab[i] - 1, &k, 16)) at = tcx_tab[i]; /* the last record of a key wins */
    if (!at) return 0; const u8 *r = tcx_buf + at - 1; u32 nc, nb; memcpy(&nc, r + 32, 4); memcpy(&nb, r + 36, 4);
    int n = closure(t->sym); if ((u32)n != nc || nb != (nc + 7) / 8) return 0;
    int m = 0; for (int j = 0; j < n; j++) m += r[40 + j / 8] >> (j & 7) & 1;
    int *tr = xmalloc(m * sizeof(int) + 1); H *sh = xmalloc(m * sizeof(H) + 1); m = 0;
    for (int j = 0; j < n; j++) if (r[40 + j / 8] >> (j & 7) & 1) tr[m++] = tc_out[j];
    qsort(tr, m, sizeof(int), icmp); for (int j = 0; j < m; j++) { sh[j] = defs[tr[j]]->sh; rtest_add(tr[j], ti); }
    free(t->trace); free(t->trace_sh); t->trace = tr; t->trace_sh = sh; t->ntrace = m;
    memcpy(&t->result, r + 16, 8); memcpy(&t->secs, r + 24, 8); t->ok = t->result != 0; db_rlog_reset(); db_reads_save(ti); tcx_hits++; pack_mark('T', &k); return 1;
}
static void tcx_put(int ti) {
    if (!tcx_open) tcx_load(); if (!tcx_on) return; Test *t = &tests[ti];
    /* a database a test reads is one it built (db-empty, commits) or a fixture: only a fixture's data is not in the key,
     * and only a fixture edit consults read sets (src/session.c), so a test is kept unless it executed a fixture */
    for (int j = 0; j < t->ntrace; j++) if (defs[t->trace[j]]->fix) return;
    H k = tcx_key(t); u32 n = closure(t->sym), nb = (n + 7) / 8; pack_mark('T', &k);
    bput(&tcx_new, &k, 16); bput(&tcx_new, &t->result, 8); bput(&tcx_new, &t->secs, 8); bput(&tcx_new, &n, 4); bput(&tcx_new, &nb, 4);
    u8 *bits = xcalloc(nb + 1, 1); for (u32 j = 0; j < n; j++) if (trace_has(t, tc_out[j]) >= 0) bits[j / 8] |= 1 << (j & 7);
    bput(&tcx_new, bits, nb); free(bits);
}
static void tcx_flush(void) { /* append what this process ran; past 256 MB the file starts over with only that */
    if (!tcx_on || !tcx_new.n) return; char p[1100]; pack_path(p, "tests");
    int fd = open(p, O_WRONLY | O_CREAT | O_APPEND, 0644); if (fd < 0) return; flock(fd, LOCK_EX); struct stat st;
    if (!fstat(fd, &st) && st.st_size > (256L << 20)) { if (ftruncate(fd, 0)) {} }
    if (write(fd, tcx_new.p, tcx_new.n) != (ssize_t)tcx_new.n) {} flock(fd, LOCK_UN); close(fd); tcx_new.n = 0;
}
/* a test's result: recorded, or run (and recorded) */
static void run_or_restore(int ti) { if (prod_tests) { run_test(ti); return; } if (!tcx_restore(ti)) { run_test(ti); tcx_put(ti); } }
/* the selection rule: a test may change only if a definition it executed changed */
static int stale(Test *t) {
    for (int k = 0; k < t->ntrace; k++) { Def *d = defs[t->trace[k]]; if (!d || !heq(d->sh, t->trace_sh[k])) return 1; }
    return 0;
}

