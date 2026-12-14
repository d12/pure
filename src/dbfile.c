/* ------------------------------------------------------------ the database on disk, fixtures, and read-set selection
 * The node log.  A database file is a 16-byte header, then commits appended one after another.  A commit
 * is the nodes and value blocks that are new since the last commit, children before parents, then one
 * root record.  Nodes on disk have exactly the in-memory layout (src/db.c): keys sit inside their node
 * and children and values are self-relative, so a mapping of the file at any address is a valid tree
 * and opening a database is finding one root record; nothing is decoded or copied.
 *
 * Crash safety.  Nothing is overwritten, so the only damage a crash can do is a torn tail.  A commit is
 * one write and one fdatasync; its root record carries the BLAKE3 hash of the commit's bytes and of
 * itself.  Recovery takes the last root record whose two hashes check, so a commit is either all there
 * (every node it names was written before the record, and the hash proves the bytes) or not there at all,
 * and the file is truncated back to that record.  Write order inside the commit does not matter because
 * the record is validated against the bytes, not trusted.
 *
 * Mapped nodes are immutable and uncounted, like string literals in machine code: commit and release
 * skip them (db_ours is false), and a committed heap node remembers where it was written (the high bits
 * of its heap block header), so each node is written once. */
#include <fcntl.h>
#include <stddef.h>
#define DBF_MAGIC 0x3130424445525550ULL  /* "PUREDB01" */
#define DBR_MAGIC 0x544f4f5245525550ULL  /* "PUREROOT" */
typedef struct { u64 magic, root, seq, count, start, pad; H data, self; } DbRoot; /* 80 bytes */
typedef struct { int fd; u8 *map; u64 mapn, end, seq; u64 dev, ino; Buf w; double tsync; u64 nsync, nbytes; } DbFile;
/* every mapping, so a pointer can be traced back to (file, offset): two mappings of one append-only file
 * agree on every offset both contain */
static struct { u8 *base; u64 n, dev, ino; } dbmaps[64]; static int ndbmaps;
static int dbmap_of(const void *p) { for (int i = 0; i < ndbmaps; i++) if ((const u8 *)p >= dbmaps[i].base && (const u8 *)p < dbmaps[i].base + dbmaps[i].n) return i; return -1; }
static int db_same(const void *a, const void *b) {
    if (a == b) return 1; int i = dbmap_of(a), j; if (i < 0 || (j = dbmap_of(b)) < 0) return 0;
    return dbmaps[i].dev == dbmaps[j].dev && dbmaps[i].ino == dbmaps[j].ino && (const u8 *)a - dbmaps[i].base == (const u8 *)b - dbmaps[j].base;
}
static int dbf_in(DbFile *f, const void *p) { return f->map && (const u8 *)p >= f->map && (const u8 *)p < f->map + f->mapn; }
static u64 dbf_put(DbFile *f, const void *p, size_t n) { u64 off = f->end + f->w.n; bput(&f->w, p, n); while (f->w.n & 7) bput(&f->w, "", 1); return off; }
static u64 dbf_blob(DbFile *f, i64 b) {
    if (dbf_in(f, (void *)b)) return (u8 *)b - f->map;
    int counted = db_ours((void *)b) && ((i64 *)b)[-1]; u64 *hd = (u64 *)b - 2; /* a heap value block: [class|offset][rc][len][data] */
    if (counted && *hd >> 16) return *hd >> 16;
    u64 off = dbf_put(f, (void *)b, 8 + *(i64 *)b); if (counted) *hd = (*hd & 0xffff) | off << 16; return off;
}
static u64 dbf_node(DbFile *f, DN *x) {
    if (dbf_in(f, x)) return (u8 *)x - f->map;
    u64 *hd = (u64 *)x - 1; int ours = db_ours(x); if (ours && *hd >> 16) return *hd >> 16;
    u64 c[DB_B]; for (int i = 0; i < x->n; i++) c[i] = x->leaf ? dbf_blob(f, DV(x, i)) : dbf_node(f, (DN *)DV(x, i));
    u64 off = f->end + f->w.n; size_t at = f->w.n; bput(&f->w, x, x->size); DN *y = (DN *)(f->w.p + at); y->rc = 0;
    for (int i = 0; i < x->n; i++) *DVP(y, i) = c[i] - (off + ((u8 *)DVP(y, i) - (u8 *)y));
    if (ours) *hd = (*hd & 0xffff) | off << 16; return off;
}
static int dbf_root_ok(DbFile *f, u64 at, DbRoot *r) {
    memcpy(r, f->map + at, sizeof *r); if (r->magic != DBR_MAGIC || r->start > at || r->start < 16 || (r->root && r->root >= at)) return 0;
    if (!heq(hbytes(r, offsetof(DbRoot, self)), r->self)) return 0;
    return heq(hbytes(f->map + r->start, at - r->start), r->data);
}
/* open (or create) a database file and return its last committed root, mapped in place */
static i64 dbfile_open(DbFile *f, const char *path, int writable, int quiet) {
    memset(f, 0, sizeof *f); f->fd = open(path, writable ? O_RDWR | O_CREAT : O_RDONLY, 0644); if (f->fd < 0) die("cannot open database %s", path);
    struct stat st; fstat(f->fd, &st); u64 size = st.st_size;
    if (!size && writable) { u64 h[2] = { DBF_MAGIC, 0 }; if (pwrite(f->fd, h, 16, 0) != 16 || os_datasync(f->fd)) die("cannot write %s", path); size = 16; }
    if (size < 16) die("%s: not a database file", path);
    f->map = mmap(NULL, size, PROT_READ, MAP_SHARED, f->fd, 0); if (f->map == MAP_FAILED) die("cannot map %s", path); f->mapn = size;
    if (*(u64 *)f->map != DBF_MAGIC) die("%s: not a database file", path);
    if (ndbmaps == 64) die("too many database files"); dbmaps[ndbmaps].base = f->map; dbmaps[ndbmaps].n = size; dbmaps[ndbmaps].dev = st.st_dev; dbmaps[ndbmaps++].ino = st.st_ino;
    f->dev = st.st_dev; f->ino = st.st_ino;
    DbRoot r = { 0 }; u64 at = size >= sizeof r ? (size - sizeof r) & ~7UL : 0, end = 16; i64 root = 0;
    for (; at >= 16; at -= 8) if (dbf_root_ok(f, at, &r)) { end = at + sizeof r; root = r.root ? (i64)(f->map + r.root) : 0; f->seq = r.seq; break; }
    if (end < size) { if (!quiet) fprintf(stderr, "%s: dropped %llu bytes of an incomplete commit after commit %llu\n", path, (unsigned long long)(size - end), (unsigned long long)f->seq);
        if (writable && ftruncate(f->fd, end)) die("cannot truncate %s", path); }
    f->end = end; return root;
}
static void dbfile_close(DbFile *f) {
    for (int i = 0; i < ndbmaps; i++) if (dbmaps[i].base == f->map) { dbmaps[i] = dbmaps[--ndbmaps]; break; }
    if (f->map) munmap(f->map, f->mapn); close(f->fd); free(f->w.p); f->map = NULL; f->fd = -1;
}
/* append everything root reaches that the file does not hold yet, then a root record; durable on return */
static void dbfile_commit(DbFile *f, i64 root) {
    f->w.n = 0; u64 start = f->end, ro = root ? dbf_node(f, (DN *)root) : 0;
    DbRoot r = { DBR_MAGIC, ro, ++f->seq, db_count(root), start, 0 }; r.data = hbytes(f->w.p, f->w.n); r.self = hbytes(&r, offsetof(DbRoot, self)); bput(&f->w, &r, sizeof r);
    double t0 = now(); if (pwrite(f->fd, f->w.p, f->w.n, f->end) != (ssize_t)f->w.n || os_datasync(f->fd)) die("database commit failed");
    f->tsync += now() - t0; f->nsync++; f->nbytes += f->w.n; f->end += f->w.n;
}

/* ---- fixtures: (fixture name "path") is a zero-argument function whose value is a database read from
 * a data file: a node log (opened in place) or text, a sequence of ("key" "value") pairs.  It is loaded
 * once, outside any test, so its loading code never enters a trace; its shallow hash is the content's
 * hash, and a test that calls it records that hash like any callee's.  The code is a C stub per fixture
 * slot that returns the installed version's root, so an edit is installed by put_def alone. */
#define DB_NFIX 64
static int fix_sym[DB_NFIX], nfix; /* fixture paths are relative to the file that names them (fix_dir, src/store.c) */
#define FIXN X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15) X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) X(24) X(25) X(26) X(27) X(28) X(29) X(30) X(31) \
    X(32) X(33) X(34) X(35) X(36) X(37) X(38) X(39) X(40) X(41) X(42) X(43) X(44) X(45) X(46) X(47) X(48) X(49) X(50) X(51) X(52) X(53) X(54) X(55) X(56) X(57) X(58) X(59) X(60) X(61) X(62) X(63)
#define X(i) static i64 fixp_##i(void) { return defs[fix_sym[i]]->froot; } static i64 fixt_##i(void) { ((volatile u8 *)TRACE)[fix_sym[i]] = 1; return defs[fix_sym[i]]->froot; }
FIXN
#undef X
#define X(i) fixp_##i,
static i64 (*fix_p[DB_NFIX])(void) = { FIXN };
#undef X
#define X(i) fixt_##i,
static i64 (*fix_t[DB_NFIX])(void) = { FIXN };
#undef X
static double fix_secs; /* time spent loading fixtures */
static i64 fix_text(const char *path, const char *text, size_t n) {
    const char *srp = rp, *srend = rend; rp = text; rend = text + n; i64 root = 0, base = 0; int k = 0; arena_reset();
    for (;;) { skipws(); if (rp >= rend) break; SxMark m = sx_mark(); SX *x = readx_go(); /* not readx: the (fixture ...) form being converted lives in the same arena */
        if (x->k != 2 || x->n != 2 || x->kid[0]->k != 3 || x->kid[1]->k != 3) die("%s: a fixture is a sequence of (\"key\" \"value\") pairs", path);
        i64 kb = (i64)db_alloc(8 + x->kid[0]->v), vb = (i64)db_alloc(8 + x->kid[1]->v); *(i64 *)kb = x->kid[0]->v; *(i64 *)vb = x->kid[1]->v; memcpy((u8 *)kb + 8, x->kid[0]->str, x->kid[0]->v); memcpy((u8 *)vb + 8, x->kid[1]->str, x->kid[1]->v);
        i64 c = db_count(root); root = db_put(root, kb, vb); if (db_count(root) == c) die("%s: key %.*s is given twice", path, (int)x->kid[0]->v, x->kid[0]->str);
        for (int i = 0; i < 2; i++) free(x->kid[i]->str); sx_release(m);
        if (++k % 1000 == 0) { i64 kept = db_keep(root); db_release(base); arena_reset(); root = base = kept; } } /* commit every 1000 pairs: a small arena */
    i64 kept = db_keep(root); db_release(base); arena_reset(); rp = srp; rend = srend; return kept;
}
static void db_fixture_parse(Def *d, SX *f) {
    if (f->n != 3 || f->kid[2]->k != 3) die("(fixture name \"path\")");
    char path[4096]; const char *p = (const char *)f->kid[2]->str; int pl = f->kid[2]->v;
    if (p[0] == '/' || !fix_dir) snprintf(path, sizeof path, "%.*s", pl, p); else snprintf(path, sizeof path, "%s/%.*s", fix_dir, pl, p);
    int ix = 0; while (ix < nfix && fix_sym[ix] != d->sym) ix++;
    if (ix == nfix) { if (nfix == DB_NFIX) die("more than %d fixtures", DB_NFIX); fix_sym[nfix++] = d->sym; }
    double t0 = now(); size_t n; char *s = read_file(path, &n);
    if (n >= 16 && *(u64 *)s == DBF_MAGIC) { DbFile *df = xmalloc(sizeof *df); d->froot = dbfile_open(df, path, 0, 0); /* identity: the root record */
        Buf b = { 0 }; bprintf(&b, "fixture-log %llu %llu ", (unsigned long long)df->seq, (unsigned long long)df->end); bput(&b, df->map + df->end - sizeof(DbRoot), sizeof(DbRoot)); d->sh = hbytes(b.p, b.n); free(b.p); }
    else { d->froot = fix_text(path, s, n); Buf b = { 0 }; bput(&b, "fixture-text ", 13); bput(&b, s, n); d->sh = hbytes(b.p, b.n); free(b.p); }
    free(s); fix_secs += now() - t0;
    d->kind = D_FN; d->np = 0; d->rty = T_DB; d->fix = 1 + ix; d->body = NULL; d->ncallees = 0; d->callees = xmalloc(1);
    d->mk = d->sh; d->mk_state = 2; d->code[0] = fix_p[ix]; d->code[1] = fix_t[ix];
}

/* ---- diff: the keys at which two databases differ, sorted.  Both trees are walked in key order
 * together; when both walks stand at the first key of the same subtree (the same node in memory, or
 * the same offset of the same file) the whole subtree is skipped, so two versions of one database
 * cost time proportional to what changed between them. */
typedef struct { DN *n[24]; int i[24], h; } DbIt;
static void it_down(DbIt *t) { while (!t->n[t->h - 1]->leaf) { DN *c = (DN *)DV(t->n[t->h - 1], t->i[t->h - 1]); t->n[t->h] = c; t->i[t->h++] = 0; } }
static void it_init(DbIt *t, i64 root) { t->h = 0; if (root) { t->n[0] = (DN *)root; t->i[0] = 0; t->h = 1; it_down(t); } }
static void it_pop(DbIt *t, int l) { t->h = l; while (t->h) { int k = t->h - 1; if (++t->i[k] < t->n[k]->n) { it_down(t); return; } t->h--; } } /* past the subtree at depth l */
static void it_next(DbIt *t) { int k = t->h - 1; if (++t->i[k] < t->n[k]->n) return; it_pop(t, k); }
static int it_fresh(DbIt *t) { int l = t->h; while (l > 0 && t->i[l - 1] == 0) l--; return l; } /* shallowest depth whose subtree starts here */
static int blob_eq(i64 a, i64 b) { return a == b || (*(i64 *)a == *(i64 *)b && !memcmp((u8 *)a + 8, (u8 *)b + 8, *(i64 *)a)); }
static i64 *db_dk; static int db_dn, db_dcap; static u64 db_dvisits;
static void diff_add(i64 k) { if (db_dn == db_dcap) { db_dcap = db_dcap ? 2 * db_dcap : 64; db_dk = realloc(db_dk, db_dcap * sizeof(i64)); } db_dk[db_dn++] = key_copy(k); }
static int db_diff(i64 a, i64 b) {
    for (int i = 0; i < db_dn; i++) free((void *)db_dk[i]); db_dn = 0;
    DbIt x, y; it_init(&x, a); it_init(&y, b);
    u64 mark = arena_ctl[0]; /* copies out of compact leaves (src/dbstore.c's files) live until the next step */
    while (x.h && y.h) { db_dvisits++; arena_ctl[0] = mark;
        int fx = it_fresh(&x), fy = it_fresh(&y), skip = 0;
        for (int p = fx; p < x.h && !skip; p++) for (int q = fy; q < y.h; q++) if (db_same(x.n[p], y.n[q])) { it_pop(&x, p); it_pop(&y, q); skip = 1; break; }
        if (skip) continue;
        DN *lx = x.n[x.h - 1], *ly = y.n[y.h - 1]; int ix = x.i[x.h - 1], iy = y.i[y.h - 1], c = kcmp(dk(lx, ix), dk(ly, iy));
        if (c < 0) { diff_add(dk(lx, ix)); it_next(&x); }
        else if (c > 0) { diff_add(dk(ly, iy)); it_next(&y); }
        else { if (!blob_eq(dv(lx, ix), dv(ly, iy))) diff_add(dk(lx, ix)); it_next(&x); it_next(&y); } }
    for (; x.h; it_next(&x)) { arena_ctl[0] = mark; diff_add(dk(x.n[x.h - 1], x.i[x.h - 1])); }
    for (; y.h; it_next(&y)) { arena_ctl[0] = mark; diff_add(dk(y.n[y.h - 1], y.i[y.h - 1])); }
    arena_ctl[0] = mark;
    return db_dn;
}

/* ---- read sets kept per test.  A test whose only stale trace entry is a fixture reruns iff its read set
 * meets the fixture's diff (docs/db.md has the argument).  "all" stands for an unknown read set: after
 * an equivalence-proved edit the recorded set belongs to the old body, so it is widened to everything. */
typedef struct { DbRead *r; int n, all; } DbReads;
static DbReads *db_treads; static int db_ntreads;
static void db_reads_save(int ti) {
    if (ti >= db_ntreads) { int m = ti + 256; db_treads = realloc(db_treads, m * sizeof *db_treads); memset(db_treads + db_ntreads, 0, (m - db_ntreads) * sizeof *db_treads); db_ntreads = m; }
    DbReads *s = &db_treads[ti]; DbRead *o = s->r; int on = s->n;
    s->r = db_rlog; s->n = db_rlog_n; s->all = 0; db_rlog = o; db_rlog_n = on; db_rlog_cap = on; db_rlog_reset(); /* swap, then free the old set */
}
static int db_reads_empty(int ti) { return ti >= db_ntreads || (!db_treads[ti].all && !db_treads[ti].n); }
static void db_reads_widen(int ti) { if (ti < db_ntreads) db_treads[ti].all = 1; }
static int key_le(i64 a, i64 b) { return kcmp(a, b) <= 0; }
/* does test ti's read set contain a key of the current diff? */
static int db_reads_meet(int ti) {
    if (ti >= db_ntreads || !db_dn) return ti >= db_ntreads ? db_dn > 0 : 0; DbReads *s = &db_treads[ti]; if (s->all) return 1;
    for (int i = 0; i < s->n; i++) { i64 lo = s->r[i].lo, hi = s->r[i].hi;
        int a = 0, b = db_dn; if (lo) while (a < b) { int m = (a + b) / 2; if (kcmp(db_dk[m], lo) < 0) a = m + 1; else b = m; } /* first changed key >= lo */
        if (a < db_dn && (!hi || key_le(db_dk[a], hi))) return 1; }
    return 0;
}
/* after a full rerun of ti: is the read log the recorded one?  (exact equality: runs are deterministic) */
static int db_reads_match(int ti) {
    if (ti >= db_ntreads) return db_rlog_n == 0; DbReads *s = &db_treads[ti]; if (s->all) return 1; if (s->n != db_rlog_n) return 0;
    for (int i = 0; i < s->n; i++) { DbRead *p = &s->r[i], *q = &db_rlog[i];
        if (!p->lo != !q->lo || !p->hi != !q->hi || (p->lo && kcmp(p->lo, q->lo)) || (p->hi && kcmp(p->hi, q->hi))) return 0; }
    return 1;
}
static void db_print_test_reads(int ti) { if (ti < db_ntreads && db_treads[ti].n) { printf("%s\n", sym_name[tests[ti].sym]); db_print_set(stdout, db_treads[ti].r, db_treads[ti].n); } }
