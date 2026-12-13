/* Coverage-guided fuzzing of the code that reads bytes Pure did not write, under ASan and UBSan.
 *   http     process() in src/http.c: pipelined requests into the examples/web.pure router
 *   dbfile   dbfile_open() recovery of a node log (src/dbfile.c), then a walk of the recovered tree
 *   dbstore  dbstore_open() recovery of DIR/data (src/dbstore.c): superblocks, CKPT, TXN replay, then a walk
 *   backup   bk_restore() of a full backup and of full + incremental (src/backup.c), loading the tree
 * Each input runs in a forked child (die() exits, globals such as dbmaps[] fill up), under a 5 s alarm.
 * The file formats carry BLAKE3 hashes, so random bytes almost never get past them; for dbstore and backup,
 * half the inputs have their hashes recomputed first ("fixed"), which reaches the decoders behind them (TXN
 * replay, backup records).  A fixed input stands for a file Pure itself wrote wrongly, not for media damage,
 * which the hashes catch.  B+tree nodes (node log commits, CKPT records) are never forged: a tree whose hash
 * checks is trusted by design, since validating it would make opening in place O(size) (docs/fuzz.md).
 * In-tree on purpose (no libFuzzer): gcc's -fsanitize-coverage=trace-pc feeds tests/fuzz-cov.c.
 * usage: make fuzz [FUZZ_SECS=60]   or   build/fuzz TARGET SECS [OUTDIR]   or   build/fuzz TARGET --run FILE */
#define main pure_main
#include "../src/pure.c"
#undef main
#include <sys/wait.h>
extern u8 *fz_cov;
static u64 fz_rng = 0x9E3779B97F4A7C15ULL;
static u64 fz_rnd(void) { fz_rng ^= fz_rng << 13; fz_rng ^= fz_rng >> 7; fz_rng ^= fz_rng << 17; return fz_rng; }
static char fz_dir[4096];
static int fz_t; /* 0 http, 1 dbfile, 2 dbstore, 3 backup */
static const char *fz_names[] = { "http", "dbfile", "dbstore", "backup" };
static u8 *fz_slurp(const char *p, size_t *n) { FILE *f = fopen(p, "rb"); if (!f) die("cannot read %s", p); fseek(f, 0, SEEK_END); *n = ftell(f); fseek(f, 0, SEEK_SET); u8 *b = xmalloc(*n + 1); if (fread(b, 1, *n, f) != *n) die("short read %s", p); fclose(f); return b; }
static void fz_spit(const char *p, const u8 *b, size_t n) { FILE *f = fopen(p, "wb"); if (!f || fwrite(b, 1, n, f) != n) die("cannot write %s", p); fclose(f); }
static i64 fz_blk(const char *s, size_t n) { i64 *p = xmalloc(8 + n + 1); p[0] = n; memcpy(p + 1, s, n); return (i64)p; }
static i64 fz_ablk(const char *s) { size_t n = strlen(s); i64 *p = db_alloc(8 + n); p[0] = n; memcpy(p + 1, s, n); return (i64)p; }
/* touch every key and value of a recovered tree, as a reader would */
static void fz_walk(i64 root) { i64 n = db_count(root); for (i64 i = 0; i < n && i < 4096; i++) { i64 k = db_nth(root, i, 0); if (!k) break; i64 v = db_get(root, k, 0); if (v) { volatile u8 s = 0; for (i64 j = 0; j < *(i64 *)v && j < 64; j++) s += ((u8 *)v)[8 + j]; } } }

/* ---- hash fixups: make a mutated file pass the integrity checks so its structure gets parsed */
static void fix_dbstore(u8 *b, size_t n) {
    H prev = { 0, 0 }; u64 off = DBS_HDR;
    while (off + sizeof(DbRec) <= n) { DbRec *r = (DbRec *)(b + off);
        if (r->magic != DBS_RECM || r->len > n - off - sizeof *r || (r->len & 7)) break;
        if (r->kind == REC_TXN) { r->prev = prev; r->hash = hbytes((u8 *)r + 16, sizeof *r - 16 + r->len); } /* trees are trusted once checked: never forged */
        prev = r->hash; off += sizeof *r + r->len; }
    for (int i = 0; i < 2; i++) if (1088 + sizeof(DbSuper) <= n) { DbSuper *s = (DbSuper *)(b + 1024 + 64 * i); if (s->magic == DBS_SUPM) s->hash = hbytes((u8 *)s + 16, sizeof *s - 16); }
}
static void fix_backup(u8 *b, size_t n) {
    if (n < sizeof(BkHdr)) return; BkHdr *h = (BkHdr *)b; h->self = hbytes(h, offsetof(BkHdr, self));
    H c = h->self; u64 at = sizeof(BkHdr), nf = 0, nr = 0;
    while (at + sizeof(BkFrame) <= n) { BkFrame *f = (BkFrame *)(b + at); u64 p = at + sizeof *f; if (f->nbytes > n - p) break;
        if (!f->nrec) { if (f->nbytes == sizeof(BkEnd)) { BkEnd *e = (BkEnd *)(b + p); e->chain = c; e->nframes = nf; e->nrec = nr; } f->hash = hbytes(b + p, f->nbytes); break; }
        f->hash = hbytes(b + p, f->nbytes); c = bk_chain(c, f); nf++; nr += f->nrec; at = p + f->nbytes; }
}

/* ---- targets: run one input (in the child) */
static Def *fz_h;
static void setup_http(const char *file) {
    char *files[1] = { (char *)file }; load_files(files, 1);
    srv_h = fz_h = defs[intern("handle", 6)]; if (!srv_h || srv_h->np != 1) die("fuzz: %s has no (def handle ((req R)) S)", file);
    srv_req = defs[telem[srv_h->pty[0]]]; srv_res = defs[telem[srv_h->rty]];
    double tc; compile_all(0, &tc);
    struct sigaction sa = { 0 }; sa.sa_handler = srv_trap; sa.sa_flags = SA_NODEFER; sigaction(SIGILL, &sa, 0); sigaction(SIGTRAP, &sa, 0);
}
static char *full_seed; /* backup: the unmutated full backup an incremental input is restored on top of */
static void fz_run(u8 *b, size_t n) {
    char p[4200]; arena_reset();
    if (fz_t == 0) { Conn c = { 0 }; c.fd = -1; c.in = xmalloc(n ? n : 1); memcpy(c.in, b, n); c.nin = c.capin = n; process(&c); free(c.in); free(c.out); return; }
    if (fz_t == 1) { snprintf(p, sizeof p, "%s/in.db", fz_dir); fz_spit(p, b, n); DbFile f; fz_walk(dbfile_open(&f, p, 1, 1)); return; }
    if (fz_t == 2) { snprintf(p, sizeof p, "%s/in", fz_dir); mkdir(p, 0755); snprintf(p, sizeof p, "%s/in/data", fz_dir); fz_spit(p, b, n); snprintf(p, sizeof p, "%s/in", fz_dir); fz_walk(dbstore_open(p, 0, 1, 0, 1)); return; }
    snprintf(p, sizeof p, "%s/in.pbk", fz_dir); fz_spit(p, b, n);
    char *one[1] = { p }, *two[2] = { full_seed, p }; BkState s; u64 q; char err[512];
    i64 r = bk_restore(one, 1, 0, &s, &q, err); if (r > 0) { fz_walk(r); db_release(r); }
    r = bk_restore(two, 2, 0, &s, &q, err); if (r > 0) { fz_walk(r); db_release(r); }
}

/* ---- seeds */
typedef struct { u8 *b; size_t n; } In;
static In *fz_corp; static int fz_ncorp, fz_capcorp;
static void fz_add(const u8 *b, size_t n) { if (fz_ncorp == fz_capcorp) { fz_capcorp = fz_capcorp ? 2 * fz_capcorp : 64; fz_corp = realloc(fz_corp, fz_capcorp * sizeof *fz_corp); } fz_corp[fz_ncorp].b = xmalloc(n ? n : 1); memcpy(fz_corp[fz_ncorp].b, b, n); fz_corp[fz_ncorp++].n = n; }
static void fz_add_file(const char *p) { size_t n; u8 *b = fz_slurp(p, &n); fz_add(b, n); free(b); }
static void dbfile_commit_n(DbFile *f, i64 *root, int from, int to, int del) {
    arena_reset(); i64 x = *root; char k[32], v[64];
    for (int i = from; i < to; i++) { snprintf(k, sizeof k, "k/%05d", i * 7919 % 1000); if (del && i % 3 == 0) x = db_del(x, fz_ablk(k)); else { snprintf(v, sizeof v, "{\"v\":%d}", i); x = db_put(x, fz_ablk(k), fz_ablk(v)); } }
    i64 kp = db_keep(x); db_release(*root); *root = kp; dbfile_commit(f, kp); arena_reset();
}
/* seeds are built in a child so the parent's store, heap and dbmaps stay clean for the fuzz children */
static void fz_seeds(void) {
    char p[4200], q[4200];
    if (fz_t == 0) {
        static const char *reqs[] = {
            "GET / HTTP/1.1\r\nHost: x\r\n\r\n",
            "GET /users/42?x=1&y=2 HTTP/1.1\r\nHost: localhost\r\nUser-Agent: fuzz\r\nConnection: keep-alive\r\n\r\nGET /health HTTP/1.1\r\n\r\n",
            "POST /echo HTTP/1.1\r\nContent-Length: 5\r\nContent-Type: text/plain\r\n\r\nhello",
            "POST /users HTTP/1.0\r\ncontent-length: 11\r\nconnection: close\r\n\r\n{\"name\":\"a\"}",
            "PUT /x HTTP/1.1\r\nContent-Length: 0\r\n\r\nDELETE /x HTTP/1.1\r\n\r\n" };
        for (size_t i = 0; i < sizeof reqs / sizeof *reqs; i++) fz_add((const u8 *)reqs[i], strlen(reqs[i]));
        return; }
    pid_t c = fork();
    if (!c) {
        if (fz_t == 1 || fz_t == 3) { snprintf(p, sizeof p, "%s/seed.db", fz_dir); unlink(p); DbFile f; i64 root = dbfile_open(&f, p, 1, 1);
            for (int i = 0; i < 12; i++) dbfile_commit_n(&f, &root, i * 25, i * 25 + 40, i > 4);
            if (fz_t == 3) { DbFile g; dbfile_open(&g, p, 0, 1); DbRoot rr, br; char err[512] = ""; BkEnd e0, e1; BkR rd;
                if (!bk_root_at(&g, 6, &br) || !bk_root_at(&g, g.seq, &rr)) _exit(2);
                snprintf(q, sizeof q, "%s/seed.full.pbk", fz_dir); if (!bk_write(q, BK_FULL, bk_root_ptr(&g, &br), br.seq, br.self, 0, 0, 0, &e0, err)) { fprintf(stderr, "%s\n", err); _exit(2); }
                if (!bk_open(&rd, q, err)) _exit(2); BkHdr h0 = rd.h; bk_close(&rd);
                snprintf(q, sizeof q, "%s/seed.inc.pbk", fz_dir); if (!bk_write(q, BK_INC, bk_root_ptr(&g, &rr), rr.seq, rr.self, &h0, &e0, bk_root_ptr(&g, &br), &e1, err)) { fprintf(stderr, "%s\n", err); _exit(2); } }
            _exit(0); }
        snprintf(p, sizeof p, "%s/seed", fz_dir); snprintf(q, sizeof q, "rm -rf %s", p); if (system(q)) {}
        dbs_ckpt_bytes = 2048; dbstore_open(p, 0, 1, 0, 1); char k[32], v[64];
        for (int j = 0; j < 40; j++) { DbSnap s = dbs_snap(); arena_reset(); i64 x = s.root;
            for (int i = 0; i < 6; i++) { snprintf(k, sizeof k, "k/%04d", (j * 6 + i) * 37 % 200); if (j > 20 && i == 0) x = db_del(x, fz_ablk(k)); else { snprintf(v, sizeof v, "{\"v\":%d}", j); x = db_put(x, fz_ablk(k), fz_ablk(v)); } }
            dbs_lock(); u64 c2 = dbs_commit(s.root, x); dbs_unlock(); dbs_unpin(); dbs_sync(c2); }
        _exit(0); }
    int st; waitpid(c, &st, 0); if (!WIFEXITED(st) || WEXITSTATUS(st)) die("fuzz: building %s seeds failed", fz_names[fz_t]);
    if (fz_t == 1) { snprintf(p, sizeof p, "%s/seed.db", fz_dir); fz_add_file(p); }
    if (fz_t == 2) { snprintf(p, sizeof p, "%s/seed/data", fz_dir); fz_add_file(p); }
    if (fz_t == 3) { snprintf(p, sizeof p, "%s/seed.full.pbk", fz_dir); fz_add_file(p); full_seed = strdup(p); snprintf(p, sizeof p, "%s/seed.inc.pbk", fz_dir); fz_add_file(p); }
}

/* ---- mutation */
static const i64 fz_int[] = { 0, 1, -1, 7, 8, 16, 64, 80, 127, 128, 255, 256, 4096, 65535, 65536, 0x7fffffff, -0x80000000LL, 0x7fffffffffffffffLL };
static size_t fz_mutate(u8 *b, size_t n, size_t cap) {
    int k = 1 + fz_rnd() % 6;
    for (int m = 0; m < k; m++) { size_t at = n ? fz_rnd() % n : 0;
        switch (fz_rnd() % 10) {
        case 0: if (n) b[at] ^= 1 << (fz_rnd() % 8); break;
        case 1: if (n) b[at] = fz_rnd(); break;
        case 2: if (n >= 8) { i64 v = fz_int[fz_rnd() % (sizeof fz_int / sizeof *fz_int)]; at &= ~7UL; if (at + 8 <= n) memcpy(b + at, &v, 8); } break;
        case 3: if (n) { i64 v = fz_int[fz_rnd() % (sizeof fz_int / sizeof *fz_int)]; int w = 1 << (fz_rnd() % 3); if (at + w <= n) memcpy(b + at, &v, w); } break;
        case 4: { size_t l = 1 + fz_rnd() % 16; if (n + l <= cap) { memmove(b + at + l, b + at, n - at); for (size_t i = 0; i < l; i++) b[at + i] = fz_t == 0 ? " \r\n:0123456789aZ/?%"[fz_rnd() % 19] : fz_rnd(); n += l; } } break;
        case 5: if (n) { size_t l = 1 + fz_rnd() % (n - at < 64 ? n - at : 64); memmove(b + at, b + at + l, n - at - l); n -= l; } break;
        case 6: if (n) { size_t l = 1 + fz_rnd() % 32, from = fz_rnd() % n; if (from + l > n) l = n - from; if (n + l <= cap) { memmove(b + at + l, b + at, n - at); memmove(b + at, b + from + (from >= at ? l : 0), l); n += l; } } break;
        case 7: if (n) n = at; break;
        case 8: { In *o = &fz_corp[fz_rnd() % fz_ncorp]; if (o->n) { size_t from = fz_rnd() % o->n, l = 1 + fz_rnd() % 64; if (from + l > o->n) l = o->n - from; if (at + l <= cap) { memcpy(b + at, o->b + from, l); if (at + l > n) n = at + l; } } } break;
        case 9: if (fz_t == 0 && n + 24 <= cap) { static const char *t[] = { "Content-Length: ", "\r\n\r\n", "connection: close\r\n", "HTTP/1.0", "-1", "99999999999999999999", "\r\n" }; const char *s = t[fz_rnd() % 7]; size_t l = strlen(s); memmove(b + at + l, b + at, n - at); memcpy(b + at, s, l); n += l; } break; }
    }
    return n;
}
static void fz_fixup(u8 *b, size_t n) { if (fz_t == 2) fix_dbstore(b, n); else if (fz_t == 3) fix_backup(b, n); }

/* ---- the loop: fork per input; an input that lights a new (edge, hit-count bucket) joins the corpus */
static u8 fz_seen[1 << 16];
static int fz_bucket(u8 c) { return c == 0 ? 0 : c == 1 ? 1 : c == 2 ? 2 : c == 3 ? 4 : c < 8 ? 8 : c < 16 ? 16 : c < 32 ? 32 : c < 128 ? 64 : 128; }
static int fz_news(void) { int nw = 0; for (int i = 0; i < 1 << 16; i++) if (fz_cov[i]) { int bb = fz_bucket(fz_cov[i]); if (!(fz_seen[i] & bb)) { fz_seen[i] |= bb; nw++; } } return nw; }
/* 0 ok or clean refusal, 1 sanitizer report, 2 other crash or hang */
static int fz_exec(u8 *b, size_t n) {
    memset(fz_cov, 0, 1 << 16); pid_t c = fork();
    if (!c) { int dn = open("/dev/null", O_WRONLY); dup2(dn, 2); dup2(dn, 1); alarm(5); fz_run(b, n); _exit(0); }
    int st; waitpid(c, &st, 0);
    if (WIFEXITED(st)) return WEXITSTATUS(st) == 99 ? 1 : 0; /* 1: die() refused the input, which is fine */
    return 2;
}
int main(int argc, char **argv) {
    if (argc < 3) die("usage: build/fuzz http|dbfile|dbstore|backup SECS [OUTDIR] | build/fuzz TARGET --run FILE");
    for (fz_t = 0; fz_t < 4 && strcmp(argv[1], fz_names[fz_t]); fz_t++) {} if (fz_t == 4) die("fuzz: unknown target %s", argv[1]);
    pack_open(); sym_init(); runtime_init(); db_init();
    const char *out = argc > 3 && strcmp(argv[2], "--run") ? argv[3] : "build"; snprintf(fz_dir, sizeof fz_dir, "%s/fuzz-%s.work", out, fz_names[fz_t]); mkdir(out, 0755); mkdir(fz_dir, 0755);
    if (fz_t == 0) setup_http(getenv("FUZZ_WEB") ? getenv("FUZZ_WEB") : "examples/web.pure");
    if (!strcmp(argv[2], "--run")) { if (argc < 4) die("--run FILE"); if (fz_t == 3) fz_seeds(); size_t n; u8 *b = fz_slurp(argv[3], &n); snprintf(fz_dir, sizeof fz_dir, "%s", "/tmp"); fz_run(b, n); printf("no report\n"); return 0; }
    double secs = atof(argv[2]); fz_rng ^= (u64)getpid() << 20 ^ (u64)(now() * 1e6);
    fz_cov = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0); if (fz_cov == MAP_FAILED) die("mmap");
    fz_seeds(); int nseed = fz_ncorp;
    for (int i = 0; i < nseed; i++) { if (fz_exec(fz_corp[i].b, fz_corp[i].n)) die("fuzz: seed %d of %s fails on its own", i, fz_names[fz_t]); fz_news(); }
    size_t cap = 0; for (int i = 0; i < fz_ncorp; i++) if (fz_corp[i].n > cap) cap = fz_corp[i].n; cap = cap * 2 + 4096; u8 *b = xmalloc(cap);
    u64 execs = 0, fixed = 0; int finds = 0, other = 0, nfixr = 0; double t0 = now(), tl = t0;
    while (now() - t0 < secs) {
        In *s = &fz_corp[fz_rnd() % fz_ncorp]; memcpy(b, s->b, s->n); size_t n = fz_mutate(b, s->n, cap);
        int fx = fz_t >= 2 && (fz_rnd() & 1); if (fx) { fz_fixup(b, n); fixed++; }
        int r = fz_exec(b, n); execs++;
        if (r) { char p[4200]; snprintf(p, sizeof p, "%s/fuzz-%s-%s%s-%d", out, fz_names[fz_t], r == 1 ? "report" : "crash", fx ? "-fixed" : "", r == 1 ? finds : other); if (finds + other < 50) fz_spit(p, b, n);
            if (fx) nfixr++;
            if (r == 1) finds++; else other++;
            if (finds + other <= 5) fprintf(stderr, "fuzz %s: %s, input saved to %s (replay: build/fuzz %s --run %s)\n", fz_names[fz_t], r == 1 ? "sanitizer report" : "crash or hang", p, fz_names[fz_t], p); }
        else if (fz_news()) fz_add(b, n);
        if (now() - tl > 10) { tl = now(); fprintf(stderr, "fuzz %s: %llu execs (%.0f/s), corpus %d, %d sanitizer reports, %d other crashes\n", fz_names[fz_t], (unsigned long long)execs, execs / (tl - t0), fz_ncorp, finds, other); }
    }
    int edges = 0; for (int i = 0; i < 1 << 16; i++) edges += fz_seen[i] != 0;
    printf("fuzz %s: %.0f s, %llu execs (%llu with hashes fixed), corpus %d (from %d seeds), %d edges, %d sanitizer reports, %d other crashes or hangs (%d of them with hashes fixed)\n",
           fz_names[fz_t], now() - t0, (unsigned long long)execs, (unsigned long long)fixed, fz_ncorp, nseed, edges, finds, other, nfixr);
    return finds + other ? 1 : 0;
}
