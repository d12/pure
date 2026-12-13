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
static i64 exec_traced(Test *t, int *nhit) {
    volatile u8 *tr = (u8 *)TRACE; int n = closure(t->sym);
    for (int i = 0; i < n; i++) tr[tc_out[i]] = 0;
    arena_reset(); db_rlog_reset(); blob_reset(); i64 r = ((fn0)defs[t->sym]->code[1])();
    int h = 0; for (int i = 0; i < n; i++) if (tr[tc_out[i]]) tc_hit[h++] = tc_out[i];
    trace_bytes_scanned += n; qsort(tc_hit, h, sizeof(int), icmp); *nhit = h; return r;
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
/* the selection rule: a test may change only if a definition it executed changed */
static int stale(Test *t) {
    for (int k = 0; k < t->ntrace; k++) { Def *d = defs[t->trace[k]]; if (!d || !heq(d->sh, t->trace_sh[k])) return 1; }
    return 0;
}

