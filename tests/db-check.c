/* src/db.c on N keys (default 1M): put, get, delete and range scans against a reference, structure
 * invariants, value semantics of old roots, and that commit/release frees every node it kept.
 * usage: make db-check  (or build/db-check [N]) */
#define main pure_main
#include "../src/pure.c"
#undef main
static i64 *K, *V; static int N;
static i64 mkblock(const char *s) { i64 n = strlen(s); i64 *p = xmalloc(8 + n + 1); p[0] = n; memcpy(p + 1, s, n); return (i64)p; }
static i64 ablock(i64 b) { i64 n = *(i64 *)b; i64 *p = db_alloc(8 + n); memcpy(p, (void *)b, 8 + n); return (i64)p; } /* arena copy */
static int beq(i64 a, i64 b) { return a && b && !kcmp(a, b); }
static int cmpk(const void *a, const void *b) { return kcmp(*(i64 *)a, *(i64 *)b); }
static u64 rng = 88172645463325252ULL;
static u64 rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static void shuffle(int *a, int n) { for (int i = n - 1; i > 0; i--) { int j = rnd() % (i + 1), t = a[i]; a[i] = a[j]; a[j] = t; } }
static int fails;
#define CHECK(c, ...) do { if (!(c)) { if (fails++ < 10) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); putchar('\n'); } } } while (0)
/* every node but the root holds DB_B/2..DB_B entries, keys ascend, separators are child minima, counts add up, leaves share one depth */
static i64 dinv(DN *x, int root, int depth, int *leafdepth, i64 *prev) {
    CHECK(x->n >= (root ? 1 : DB_B / 2) && x->n <= DB_B, "node size %d", x->n);
    if (x->leaf) { if (*leafdepth < 0) *leafdepth = depth; CHECK(*leafdepth == depth, "leaf depth");
        for (int i = 0; i < x->n; i++) { i64 k = key_copy(dk(x, i)); CHECK(!*prev || kcmp(*prev, k) < 0, "order"); *prev = k; }
        CHECK(x->cnt == x->n, "leaf count"); return x->n; }
    i64 c = 0; for (int i = 0; i < x->n; i++) { DN *ch = (DN *)DV(x, i); CHECK(!kcmp(DK(x, i), dk(ch, 0)), "separator"); c += dinv(ch, 0, depth + 1, leafdepth, prev); }
    CHECK(c == x->cnt, "count"); return c;
}
static int height(i64 d) { int h = 0; for (DN *x = (DN *)d; x; x = x->leaf ? NULL : (DN *)DV(x, 0)) h++; return h; }
static void check_tree(i64 d, i64 want) { if (!d) { CHECK(want == 0, "empty"); return; } int ld = -1; i64 prev = 0; CHECK(dinv((DN *)d, 1, 0, &ld, &prev) == want, "size"); }
static i64 wu0(i64 d, i64 k) { int full = db_wlog_full, n = db_wlog_n; i64 v = dbl_get(d, k, 0), w = db_get(d, k, 0); db_wlog_n = n; db_wlog_full = full; return v && w ? beq(v, w) : v == w; }
int main(int argc, char **argv) {
    N = argc > 1 ? atoi(argv[1]) : 1000000; int B = 1000; /* puts per committed transaction */
    sym_init(); runtime_init(); db_init();
    K = xmalloc(N * sizeof(i64)); V = xmalloc(N * sizeof(i64)); int *ord = xmalloc(N * sizeof(int));
    char s[64]; for (int i = 0; i < N; i++) { snprintf(s, sizeof s, "user/%08x", (unsigned)i * 2654435761u); /* a bijection: distinct, scattered keys */ K[i] = mkblock(s); snprintf(s, sizeof s, "v%d", i); V[i] = mkblock(s); ord[i] = i; }
    i64 *sk = xmalloc(N * sizeof(i64)); memcpy(sk, K, N * sizeof(i64)); qsort(sk, N, sizeof(i64), cmpk); /* the reference order */
    printf("db-check: %d keys, nodes of up to %d entries, %d puts per committed transaction\n", N, DB_B, B);

    /* one transaction: every put in the arena, nothing committed */
    shuffle(ord, N); arena_reset(); double t = now(); i64 d = 0;
    for (int i = 0; i < N; i++) d = db_put(d, K[ord[i]], V[ord[i]]);
    double tput1 = now() - t; size_t arena_used = arena_ctl[0] - (u64)arena_base;
    check_tree(d, N); CHECK(db_count(d) == N, "count");
    printf("put %d random keys, one transaction in the arena: %.0f ms (%.0f ns/put), %.0f MB of arena, height %d\n", N, tput1 * 1e3, tput1 * 1e9 / N, arena_used / 1e6, height(d));

    /* committed transactions: B puts in the arena, then keep the new root and release the old */
    shuffle(ord, N); i64 root = 0; t = now(); double tkeep = 0;
    for (int i = 0; i < N; i += B) {
        arena_reset(); i64 x = root;
        for (int j = i; j < i + B && j < N; j++) x = db_put(x, ablock(K[ord[j]]), ablock(V[ord[j]]));
        double t1 = now(); i64 kept = db_keep(x); db_release(root); root = kept; tkeep += now() - t1;
    }
    double tput2 = now() - t; arena_reset();
    check_tree(root, N);
    printf("put %d random keys in committed transactions of %d: %.0f ms (%.0f ns/put, of which commit %.0f ns); %llu nodes kept, %llu freed\n",
           N, B, tput2 * 1e3, tput2 * 1e9 / N, tkeep * 1e9 / N, (unsigned long long)db_nodes_kept, (unsigned long long)db_nodes_freed);

    /* get: every key, in random order, and as many absent keys */
    shuffle(ord, N); t = now(); i64 miss = mkblock("-");
    for (int i = 0; i < N; i++) CHECK(beq(db_get(root, K[ord[i]], miss), V[ord[i]]), "get %d", ord[i]);
    double tget = now() - t; i64 *ab = xmalloc(N * sizeof(i64));
    for (int i = 0; i < N; i++) { snprintf(s, sizeof s, "user/%08x!", (unsigned)i); ab[i] = mkblock(s); }
    t = now(); for (int i = 0; i < N; i++) CHECK(db_get(root, ab[i], miss) == miss, "absent"); double tabs = now() - t;
    printf("get %d present keys: %.0f ms (%.0f ns/get); %d absent: %.0f ms (%.0f ns/get)\n", N, tget * 1e3, tget * 1e9 / N, N, tabs * 1e3, tabs * 1e9 / N);

    /* range: a full ordered scan by seek(successor), then 10000 scans of 100 keys from random starts */
    i64 succ = (i64)xmalloc(8 + 64); t = now(); int n = 0; i64 k = db_seek(root, mkblock(""), 0);
    while (k) { CHECK(n < N && !kcmp(k, sk[n]), "scan order at %d", n); n++; i64 l = *(i64 *)k; *(i64 *)succ = l + 1; memcpy((u8 *)succ + 8, (u8 *)k + 8, l); ((u8 *)succ)[8 + l] = 0; k = db_seek(root, succ, 0); }
    double tscan = now() - t; CHECK(n == N, "scan saw %d", n);
    t = now(); for (int r = 0; r < 10000; r++) { int a = rnd() % N; i64 q = db_seek(root, sk[a], 0);
        for (int j = 0; j < 100 && q; j++) { CHECK(!kcmp(q, sk[a + j]), "range"); i64 l = *(i64 *)q; *(i64 *)succ = l + 1; memcpy((u8 *)succ + 8, (u8 *)q + 8, l); ((u8 *)succ)[8 + l] = 0; q = db_seek(root, succ, 0); } }
    double trange = now() - t;
    printf("range: full ordered scan of %d keys %.0f ms (%.0f ns/key); 10000 scans of 100 keys %.0f ms (%.0f ns/key)\n", n, tscan * 1e3, tscan * 1e9 / n, trange * 1e3, trange * 1e9 / 1e6);
    /* next/prev/rank/nth against the sorted reference: every key's neighbours and rank, a full scan each way */
    t = now(); for (int i = 0; i < N; i++) { i64 k = sk[i];
        CHECK(db_rank(root, k) == i, "rank %d", i); CHECK(db_nth(root, i, 0) == db_seek(root, k, 0), "nth %d", i);
        CHECK(i + 1 < N ? !kcmp(db_next(root, k, 0), sk[i + 1]) : !db_next(root, k, 0), "next %d", i);
        CHECK(i ? !kcmp(db_prev(root, k, 0), sk[i - 1]) : !db_prev(root, k, 0), "prev %d", i);
        CHECK(db_rank(root, ab[i]) == db_rank(root, db_seek(root, ab[i], 0) ? db_seek(root, ab[i], 0) : 0) || !db_seek(root, ab[i], 0), "rank absent"); }
    double tord = now() - t; int nn = 0; t = now(); for (i64 q = db_nth(root, 0, 0); q; q = db_next(root, q, 0)) nn++; double tnext = now() - t;
    int np = 0; t = now(); for (i64 q = db_nth(root, N - 1, 0); q; q = db_prev(root, q, 0)) np++; double tprev = now() - t;
    CHECK(nn == N && np == N, "scans %d %d", nn, np); CHECK(db_nth(root, N, 0) == 0 && db_nth(root, -1, 0) == 0, "nth bounds");
    printf("ordered: rank, nth, next and prev of every key checked (%.0f ns per key for all four); scan by next %.0f ns/key, by prev %.0f ns/key\n", tord * 1e9 / N, tnext * 1e9 / N, tprev * 1e9 / N);

    /* delete: half the keys in committed transactions, keeping the full snapshot alive, then the rest */
    i64 snap = db_keep(root); shuffle(ord, N); t = now();
    for (int i = 0; i < N; i += B) { arena_reset(); i64 x = root; for (int j = i; j < i + B && j < N; j++) x = db_del(x, K[ord[j]]);
        i64 kept = db_keep(x); db_release(root); root = kept;
        if (i + B == N / 2) { double th = now() - t; check_tree(root, N - N / 2);
            for (int j = 0; j < N; j++) CHECK(j < N / 2 ? !db_get(root, K[ord[j]], 0) : beq(db_get(root, K[ord[j]], 0), V[ord[j]]), "after delete %d", j);
            printf("delete %d random keys in committed transactions: %.0f ms (%.0f ns/delete); tree checked, height %d\n", N / 2, th * 1e3, th * 1e9 / (N / 2), height(root)); t = now(); } }
    double tdel = now() - t; arena_reset();
    CHECK(root == 0, "all deleted"); printf("delete the other %d: %.0f ms; database empty: %s\n", N - N / 2, tdel * 1e3, root == 0 ? "yes" : "NO");
    /* the snapshot taken before the deletes is untouched */
    check_tree(snap, N); for (int i = 0; i < N; i += 997) CHECK(beq(db_get(snap, K[i], 0), V[i]), "snapshot");
    CHECK(db_del(snap, miss) == snap, "deleting an absent key shares the whole map");
    /* the positions a loop over an index asks for (dbn_*), from the entries kept between calls: the same as rank and nth, and
     * the read log holds each interval they depend on */
    arena_ctl[2] = 1; dbn_at(snap); db_wlog_n = db_wlog_full = db_wkn = 0; t = now(); long nq = 0, inlog = 0;
    for (int r = 0; r < 200000; r++) { if (r % 400 == 0) { arena_reset(); dbn_at(snap); db_wlog_n = db_wlog_full = 0; }
        u64 h = rnd(); int j = h % 5, i0 = rnd() % 40 - 3; i64 lo = ablock(sk[(h >> 8) % 30 * (N / 31)]), hi = ablock(sk[(h >> 8) % 30 * (N / 31) + j * 9]), rl = db_rank(snap, lo);
        if (r % 7 == 0) { *(i64 *)lo = 1 + r % 6; rl = db_rank(snap, lo); }
        if (j == 4) { ((u8 *)lo)[7 + *(i64 *)lo]++; rl = db_rank(snap, lo); }
        i64 c = dbn_count_in(snap, lo, hi), up = dbn_nth_from(snap, lo, i0), gu = wu0(snap, up), dn = dbn_nth_before(snap, lo, i0), gd = wu0(snap, dn), wu = db_nth(snap, rl + i0, 0), wd = db_nth(snap, rl - 1 - i0, 0);
        CHECK(c == db_rank(snap, hi) - rl, "count-in"); CHECK(wu ? beq(up, wu) : !*(i64 *)up, "nth-from"); CHECK(gu == 1 && gd == 1, "the row at a position"); CHECK(wd ? beq(dn, wd) : !*(i64 *)dn, "nth-before"); nq += 3;
        i64 iv[3][2] = { { kcmp(lo, hi) <= 0 ? lo : hi, kcmp(lo, hi) <= 0 ? hi : lo }, { i0 >= 0 ? lo : wu, i0 >= 0 ? wu : lo }, { i0 >= 0 ? wd : lo, i0 >= 0 ? lo : wd } };
        for (int q = 0; q < 3 && !db_wlog_full; q++) { int in = 0; for (int e = 0; e < db_wlog_n && !in; e++) { i64 a = db_wlog[2 * e], b = db_wlog[2 * e + 1];
            in = (!a || (iv[q][0] && kcmp(a, iv[q][0]) <= 0)) && (!b || (iv[q][1] && kcmp(iv[q][1], b) <= 0)); } CHECK(in, "logged interval"); inlog += in; } }
    /* a long log joined in order meets the same keys as one read through, and no other */
    long nm = 0, hit = 0; for (int r = 0; r < 200; r++) { static i64 v[600]; int n = 1 + rnd() % 300; arena_reset();
        for (int i = 0; i < n; i++) { int a = rnd() % N, b = rnd() % 3 ? a : (int)(a + rnd() % 40); if (b >= N) b = N - 1; v[2 * i] = rnd() % 900 ? ablock(sk[a]) : 0; v[2 * i + 1] = rnd() % 900 ? ablock(sk[b]) : 0; }
        static i64 u[600]; memcpy(u, v, sizeof u); int m = db_iv_join(u, n); for (int i = 1; i < m; i++) CHECK(u[2 * i - 1] && kcmp(u[2 * i - 1], u[2 * i]) < 0, "joined intervals are apart");
        for (int q = 0; q < 300; q++) { i64 k = q % 2 && v[2 * (q % n)] ? v[2 * (q % n)] : ablock(sk[rnd() % N]); int in = 0; for (int i = 0; i < n && !in; i++) in = db_wl_in(v + 2 * i, k); CHECK(db_iv_meets(u, m, k) == in, "a joined log meets the same keys"); nm++; hit += in; } }
    printf("%ld keys checked against joined logs, %ld inside\n", nm, hit);
    arena_ctl[2] = 0; printf("%ld positions read from kept entries match rank and nth, %ld intervals in the log\n", nq, inlog);
    db_release(snap);
    printf("snapshot before the deletes intact; after releasing every root: %llu nodes kept, %llu freed\n", (unsigned long long)db_nodes_kept, (unsigned long long)db_nodes_freed);
    CHECK(db_nodes_kept == db_nodes_freed, "leak");
    printf(fails ? "%d checks FAILED\n" : "all checks passed\n", fails); return fails != 0;
}
