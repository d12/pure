/* Scale mode: build a large generated program cold and warm, run every test with traces, then apply
 * single-definition edits one at a time and time each phase. Every CHECK-th edit is checked for
 * selection soundness against a full rerun. Includes the compiler as a unity build, so it measures
 * exactly the code in src/ without changing it.
 * usage: build/bench/scale FILE.pure FILE.edits [CHECK=10] */
#define main pure_main
#include "../src/pure.c"
#undef main
static int cmpd(const void *a, const void *b) { double x = *(double *)a, y = *(double *)b; return x < y ? -1 : x > y; }
static void stats(const char *name, double *v, int n) {
    double s = 0; for (int i = 0; i < n; i++) s += v[i]; qsort(v, n, sizeof *v, cmpd);
    printf("  %-22s median %9.4f ms   mean %9.4f   p90 %9.4f   max %9.4f\n", name, v[n / 2] * 1e3, s / n * 1e3, v[n * 9 / 10] * 1e3, v[n - 1] * 1e3);
}
static void remerkle(int s, u8 *seen) { if (seen[s]) return; seen[s] = 1; merkle(defs[s]); for (int i = 0; i < nrdeps[s]; i++) remerkle(rdeps[s][i], seen); }
int main(int argc, char **argv) {
    if (argc < 3) die("usage: scale FILE.pure FILE.edits [CHECK]");
    int check = argc > 3 ? atoi(argv[3]) : 10;
    sym_init(); runtime_init();
    double t = now(); size_t n; char *src = read_file(argv[1], &n); double tread = now() - t;
    t = now(); load_text(src, n); double tload = now() - t;
    int nfn = 0; for (int i = 0; i < nall; i++) nfn += defs[all_syms[i]]->kind == D_FN;
    printf("%s: %d bytes, %d definitions (%d functions)\n", argv[1], (int)n, nall, nfn);
    printf("read file %.1f ms; parse + check + hash %.1f ms (%.2f us/def)\n", tread * 1e3, tload * 1e3, tload * 1e6 / nall);
    double tc0, tc1; int b0 = compile_all(0, &tc0), b1 = compile_all(1, &tc1);
    printf("cold compile: production %.1f ms (%d bytes), traced %.1f ms (%d bytes); %.2f us/def\n", tc0 * 1e3, b0, tc1 * 1e3, b1, (tc0 + tc1) * 1e6 / (2 * nall));
    u64 h0 = cache_hits; double tw0, tw1; compile_all(0, &tw0); compile_all(1, &tw1);
    printf("warm compile (in-process code cache, %llu hits): production %.1f ms, traced %.1f ms\n", (unsigned long long)(cache_hits - h0), tw0 * 1e3, tw1 * 1e3);
    register_tests(); t = now(); for (int i = 0; i < ntests; i++) run_test(i); double trun = now() - t;
    double tsum = 0; for (int i = 0; i < ntests; i++) tsum += tests[i].ntrace;
    printf("run all %d tests: %.1f ms (%.1f us/test, mean trace %.0f defs, %.0f MB of trace table scanned)\n", ntests, trun * 1e3, trun * 1e6 / ntests, tsum / ntests, trace_bytes_scanned / 1e6);
    t = now(); for (int i = 0; i < ntests; i++) run_test(i); double trerun = now() - t;
    t = now(); for (int i = 0; i < ntests; i++) { Test *q = &tests[i]; arena_reset(); ((fn0)defs[q->sym]->code[0])(); } double tprod = now() - t;
    printf("rerun all tests with traces: %.1f ms; untraced production code: %.1f ms\n", trerun * 1e3, tprod * 1e3);
    t = now(); load_text(src, n); double treload = now() - t; compile_all(0, &tw0); compile_all(1, &tw1);
    printf("re-read whole program into the live store: %.1f ms, then relink from the code cache %.1f ms\n", treload * 1e3, (tw0 + tw1) * 1e3);
    size_t en; char *es = read_file(argv[2], &en);
    enum { PARSE, PUT, HASH, CODEGEN, SELECT, RUN, TOTAL, NPH };
    static const char *phn[NPH] = { "parse", "put_def (checks)", "re-hash dependents", "codegen + patch", "select", "run selected", "total" };
    double *ph[NPH]; for (int i = 0; i < NPH; i++) ph[i] = xcalloc(100000, sizeof(double));
    int ne = 0, nsel = 0, nchecked = 0, missed = 0, nrehash = 0; u8 *seen = xcalloc(MAXSYM, 1); i64 *before = xcalloc(ntests, sizeof(i64)); int *sel = xcalloc(ntests, sizeof(int));
    const char *p = es, *end = es + en;
    while (p < end) {
        const char *nl = memchr(p, '\n', end - p); if (!nl) nl = end; if (nl == p) { p++; continue; }
        if (check && ne % check == 0) for (int i = 0; i < ntests; i++) before[i] = tests[i].result;
        double t0 = now(); rp = p; rend = nl; Def *d = parse_def(readx());
        double t1 = now(); if (!put_def(d, 1)) die("edit rejected: %s", err);
        double t2 = now(); memset(seen, 0, nsym); remerkle(d->sym, seen);
        double t3 = now(); compile_def(d, 0); compile_def(d, 1); reinline(d->sym);
        double t4 = now(); int k = 0; int s = d->sym;
        for (int i = 0; rtest && i < nrtest[s]; i++) if (stale(&tests[rtest[s][i]])) sel[k++] = rtest[s][i];
        double t5 = now(); for (int i = 0; i < k; i++) run_test(sel[i]);
        double t6 = now();
        double v[NPH] = { t1 - t0, t2 - t1, t3 - t2, t4 - t3, t5 - t4, t6 - t5, t6 - t0 };
        for (int i = 0; i < NPH; i++) ph[i][ne] = v[i];
        for (int i = 0; i < nsym; i++) nrehash += seen[i];
        nsel += k;
        if (check && ne % check == 0) { /* soundness: a full rerun may change only selected tests */
            u8 *issel = xcalloc(ntests, 1); for (int i = 0; i < k; i++) issel[sel[i]] = 1;
            for (int i = 0; i < ntests; i++) { if (issel[i]) continue; i64 r = before[i]; run_test(i); if (tests[i].result != r) missed++; }
            nchecked++; free(issel);
        }
        ne++; p = nl + 1;
    }
    printf("%d single-definition edits: mean %.1f tests selected, %.0f definitions re-hashed; soundness checked on %d edits against a full rerun: %d missed tests\n",
           ne, (double)nsel / ne, (double)nrehash / ne, nchecked, missed);
    for (int i = 0; i < NPH; i++) stats(phn[i], ph[i], ne);
    return missed != 0;
}
