/* src/dbfile.c: the on-disk node log and db_diff, against a reference.
 *   1. N keys committed to a file in transactions of 1000 (one fdatasync each), reopened in place, every key read back.
 *   2. Crash recovery: every prefix length of a file of small commits, with and without garbage after it,
 *      and with a byte of the last commit flipped, must reopen at the last complete commit, with exactly
 *      that commit's contents, and truncate the file there.
 *   3. db_diff against the reference on heap versions, independent builds, and two mappings of one file.
 * usage: make dbfile-check  (or build/dbfile-check [N] [DIR]) */
#define main pure_main
#include "../src/pure.c"
#undef main
static int fails;
#define CHECK(c, ...) do { if (!(c)) { if (fails++ < 10) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); putchar('\n'); } } } while (0)
static u64 rng = 88172645463325252ULL;
static u64 rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static i64 mkblock(const char *s) { i64 n = strlen(s); i64 *p = xmalloc(8 + n + 1); p[0] = n; memcpy(p + 1, s, n); return (i64)p; }
static i64 ablock(i64 b) { i64 n = *(i64 *)b; i64 *p = db_alloc(8 + n); memcpy(p, (void *)b, 8 + n); return (i64)p; }
static int beq(i64 a, i64 b) { return a && b && !kcmp(a, b); }
static i64 *K; static int N;
static i64 val(int i, int ver) { char s[32]; snprintf(s, sizeof s, "v%d.%d", i, ver); return mkblock(s); }
/* the database must hold key i with value ref[i] (ref[i] < 0: absent) */
static void verify(i64 root, int *ref, int n, i64 *vals, const char *what) {
    i64 c = 0; for (int i = 0; i < n; i++) { i64 g = db_get(root, K[i], 0); if (ref[i] < 0) CHECK(!g, "%s: key %d present", what, i); else { c++; CHECK(beq(g, vals[ref[i]]), "%s: key %d", what, i); } }
    CHECK(db_count(root) == c, "%s: count %lld, want %lld", what, (long long)db_count(root), (long long)c);
}
static int cmpk(const void *a, const void *b) { return kcmp(*(i64 *)a, *(i64 *)b); }
static int cmpi(const void *a, const void *b) { return kcmp(K[*(int *)a], K[*(int *)b]); }
/* db_diff(a, b) must be exactly the keys whose reference values differ */
static void check_diff(i64 a, i64 b, int *ra, int *rb, int n, const char *what) {
    int nd = db_diff(a, b); i64 *want = xmalloc((n + 1) * sizeof(i64)); int nw = 0;
    for (int i = 0; i < n; i++) if (ra[i] != rb[i]) want[nw++] = K[i];
    qsort(want, nw, sizeof(i64), cmpk); CHECK(nd == nw, "%s: diff has %d keys, want %d", what, nd, nw);
    for (int i = 0; i < nd && i < nw; i++) CHECK(!kcmp(db_dk[i], want[i]), "%s: diff key %d", what, i);
    free(want);
}
static void copy_prefix(const char *from, const char *to, u64 len, int garbage) {
    size_t n; char *s = read_file(from, &n); FILE *f = fopen(to, "wb"); fwrite(s, 1, len, f);
    for (int i = 0; i < garbage; i++) fputc(rnd() & 255, f); fclose(f); free(s);
}
int main(int argc, char **argv) {
    N = argc > 1 ? atoi(argv[1]) : 1000000; const char *dir = argc > 2 ? argv[2] : "build"; int B = 1000;
    sym_init(); runtime_init(); db_init();
    char path[4096], tmp[4096]; snprintf(path, sizeof path, "%s/dbfile-check.db", dir); snprintf(tmp, sizeof tmp, "%s/dbfile-check-crash.db", dir);
    K = xmalloc(N * sizeof(i64)); i64 *V = xmalloc(N * sizeof(i64)); int *ref = xmalloc(N * sizeof(int)); int *ord = xmalloc(N * sizeof(int));
    char s[64]; for (int i = 0; i < N; i++) { snprintf(s, sizeof s, "user/%08x", (unsigned)i * 2654435761u); K[i] = mkblock(s); V[i] = val(i, 0); ref[i] = -1; ord[i] = i; }
    qsort(ord, N, sizeof(int), cmpi); /* a bulk load in key order: each commit rewrites only the right edge */
    printf("dbfile-check: %d keys, file %s\n", N, path);

    /* 1. commit, reopen in place, read back */
    unlink(path); DbFile f; i64 root = dbfile_open(&f, path, 1, 0); double t = now(), tkeep = 0;
    for (int i = 0; i < N; i += B) { arena_reset(); i64 x = root;
        for (int j = i; j < i + B && j < N; j++) { x = db_put(x, ablock(K[ord[j]]), ablock(V[ord[j]])); ref[ord[j]] = ord[j]; }
        double t1 = now(); i64 k = db_keep(x); db_release(root); root = k; tkeep += now() - t1; dbfile_commit(&f, root); }
    double tput = now() - t; arena_reset();
    printf("bulk load of %d keys in key order, %d durable commits of %d puts: %.0f ms (%.0f ns/put; commit to heap %.0f ns); write+fdatasync %.2f ms per commit; file %.1f MB\n",
           N, f.nsync, B, tput * 1e3, tput * 1e9 / N, tkeep * 1e9 / N, f.tsync * 1e3 / f.nsync, f.end / 1e6);
    /* request-sized commits: one random put each */
    u64 e1 = f.end, ns1 = f.nsync; double ts1 = f.tsync; t = now();
    for (int r = 0; r < 1000; r++) { arena_reset(); int i = rnd() % N; i64 y = db_put(root, ablock(K[i]), ablock(V[i])); i64 kk = db_keep(y); db_release(root); root = kk; dbfile_commit(&f, root); }
    double tone = now() - t; arena_reset();
    printf("1000 commits of one random put: %.0f us per commit (write+fdatasync %.0f us), %.0f bytes appended per commit\n",
           tone * 1e6 / 1000, (f.tsync - ts1) * 1e6 / (f.nsync - ns1), (double)(f.end - e1) / (f.nsync - ns1));
    u64 written = f.end; u64 nseq = f.seq; dbfile_close(&f); db_release(root);
    t = now(); DbFile g; i64 mroot = dbfile_open(&g, path, 0, 0); double topen = now() - t;
    CHECK(g.seq == nseq, "seq %llu", (unsigned long long)g.seq); CHECK(g.end == written, "end");
    t = now(); verify(mroot, ref, N, V, "reopened"); double tget = now() - t;
    printf("reopen: %.3f ms (one root record, nothing decoded); get every key from the mapped file: %.0f ns/get (page cache warm)\n", topen * 1e3, tget * 1e9 / N);
    /* writes on top of the mapped tree: new nodes point into the file, the next commit appends only them */
    DbFile w; i64 wr = dbfile_open(&w, path, 1, 0); CHECK(db_count(wr) == N, "writable reopen");
    arena_reset(); i64 x = wr; for (int j = 0; j < 10; j++) { int i = rnd() % N; x = db_put(x, ablock(K[i]), ablock(V[(i + 1) % N])); ref[i] = (i + 1) % N; }
    i64 k = db_keep(x); u64 e0 = w.end; dbfile_commit(&w, k); arena_reset();
    printf("10 puts on the reopened file: commit appended %llu bytes\n", (unsigned long long)(w.end - e0));
    DbFile g2; i64 m2 = dbfile_open(&g2, path, 0, 0); verify(m2, ref, N, V, "after a commit on the mapped tree");
    /* 3a. diff of two mappings of one file: shared subtrees are skipped by offset */
    int *ref0 = xmalloc(N * sizeof(int)); for (int i = 0; i < N; i++) ref0[i] = i; /* the first version: key i has value i */
    db_dvisits = 0; t = now(); check_diff(mroot, m2, ref0, ref, N, "two versions of one file"); double tdiff = now() - t;
    printf("diff of the two versions (%d keys of %d changed): %.3f ms, %llu steps\n", db_dn, N, tdiff * 1e3, (unsigned long long)db_dvisits);
    db_release(k); dbfile_close(&w); dbfile_close(&g); dbfile_close(&g2);

    /* 2. crash recovery on a small file: every prefix, garbage tails, a flipped byte in the last commit */
    int M = 300, C = 120; u64 *ends = xmalloc((C + 1) * sizeof(u64)); int **snap = xmalloc((C + 1) * sizeof(int *));
    i64 *W = xmalloc(4 * C * sizeof(i64)); for (int i = 0; i < 4 * C; i++) W[i] = val(i, 1);
    unlink(tmp); char small[4096]; snprintf(small, sizeof small, "%s/dbfile-check-small.db", dir); unlink(small);
    DbFile sf; i64 sr = dbfile_open(&sf, small, 1, 1); int *cur = xmalloc(M * sizeof(int)); for (int i = 0; i < M; i++) cur[i] = -1;
    ends[0] = sf.end; snap[0] = xmalloc(M * sizeof(int)); memcpy(snap[0], cur, M * sizeof(int));
    for (int c = 1; c <= C; c++) { arena_reset(); i64 y = sr; int nops = 1 + rnd() % 8;
        for (int o = 0; o < nops; o++) { int i = rnd() % M; if (rnd() % 4 == 0) { y = db_del(y, K[i]); cur[i] = -1; } else { int v = rnd() % (4 * C); y = db_put(y, ablock(K[i]), ablock(W[v])); cur[i] = v; } }
        i64 kk = db_keep(y); db_release(sr); sr = kk; dbfile_commit(&sf, sr); ends[c] = sf.end; snap[c] = xmalloc(M * sizeof(int)); memcpy(snap[c], cur, M * sizeof(int)); }
    arena_reset(); db_release(sr); dbfile_close(&sf);
    int trials = 0;
    for (int q = 0; q < 3000; q++) { u64 L = q < 2 * C ? ends[q / 2] + (q & 1) * 8 : 16 + 8 * (rnd() % ((ends[C] - 16) / 8 + 1)); int gb = rnd() % 2; /* every commit boundary, then random prefixes */
        if (L > ends[C]) L = ends[C];
        copy_prefix(small, tmp, L, gb ? 1 + rnd() % 200 : 0); DbFile cf; i64 cr = dbfile_open(&cf, tmp, 1, 1);
        int want = 0; while (want < C && ends[want + 1] <= L) want++;
        CHECK(cf.seq == (u64)want, "prefix %llu: recovered commit %llu, want %d", (unsigned long long)L, (unsigned long long)cf.seq, want);
        struct stat st; fstat(cf.fd, &st); CHECK((u64)st.st_size == ends[want], "prefix %llu: truncated to %lld", (unsigned long long)L, (long long)st.st_size);
        verify(cr, snap[want], M, W, "recovered"); dbfile_close(&cf); trials++; }
    for (int c = 1; c <= C; c++) { /* a byte of commit c is lost (flipped) and the file ends with it */
        size_t n; char *b = read_file(small, &n); u64 p = ends[c - 1] + rnd() % (ends[c] - ends[c - 1]); b[p] ^= 1 + rnd() % 255;
        FILE *o = fopen(tmp, "wb"); fwrite(b, 1, ends[c], o); fclose(o); free(b);
        DbFile cf; i64 cr = dbfile_open(&cf, tmp, 1, 1); CHECK(cf.seq == (u64)(c - 1), "flip in commit %d: recovered %llu", c, (unsigned long long)cf.seq);
        verify(cr, snap[c - 1], M, W, "after a flip"); dbfile_close(&cf); trials++; }
    printf("crash recovery: %d torn or corrupted files, each reopened at its last complete commit with that commit's contents\n", trials);

    /* 3b. diff on heap versions and independent builds */
    for (int r = 0; r < 200; r++) {
        int sz = 1 + rnd() % 3000, ch = r % 4 == 0 ? 0 : r % 4 == 1 ? 1 : r % 4 == 2 ? 20 : 2000; int *ra = xmalloc(sz * sizeof(int)), *rb = xmalloc(sz * sizeof(int));
        arena_reset(); i64 a = 0; for (int i = 0; i < sz; i++) { ra[i] = rnd() % 3 ? (int)(rnd() % 4) : -1; if (ra[i] >= 0) a = db_put(a, K[i], W[ra[i]]); }
        i64 ka = db_keep(a); arena_reset(); memcpy(rb, ra, sz * sizeof(int)); i64 b = ka;
        for (int o = 0; o < ch; o++) { int i = rnd() % sz; if (rnd() % 3 == 0) { b = db_del(b, K[i]); rb[i] = -1; } else { rb[i] = rnd() % 4; b = db_put(b, K[i], W[rb[i]]); } }
        check_diff(ka, b, ra, rb, sz, "heap versions"); check_diff(b, ka, rb, ra, sz, "heap versions, reversed");
        i64 kb = db_keep(b); arena_reset(); i64 c2 = 0; for (int i = sz - 1; i >= 0; i--) if (rb[i] >= 0) c2 = db_put(c2, K[i], W[rb[i]]); /* the same map, built in another order */
        check_diff(ka, c2, ra, rb, sz, "independent builds"); arena_reset();
        db_release(ka); db_release(kb); free(ra); free(rb); }
    printf("diff: 200 random pairs of versions checked against the reference, both directions and independent builds\n");
    unlink(tmp); unlink(small);
    printf(fails ? "%d checks FAILED\n" : "all checks passed\n", fails); return fails != 0;
}
