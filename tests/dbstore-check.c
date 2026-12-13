/* src/dbstore.c: the production database, against a reference.
 *   1. Crash recovery: a writer process commits deterministic transactions (one fdatasync per acknowledged
 *      commit, a checkpoint every few KB) and is killed with SIGKILL at a random moment, ROUNDS times.  Each
 *      reopen must hold at least every acknowledged commit and exactly the contents of the commit it reports;
 *      the next writer continues from there.  Every round also cuts a copy of the file at a random length
 *      and flips a random byte in another copy: each must reopen at a consistent earlier commit.
 *   2. Concurrency: W forked workers increment one counter and write their own keys through the serve
 *      protocol (snapshot without a lock, commit if nothing committed since, else rerun under the lock).
 *      No increment may be lost, and the file must reopen to the same database.
 * usage: make dbstore-check  (or build/dbstore-check [ROUNDS] [DIR]) */
#define main pure_main
#include "../src/pure.c"
#undef main
static int fails;
#define CHECK(c, ...) do { if (!(c)) { if (fails++ < 10) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); putchar('\n'); } } } while (0)
static i64 ab(const char *s) { i64 n = strlen(s); i64 *p = db_alloc(8 + n); p[0] = n; memcpy(p + 1, s, n); return (i64)p; }
/* transaction j: four writes to 3000 keys, the first always a put of a new value, so every transaction commits */
static i64 tj(i64 d, u64 j) {
    u64 r = j * 0x9E3779B97F4A7C15ULL + 1; char k[32], v[48];
    for (int i = 0; i < 4; i++) { r ^= r << 13; r ^= r >> 7; r ^= r << 17; snprintf(k, sizeof k, "k%05d", (int)(r % 3000));
        if (i && r % 4 == 0) d = db_del(d, ab(k)); else { snprintf(v, sizeof v, "value %llu.%d", (unsigned long long)j, i); d = db_put(d, ab(k), ab(v)); } }
    return d;
}
static i64 reference(u64 n) { i64 root = 0; arena_reset(); i64 x = 0; for (u64 j = 1; j <= n; j++) { x = tj(x, j); if (j % 512 == 0) { i64 k = db_keep(x); db_release(root); root = x = k; arena_reset(); } }
    i64 k = db_keep(x); db_release(root); arena_reset(); return k; }
static u64 commit1(u64 j) { DbSnap v = dbs_snap(); arena_reset(); i64 nd = tj(v.root, j); dbs_lock(); if (dbs_cur().tok != v.tok) { v = dbs_cur(); arena_reset(); nd = tj(v.root, j); } u64 c = dbs_commit(v.root, nd); dbs_unlock(); dbs_unpin(); return c; }
/* open dir in a child, check it against the reference: exit 0 if it holds commit >= need with exactly its contents */
static int verify(const char *dir, u64 need, u64 *got) {
    int pfd[2]; if (pipe(pfd)) die("pipe"); pid_t p = fork();
    if (!p) { close(pfd[0]); i64 root = dbstore_open(dir, 0, 1, 0, 1); u64 seq = dbs->seq; if (write(pfd[1], &seq, 8) != 8) _exit(9);
        if (seq < need) _exit(2); i64 ref = reference(seq); _exit(db_diff(root, ref) ? 3 : db_count(root) != db_count(ref) ? 4 : 0); }
    close(pfd[1]); u64 seq = 0; if (read(pfd[0], &seq, 8) != 8) seq = 0; close(pfd[0]); int st; waitpid(p, &st, 0); *got = seq;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 100;
}
static u64 rng = 88172645463325252ULL;
static u64 rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
/* flip: a bit after the newest checkpoint (what recovery must catch), or anywhere after the header (what a scrub must catch) */
static u64 copy_file(const char *from, const char *todir, u64 len, int flip) {
    mkdir(todir, 0755); char to[4096]; snprintf(to, sizeof to, "%s/data", todir); size_t n; char *s = read_file(from, &n); if (len > n) len = n; u64 at = 0;
    if (flip) { u64 lo = DBS_HDR; if (flip == 1) for (int i = 0; i < 2; i++) { DbSuper *sb = (DbSuper *)(s + 1024 + 64 * i); if (sb->magic == DBS_SUPM && sb->ckpt > lo && sb->ckpt < len) lo = sb->ckpt; }
        if (len > lo) { at = lo + rnd() % (len - lo); s[at] ^= 1 << (rnd() % 8); } }
    FILE *f = fopen(to, "wb"); fwrite(s, 1, len, f); fclose(f); free(s); return at;
}
int main(int argc, char **argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 30; const char *base = argc > 2 ? argv[2] : "build";
    sym_init(); runtime_init(); db_init();
    dbs_sh_new = 14; setenv("PURE_DB_ACCT_CHECK", "1", 1); /* 16 KB segments, so these small files clean and punch; every checkpoint's table checked against a full walk */
    char dir[4096], cut[4096], flip[4096], scrub[4096], data[4096], cmd[8192];
    snprintf(dir, sizeof dir, "%s/dbstore-data", base); snprintf(cut, sizeof cut, "%s/dbstore-cut", base); snprintf(flip, sizeof flip, "%s/dbstore-flip", base); snprintf(scrub, sizeof scrub, "%s/dbstore-scrub", base); snprintf(data, sizeof data, "%s/data", dir);
    snprintf(cmd, sizeof cmd, "rm -rf %s %s %s %s", dir, cut, flip, scrub); if (system(cmd)) {}
    printf("dbstore-check: %d kill -9 rounds in %s\n", rounds, dir);
    u64 acked = 0, have = 0, cuts = 0, flips = 0, scrubs = 0, maxseq = 0;
    for (int r = 0; r < rounds; r++) {
        int pfd[2]; if (pipe(pfd)) die("pipe"); pid_t p = fork();
        if (!p) { close(pfd[0]); dbs_ckpt_bytes = 16 << 10; dbs_compact_min = 96 << 10; dbstore_open(dir, 0, 1, 0, 1);
            for (u64 j = dbs->seq + 1;; j++) { u64 c = commit1(j); if (c != j) _exit(5); dbs_sync(c); if (write(pfd[1], &c, 8) != 8) _exit(6); } }
        close(pfd[1]); usleep(2000 + rnd() % 60000); kill(p, SIGKILL); int st; waitpid(p, &st, 0);
        for (u64 c; read(pfd[0], &c, 8) == 8;) acked = c; close(pfd[0]);
        CHECK(WIFSIGNALED(st), "round %d: writer exited with %d", r, WEXITSTATUS(st));
        struct stat sb; stat(data, &sb); u64 size = sb.st_size;
        copy_file(data, cut, DBS_HDR + rnd() % (size - DBS_HDR + 1), 0); copy_file(data, flip, size, 1);
        { char sp[4200]; u64 at = copy_file(data, scrub, size, 2); snprintf(sp, sizeof sp, "%s/data", scrub); size_t n; char *m = read_file(sp, &n);
          /* at 0: the writer was killed before its first record (slow fsync, e.g. F_FULLFSYNC on macOS), nothing to flip */
          if (at) { u64 bad = dbs_scrub((u8 *)m, n); CHECK(bad <= at, "round %d: scrub missed a flipped bit at %llu (chain checks to %llu)", r, (unsigned long long)at, (unsigned long long)bad); scrubs++; } free(m); }
        int v = verify(dir, acked, &have); CHECK(!v, "round %d: reopen gave %d (commit %llu, acknowledged %llu)", r, v, (unsigned long long)have, (unsigned long long)acked);
        u64 got; v = verify(cut, 0, &got); CHECK(!v && got <= have, "round %d: cut copy gave %d at commit %llu", r, v, (unsigned long long)got); cuts++;
        v = verify(flip, 0, &got); CHECK(!v && got <= have, "round %d: flipped copy gave %d at commit %llu", r, v, (unsigned long long)got); flips++;
        if (have > maxseq) maxseq = have;
    }
    struct stat cs; stat(data, &cs);
    printf("crash: %d rounds (compaction every ~100 KB of growth; file %.0f KB at the end, for TXN records alone of about %.0f KB), %llu commits acknowledged, every reopen held them; %llu cut copies and %llu copies with a bit flipped after the last checkpoint reopened at a consistent commit; a scrub found the flipped bit in all %llu copies flipped anywhere\n", rounds, cs.st_size / 1e3, maxseq * 216 / 1e3, (unsigned long long)maxseq, (unsigned long long)cuts, (unsigned long long)flips, (unsigned long long)scrubs);

    /* 2. concurrency through the serve protocol */
    snprintf(cmd, sizeof cmd, "rm -rf %s", dir); if (system(cmd)) {}
    int W = 4, M = 5000; dbs_ckpt_bytes = 64 << 10; dbs_compact_min = 192 << 10; dbs_compact_ratio = 1; dbstore_open(dir, 1, 1, 0, 1); double t = now(); /* ratio 1: cleaning alone would keep it from compacting */
    for (int w = 0; w < W; w++) if (!fork()) { dbs_w = w; char k[32], v[32];
        for (int i = 0; i < M; i++) { DbSnap sv = dbs_snap(); i64 d0 = sv.root, nd = 0; arena_reset();
            for (int pass = 0; pass < 2; pass++) { i64 c = db_get(d0, ab("counter"), 0); i64 n = c ? *(i64 *)(c + 8) : 0; i64 *nb = db_alloc(16); nb[0] = 8; nb[1] = n + 1;
                snprintf(k, sizeof k, "w%d/%06d", w, i); snprintf(v, sizeof v, "%lld", (long long)n); nd = db_put(db_put(d0, ab("counter"), (i64)nb), ab(k), ab(v));
                if (pass) break; dbs_lock(); if (dbs_cur().tok == sv.tok) break; dbs->reruns++; sv = dbs_cur(); d0 = sv.root; } /* second pass: rerun under the lock */
            u64 c = dbs_commit(d0, nd); dbs_unlock(); dbs_unpin(); dbs_sync(c); }
        _exit(0); }
    for (int w = 0; w < W; w++) { int st; wait(&st); CHECK(WIFEXITED(st) && !WEXITSTATUS(st), "worker failed"); }
    double tc = now() - t; i64 root = dbs_snap().root; i64 c = db_get(root, ab("counter"), 0);
    CHECK(c && *(i64 *)(c + 8) == (i64)W * M, "counter %lld, want %lld", c ? (long long)*(i64 *)(c + 8) : -1LL, (long long)W * M);
    CHECK(db_count(root) == (i64)W * M + 1, "count %lld", (long long)db_count(root));
    printf("concurrency: %d workers x %d durable read-modify-write commits in %.0f ms (%.0f commits/s), %llu reruns under the lock, %llu fdatasyncs (%.1f commits per sync, %.0f us per sync)\n",
           W, M, tc * 1e3, W * M / tc, (unsigned long long)dbs->reruns, (unsigned long long)dbs->nsync, (double)dbs->commits / (dbs->nsync ? dbs->nsync : 1), dbs->tsync * 1e6 / (dbs->nsync ? dbs->nsync : 1));
    struct stat fs; stat(data, &fs);
    printf("concurrency: %llu checkpoints, %llu compactions (each copied the tree in a forked child while the workers committed); file %.1f MB at the end for %lld keys, %.2f MB on disk for %.2f MB live; %.2f MB cleaned, %.2f MB punched\n",
           (unsigned long long)dbs->ckpts, (unsigned long long)dbs->compactions, fs.st_size / 1e6, (long long)db_count(root), dbs->used / 1e6, dbs->live / 1e6, dbs->cleaned / 1e6, dbs->punched / 1e6);
    CHECK(dbs->compactions > 0, "no compaction ran");
    dbs_unpin(); flock(dbsf.fd, LOCK_UN);
    u64 got; int v = verify(dir, 0, &got); (void)v; /* contents differ from tj(); check counter by reopening */
    pid_t p = fork(); if (!p) { i64 r2 = dbstore_open(dir, 0, 1, 0, 1); i64 c2 = db_get(r2, ab("counter"), 0); _exit(c2 && *(i64 *)(c2 + 8) == (i64)W * M && db_diff(r2, root) == 0 ? 0 : 1); }
    int st; waitpid(p, &st, 0); CHECK(WIFEXITED(st) && !WEXITSTATUS(st), "reopen after concurrency differs");
    printf("%s\n", fails ? "dbstore-check FAILED" : "dbstore-check ok"); return fails != 0;
}
