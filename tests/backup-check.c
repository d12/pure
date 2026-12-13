/* src/backup.c on N keys (default 1M): export -> restore round trips, against the node log itself.
 *   1. N keys committed to a node log, then R rounds of overwrites, deletes and inserts, each round its own
 *      commits; a full backup after the load and an incremental after every round (diff of two roots).
 *   2. Restore of every prefix of the chain must equal the log's own root at that commit (db_diff == 0),
 *      pass the tree invariants, and the last one must survive a write to a new log and a reopen.
 *   3. Damage: random byte flips and truncations of each file, a chain with a link skipped, files in the
 *      wrong order: all must be refused, none may restore.
 * usage: make backup-check  (or build/backup-check [N] [DIR]) */
#define main pure_main
#include "../src/pure.c"
#undef main
static int fails;
#define CHECK(c, ...) do { if (!(c)) { if (fails++ < 10) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); putchar('\n'); } } } while (0)
static u64 rng = 88172645463325252ULL;
static u64 rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static i64 mkblock(const char *s) { i64 n = strlen(s); i64 *p = xmalloc(8 + n + 1); p[0] = n; memcpy(p + 1, s, n); return (i64)p; }
static i64 ablock(i64 b) { i64 n = *(i64 *)b; i64 *p = db_alloc(8 + n); memcpy(p, (void *)b, 8 + n); return (i64)p; }
static i64 *K; static int N;
static int cmpi(const void *a, const void *b) { return kcmp(K[*(int *)a], K[*(int *)b]); }
static i64 dinv(DN *x, int root, int depth, int *ld, i64 *prev) {
    CHECK(x->n >= (root ? 1 : DB_B / 2) && x->n <= DB_B, "node size %d", x->n);
    if (x->leaf) { if (*ld < 0) *ld = depth; CHECK(*ld == depth, "leaf depth");
        for (int i = 0; i < x->n; i++) { i64 k = key_copy(dk(x, i)); CHECK(!*prev || kcmp(*prev, k) < 0, "order"); *prev = k; } CHECK(x->cnt == x->n, "leaf count"); return x->n; }
    i64 c = 0; for (int i = 0; i < x->n; i++) { DN *ch = (DN *)DV(x, i); CHECK(!kcmp(DK(x, i), dk(ch, 0)), "separator"); c += dinv(ch, 0, depth + 1, ld, prev); }
    CHECK(c == x->cnt, "count"); return c;
}
static void check_tree(i64 d) { if (!d) return; int ld = -1; i64 prev = 0; CHECK(dinv((DN *)d, 1, 0, &ld, &prev) == db_count(d), "size"); }
static void commit(DbFile *f, i64 *root, i64 x) { i64 k = db_keep(x); db_release(*root); *root = k; dbfile_commit(f, k); arena_reset(); }
static u64 fsize(const char *p) { struct stat st; return stat(p, &st) ? 0 : st.st_size; }
static int refused(char **paths, int n) { BkState s; u64 q; char err[512]; i64 r = bk_restore(paths, n, 0, &s, &q, err); if (r >= 0) { db_release(r); return 0; } return 1; }
int main(int argc, char **argv) {
    N = argc > 1 ? atoi(argv[1]) : 1000000; const char *dir = argc > 2 ? argv[2] : "build"; int B = 1000, R = 5;
    sym_init(); runtime_init(); db_init();
    char path[4096], bdir[4096], out[4096]; snprintf(path, sizeof path, "%s/backup-check.db", dir); snprintf(bdir, sizeof bdir, "%s/backup-check.bak", dir); snprintf(out, sizeof out, "%s/backup-check-restored.db", dir);
    mkdir(bdir, 0755); { BkFile *fl; int n = bk_list(bdir, &fl); for (int i = 0; i < n; i++) { char p[4200]; snprintf(p, sizeof p, "%s/%s", bdir, fl[i].name); unlink(p); } }
    int M = N + N / 10; K = xmalloc(M * sizeof(i64)); int *ord = xmalloc(N * sizeof(int)); char s[64];
    for (int i = 0; i < M; i++) { snprintf(s, sizeof s, "user/%08x", (unsigned)i * 2654435761u); K[i] = mkblock(s); }
    for (int i = 0; i < N; i++) ord[i] = i; qsort(ord, N, sizeof(int), cmpi);
    printf("backup-check: %d keys, %d rounds of changes, log %s\n", N, R, path);

    unlink(path); unlink(out); DbFile f; i64 root = dbfile_open(&f, path, 1, 1); double t = now();
    for (int i = 0; i < N; i += B) { arena_reset(); i64 x = root; for (int j = i; j < i + B && j < N; j++) { snprintf(s, sizeof s, "{\"name\":\"user %d\",\"v\":0}", ord[j]); x = db_put(x, ablock(K[ord[j]]), ablock(mkblock(s))); } commit(&f, &root, x); }
    printf("load: %.0f ms, %d commits, log %.1f MB\n", (now() - t) * 1e3, (int)f.nsync, f.end / 1e6);

    /* 1. full, then rounds: 2% overwrites, 0.5% deletes, 1% inserts, in transactions of 1000 */
    u64 seqs[16]; char *files[16]; int nfiles = 0; BkEnd ends[16]; BkHdr hdrs[16]; DbRoot rr;
    for (int round = 0; round <= R; round++) {
        if (round) { int ops = N / 50 + N / 200 + N / 100; arena_reset(); i64 x = root; int inb = 0;
            for (int o = 0; o < ops; o++) { int c = rnd() % 7;
                if (c < 4) { int i = ord[rnd() % N]; snprintf(s, sizeof s, "{\"name\":\"user %d\",\"v\":%d}", i, round); x = db_put(x, ablock(K[i]), ablock(mkblock(s))); }
                else if (c < 5) x = db_del(x, ablock(K[ord[rnd() % N]]));
                else { int i = N + rnd() % (M - N); x = db_put(x, ablock(K[i]), ablock(mkblock("{\"new\":1}"))); }
                if (++inb == B) { commit(&f, &root, x); x = root; inb = 0; } }
            commit(&f, &root, x); }
        DbFile g; dbfile_open(&g, path, 0, 1); /* a reader's view, as the exporter process would have */
        CHECK(bk_root_at(&g, g.seq, &rr), "root at %llu", (unsigned long long)g.seq);
        char p[4200]; int inc = round > 0; snprintf(p, sizeof p, "%s/%020llu.%s.pbk", bdir, (unsigned long long)g.seq, inc ? "inc" : "full");
        DbRoot br; if (inc) CHECK(bk_root_at(&g, seqs[nfiles - 1], &br), "base root");
        char err[512] = ""; t = now();
        int ok = bk_write(p, inc ? BK_INC : BK_FULL, bk_root_ptr(&g, &rr), rr.seq, rr.self, inc ? &hdrs[nfiles - 1] : 0, inc ? &ends[nfiles - 1] : 0, inc ? bk_root_ptr(&g, &br) : 0, &ends[nfiles], err);
        double dt = now() - t; CHECK(ok, "%s", err);
        BkR rd; CHECK(bk_open(&rd, p, err), "%s", err); hdrs[nfiles] = rd.h; bk_close(&rd);
        printf("%s backup of commit %llu: %llu records, %llu keys, %.1f MB, %.0f ms (%.0f MB/s, %.0f ns/record)\n", inc ? "incremental" : "full", (unsigned long long)g.seq,
               (unsigned long long)ends[nfiles].nrec, (unsigned long long)ends[nfiles].count, fsize(p) / 1e6, dt * 1e3, fsize(p) / 1e6 / dt, dt * 1e9 / ends[nfiles].nrec);
        seqs[nfiles] = g.seq; files[nfiles] = strdup(p); nfiles++; dbfile_close(&g);
    }

    /* 2. every prefix of the chain restores to exactly the log's root at that commit */
    DbFile g; dbfile_open(&g, path, 0, 1); i64 last = -1;
    for (int n = 1; n <= nfiles; n++) {
        BkState st; u64 q; char err[512] = ""; t = now(); i64 r = bk_restore(files, n, 0, &st, &q, err); double dt = now() - t;
        CHECK(r >= 0, "restore of %d files: %s", n, err); if (r < 0) continue;
        CHECK(q == seqs[n - 1], "restored commit"); CHECK(bk_root_at(&g, q, &rr), "log root");
        i64 want = bk_root_ptr(&g, &rr); check_tree(r); CHECK(db_count(r) == db_count(want), "count %lld vs %lld", (long long)db_count(r), (long long)db_count(want));
        t = now(); int nd = db_diff(want, r); double tdf = now() - t; CHECK(nd == 0, "restored chain of %d differs from the log at commit %llu in %d keys", n, (unsigned long long)q, nd);
        printf("restore of %d file%s (commit %llu): %lld keys in %.0f ms (%.0f ns/key), equal to the log's root (full compare %.0f ms)\n", n, n > 1 ? "s" : "", (unsigned long long)q, (long long)db_count(r), dt * 1e3, dt * 1e9 / db_count(r), tdf * 1e3);
        if (n < nfiles) db_release(r); else last = r;
    }
    { BkState st; u64 q; char err[512]; t = now(); bk_restore(files, nfiles, 1, &st, &q, err); printf("verify-only restore of the whole chain: %.0f ms\n", (now() - t) * 1e3); }
    if (last >= 0) { DbFile o; dbfile_open(&o, out, 1, 1); t = now(); dbfile_commit(&o, last); double tw = now() - t; dbfile_close(&o);
        DbFile o2; i64 m = dbfile_open(&o2, out, 0, 1); check_tree(m); CHECK(db_diff(bk_root_ptr(&g, &rr), m) == 0, "reopened restored log differs");
        printf("restored database written as a new log: %.1f MB (source log %.1f MB, with every version), %.0f ms incl. fdatasync; reopened and equal\n", fsize(out) / 1e6, g.end / 1e6, tw * 1e3);
        dbfile_close(&o2); db_release(last); }

    /* 3. damage: nothing damaged may restore */
    int flips = 0, cut = 0; char tmp[4200]; snprintf(tmp, sizeof tmp, "%s/damaged.pbk", bdir);
    for (int fi = 0; fi < nfiles; fi++) { size_t n; char *b = read_file(files[fi], &n);
        char *saved = files[fi]; files[fi] = tmp;
        for (int k = 0; k < 40; k++) { u64 at = rnd() % n; b[at] ^= 1 << (rnd() % 8); FILE *w = fopen(tmp, "wb"); fwrite(b, 1, n, w); fclose(w); b[at] ^= 0; CHECK(refused(files, fi + 1), "flip at %llu of %s restored", (unsigned long long)at, saved); flips++;
            size_t r2 = n; char *b2 = read_file(saved, &r2); memcpy(b, b2, n); free(b2); }
        for (int k = 0; k < 10; k++) { u64 len = rnd() % n; FILE *w = fopen(tmp, "wb"); fwrite(b, 1, len, w); fclose(w); CHECK(refused(files, fi + 1), "truncation to %llu of %s restored", (unsigned long long)len, saved); cut++; }
        files[fi] = saved; free(b); }
    unlink(tmp);
    char *skip[2] = { files[0], files[2] }, *swap[3] = { files[0], files[2], files[1] }, *noful[1] = { files[1] };
    CHECK(refused(skip, 2), "a chain with a link skipped restored"); CHECK(refused(swap, 3), "a chain out of order restored"); CHECK(refused(noful, 1), "an incremental alone restored");
    printf("damage: %d byte flips, %d truncations, a skipped link, a reordered chain and a lone incremental: all refused\n", flips, cut);
    dbfile_close(&g); dbfile_close(&f);
    printf(fails ? "backup-check: %d FAILURES\n" : "backup-check: ok\n", fails); return fails != 0;
}
