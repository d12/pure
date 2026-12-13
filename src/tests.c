/* ------------------------------------------------------------ tests with exact traces */
typedef struct { int sym; i64 result; int ok; int *trace; H *trace_sh; int ntrace; } Test;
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
static i64 run_test(int ti) {
    Test *t = &tests[ti]; Def *d = defs[t->sym];
    volatile u8 *tr = (u8 *)TRACE; memset((void *)tr, 0, nsym); arena_reset();
    i64 r = ((fn0)d->code[1])();
    free(t->trace); free(t->trace_sh); int n = 0;
    const u64 *w = (const u64 *)TRACE; int nw = (nsym + 7) / 8; trace_bytes_scanned += nw * 8;
    for (int i = 0; i < nw; i++) if (w[i]) for (int j = 0; j < 8; j++) if (tr[i * 8 + j]) n++;
    t->trace = xmalloc(n * sizeof(int) + 1); t->trace_sh = xmalloc(n * sizeof(H) + 1); t->ntrace = 0;
    for (int i = 0; i < nw; i++) if (w[i]) for (int j = 0; j < 8; j++) if (tr[i * 8 + j]) {
        int s = i * 8 + j; int k = t->ntrace++; t->trace[k] = s; t->trace_sh[k] = defs[s]->sh;
        int dup = 0; for (int q = 0; q < nrtest[s]; q++) if (rtest[s][q] == ti) { dup = 1; break; }
        if (!dup) rtest_add(s, ti); }
    t->result = r; t->ok = r != 0; return r;
}
static int add_test(int sym) {
    if (ntests == captests) { captests = captests ? captests * 2 : 256; tests = realloc(tests, captests * sizeof(Test)); }
    memset(&tests[ntests], 0, sizeof(Test)); tests[ntests].sym = sym;
    if (!rtest) rtest_add(0, 0), nrtest[0] = 0;
    test_of_sym[sym] = ntests + 1; return ntests++;
}
/* the selection rule: a test may change only if a definition it executed changed */
static int stale(Test *t) {
    for (int k = 0; k < t->ntrace; k++) { Def *d = defs[t->trace[k]]; if (!d || !heq(d->sh, t->trace_sh[k])) return 1; }
    return 0;
}

