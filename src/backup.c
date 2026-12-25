/* ------------------------------------------------------------ backups: logical export, verify, restore (docs/backup.md)
 * A backup is a logical, versioned, self-describing stream of the database's (key, value) pairs in key
 * order, taken from one root record of a node log (src/dbfile.c).  The log is append-only and a root
 * record names an immutable tree, so a backup is consistent while the server keeps committing: the
 * exporter maps the file read-only, picks a root, and walks it.  Nothing is locked or copied first.
 *
 * Why logical rather than a copy of the log: the log carries every old version and the engine's node
 * layout; a logical stream is as small as the live data, readable by any later engine, and restores by
 * a bottom-up bulk load (sorted input, no searches, no splits) into a fresh, compact log.
 *
 * An incremental backup holds exactly the keys whose values differ between its base's root and its own
 * (puts and deletes, in key order), found by walking both trees together and skipping shared subtrees,
 * so its cost is proportional to what changed.  A chain (full, inc, inc, ...) restores by one k-way merge
 * in which the newest file wins each key, then one bulk load.
 *
 * Integrity, end to end.  Every frame (<= 64 KB of records) carries the BLAKE3 hash of its bytes, frames
 * are chained (header hash, then each frame header) into the trailer, so a flipped, dropped, reordered or
 * truncated byte fails verification.  The trailer also holds the state of the database after the file:
 * its key count and the sum (mod 2^64, per 64-bit lane) of BLAKE3(klen, key, value) over its entries.  A
 * sum is updated by an incremental in O(changes) (subtract what it removed, add what it put), and restore
 * recomputes it over every entry it loads, so a restored database is checked against the source's
 * contents, not just against the files' bytes.  Chains are linked by the base's root-record hash, its
 * state and its sequence number, so a file cannot be applied to the wrong base. */
#include <dirent.h>
#include <errno.h>
#define BK_MAGIC 0x314B414245525550ULL /* "PUREBAK1" */
#define BK_VERSION 1
#define BK_FRAME (64 << 10)
enum { BK_FULL = 1, BK_INC = 2, BK_PUT = 1, BK_DEL = 2 };
/* all fields little-endian (both targets are): 128 bytes */
typedef struct { u64 magic; u32 version, kind; u64 seq, base_seq, time_ns, build; H src, base_src, base_state; u64 base_count, pad; H self; } BkHdr;
typedef struct { u32 nrec, nbytes; H hash; } BkFrame; /* nrec == 0: the trailer, nbytes == sizeof(BkEnd) */
typedef struct { u64 nrec, nframes, count; H state, chain; u64 pad; } BkEnd;
typedef struct { u64 count; H sum; } BkState;

static Buf bk_eb; /* scratch for entry hashes */
static void bk_st(BkState *s, const u8 *k, i64 kl, const u8 *v, i64 vl, int sign) {
    bk_eb.n = 0; bput(&bk_eb, &kl, 8); bput(&bk_eb, k, kl); bput(&bk_eb, v, vl); H h = hbytes(bk_eb.p, bk_eb.n);
    if (sign > 0) { s->sum.a += h.a; s->sum.b += h.b; s->count++; } else { s->sum.a -= h.a; s->sum.b -= h.b; s->count--; }
}
static void bk_stb(BkState *s, i64 k, i64 v, int sign) { bk_st(s, (u8 *)k + 8, *(i64 *)k, (u8 *)v + 8, *(i64 *)v, sign); }
static H bk_chain(H c, const BkFrame *f) { u8 b[16 + sizeof *f]; memcpy(b, &c, 16); memcpy(b + 16, f, sizeof *f); return hbytes(b, sizeof b); }
static int bk_wall(int fd, const void *p, size_t n) {
    for (const u8 *q = p; n;) { ssize_t w = write(fd, q, n); if (w < 0) { if (errno == EINTR) continue; return -1; } q += w; n -= w; }
    return 0;
}

/* ---- writer */
typedef struct { int fd, err; Buf b; u32 nrec; i64 pk; H chain; BkEnd end; } BkW;
static void bk_flush(BkW *w) {
    if (!w->nrec) return; BkFrame *f = (BkFrame *)w->b.p; f->nrec = w->nrec; f->nbytes = w->b.n - sizeof *f; f->hash = hbytes(w->b.p + sizeof *f, f->nbytes);
    w->chain = bk_chain(w->chain, f); if (bk_wall(w->fd, w->b.p, w->b.n)) w->err = 1;
    w->end.nframes++; w->b.n = sizeof *f; w->nrec = 0; w->pk = 0;
}
static void bk_varint(Buf *b, u64 v) { u8 t[10]; int n = 0; do { t[n++] = (v & 127) | (v > 127 ? 128 : 0); v >>= 7; } while (v); bput(b, t, n); }
/* one record: op, then the key as (bytes shared with the previous key of the frame, suffix), then the value */
static void bk_rec(BkW *w, int op, i64 k, i64 v) {
    i64 kl = *(i64 *)k, sh = 0; const u8 *kd = (u8 *)k + 8;
    if (w->pk) { i64 pl = *(i64 *)w->pk, m = pl < kl ? pl : kl; const u8 *pd = (u8 *)w->pk + 8; while (sh < m && pd[sh] == kd[sh]) sh++; }
    u8 o = op; bput(&w->b, &o, 1); bk_varint(&w->b, sh); bk_varint(&w->b, kl - sh); bput(&w->b, kd + sh, kl - sh);
    if (op == BK_PUT) { bk_varint(&w->b, *(i64 *)v); bput(&w->b, (u8 *)v + 8, *(i64 *)v); }
    static Buf pkb; pkb.n = 0; bput(&pkb, (void *)k, 8 + kl); w->pk = (i64)pkb.p; w->nrec++; w->end.nrec++; /* a copy: k may be scratch the next record reuses */
    if (w->b.n - sizeof(BkFrame) >= BK_FRAME) bk_flush(w);
}
/* a full backup: every entry of root */
static void bk_full(BkW *w, i64 root, BkState *s) {
    DbIt t; it_init(&t, root);
    static Buf ks, vs; /* compact leaves give copies */
    for (; t.h; it_next(&t)) { DN *x = t.n[t.h - 1]; int i = t.i[t.h - 1]; i64 k = dks(x, i, &ks), v = dvs(x, i, &vs); bk_rec(w, BK_PUT, k, v); bk_stb(s, k, v, 1); }
}
/* an incremental: the entries of b that differ from a, as puts and deletes; the walk is db_diff's, which
 * skips every subtree the two roots share (the same node in memory or the same offset of the same file) */
static void bk_inc(BkW *w, i64 a, i64 b, BkState *s) {
    DbIt x, y; it_init(&x, a); it_init(&y, b);
#define XK dk(x.n[x.h - 1], x.i[x.h - 1])
#define XV dv(x.n[x.h - 1], x.i[x.h - 1])
#define YK dk(y.n[y.h - 1], y.i[y.h - 1])
#define YV dv(y.n[y.h - 1], y.i[y.h - 1])
    u64 mark = arena_ctl[0]; /* copies out of compact leaves live until the next step */
    while (x.h && y.h) { arena_ctl[0] = mark;
        int fx = it_fresh(&x), fy = it_fresh(&y), skip = 0;
        for (int p = fx; p < x.h && !skip; p++) for (int q = fy; q < y.h; q++) if (db_same(x.n[p], y.n[q])) { it_pop(&x, p); it_pop(&y, q); skip = 1; break; }
        if (skip) continue;
        int c = kcmp(XK, YK);
        if (c < 0) { bk_rec(w, BK_DEL, XK, 0); bk_stb(s, XK, XV, -1); it_next(&x); }
        else if (c > 0) { bk_rec(w, BK_PUT, YK, YV); bk_stb(s, YK, YV, 1); it_next(&y); }
        else { if (!blob_eq(XV, YV)) { bk_rec(w, BK_PUT, YK, YV); bk_stb(s, XK, XV, -1); bk_stb(s, YK, YV, 1); } it_next(&x); it_next(&y); }
    }
    for (; x.h; it_next(&x)) { arena_ctl[0] = mark; bk_rec(w, BK_DEL, XK, 0); bk_stb(s, XK, XV, -1); }
    for (; y.h; it_next(&y)) { arena_ctl[0] = mark; bk_rec(w, BK_PUT, YK, YV); bk_stb(s, YK, YV, 1); }
    arena_ctl[0] = mark;
#undef XK
#undef XV
#undef YK
#undef YV
}

/* ---- the root record with a given sequence number.  Commits are contiguous (each starts where the
 * previous root record ends), so records are walked backward through r.start; only the chosen one has
 * its data hash checked. seq 0 is the empty database before the first commit. */
static int bk_root_at(DbFile *f, u64 seq, DbRoot *out) {
    memset(out, 0, sizeof *out); if (!seq) return 1;
    for (u64 at = f->end - sizeof(DbRoot); at >= 16 && at + sizeof(DbRoot) <= f->end;) {
        DbRoot r; memcpy(&r, f->map + at, sizeof r);
        if (r.magic != DBR_MAGIC || !heq(hbytes(&r, offsetof(DbRoot, self)), r.self) || r.seq < seq) return 0;
        if (r.seq == seq) { if (!dbf_root_ok(f, at, &r)) return 0; *out = r; return 1; }
        if (r.start < 16 + sizeof(DbRoot)) return 0; at = r.start - sizeof(DbRoot);
    }
    return 0;
}
static i64 bk_root_ptr(DbFile *f, DbRoot *r) { return r->root ? (i64)(f->map + r->root) : 0; }

/* ---- sources.  A database directory (src/dbstore.c, what `pure serve --db` writes) or a node log file
 * (src/dbfile.c, fixtures).  A commit's identity (src) is the hash of its record: in a directory the TXN
 * record of that commit (a checkpoint of the same commit is a different record, so it is used only when
 * there is no TXN, as after a restore); in a node log, its root record. */
typedef struct { i64 root; u64 seq; H src; } BkSrc;
static int bk_isdir(const char *p) { struct stat st; return !stat(p, &st) && S_ISDIR(st.st_mode); }
/* A commit is named by the hash of the record it was written as.  A checkpoint (every clean stop writes one) leaves that
 * record behind, so the superblock carries the name on: an incremental can still build on a backup taken before a restart. */
#define BK_TXN 0x54584eULL
/* the commit to export from a directory: the newest at or below at (0: any) and written at or before at_time
 * (0: any).  Records are walked by header and chain link (each one's prev is the stored hash of the one
 * before), which costs a header read per record; only the chosen record is hashed in full, and if it fails
 * (a commit being appended right now, or a torn tail) the commit before it is taken. */
static int bk_dbs_pick(const char *dir, u64 at, u64 at_time, u64 *seq, H *src, char *err) {
    char path[4200]; snprintf(path, sizeof path, "%s/data", dir); int fd = open(path, O_RDONLY); struct stat st;
    if (fd < 0 || fstat(fd, &st) || st.st_size < DBS_HDR) { if (fd >= 0) close(fd); snprintf(err, 256, "%s: not a database", path); return 0; }
    u64 size = st.st_size; u8 *m = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0); close(fd);
    if (m == MAP_FAILED || *(u64 *)m != DBS_MAGIC) { if (m != MAP_FAILED) munmap(m, size); snprintf(err, 256, "%s: not a database (magic)", path); return 0; }
    u64 cand[2] = { 0, 0 }, cs[2] = { 0, 0 }, id = 0, ids[2] = { 0, 0 }; H prev = { 0, 0 }; int first = 1; /* cand[0]: offset of the newest commit's record, cand[1]: the one before */
    /* from the newest checkpoint that is not past at: a file cut into segments has holes before it (src/dbstore.c,
     * Segments), and only the two checkpoints the superblocks name, with the log after them, are kept whole */
    u64 start = DBS_HDR, sh = ((u64 *)m)[3], bn = 0; int nsb = 0, got = 0; /* got: a small restored database's checkpoint starts at DBS_HDR itself */
    for (int i = 0; i < 2; i++) { DbSuper *s = (DbSuper *)(m + 1024 + 64 * i); if (s->magic != DBS_SUPM || !heq(hbytes((u8 *)s + 16, sizeof *s - 16), s->hash)) continue; nsb++;
        if (s->ckpt < DBS_HDR || s->ckpt + sizeof(DbRec) > size || (got && s->n < bn)) continue;
        DbRec *r = (DbRec *)(m + s->ckpt); if (r->kind != REC_CKPT || r->seq != s->seq || r->len > size - s->ckpt - sizeof *r || (at && s->seq > at) || (at_time && r->time > at_time)) continue;
        if (heq(hbytes((u8 *)r + 16, sizeof *r - 16 + r->len), r->hash)) { start = s->ckpt; bn = s->n; got = 1; id = s->pad[1]; } }
    if (!got && sh && nsb) { munmap(m, size); snprintf(err, 256, "%s: no checkpoint at or before the given commit or time is kept", path); return 0; }
    for (u64 off = start; off + sizeof(DbRec) <= size;) { DbRec *r = (DbRec *)(m + off);
        if (r->magic != DBS_RECM || r->kind < REC_TXN || r->kind > REC_NODES || r->len > size - off - sizeof *r || (r->len & 7) || (!first && !heq(r->prev, prev))) break;
        if ((at && r->seq > at) || (at_time && r->time > at_time)) break;
        if (r->kind == REC_TXN) id = r->hash.a;
        if (r->seq != cs[0]) { cand[1] = cand[0]; cs[1] = cs[0]; ids[1] = ids[0]; ids[0] = id; cand[0] = off; cs[0] = r->seq; } else if (r->kind != REC_NODES) cand[0] = off; /* a large checkpoint's NODES records precede its CKPT */
        prev = r->hash; first = 0; off += sizeof *r + r->len; }
    int ok = 0;
    for (int i = 0; i < 2 && !ok; i++) { if (!cs[i]) { if (!cand[i] && !at) { *seq = 0; *src = (H){ 0, 0 }; ok = 1; } break; }
        DbRec *r = (DbRec *)(m + cand[i]); if (heq(hbytes((u8 *)r + 16, sizeof *r - 16 + r->len), r->hash)) { *seq = r->seq; *src = ids[i] ? (H){ ids[i], BK_TXN } : r->hash; ok = 1; } }
    munmap(m, size);
    if (ok && at && *seq != at) ok = 0;
    if (!ok) snprintf(err, 256, "%s: no complete commit %s%llu", path, at ? "" : "at or before the given time, latest ", (unsigned long long)(at ? at : cs[0]));
    return ok;
}
static int bk_src_open(const char *path, u64 at, u64 at_time, BkSrc *s, char *err) {
    if (bk_isdir(path)) {
        if (!bk_dbs_pick(path, at, at_time, &s->seq, &s->src, err)) return 0;
        s->root = 0; if (!s->seq) return 1;
        s->root = dbstore_open(path, 0, 0, s->seq, 1); /* read-only: no lock, no truncation; safe beside a running server */
        if (dbs->seq != s->seq) { snprintf(err, 256, "%s: commit %llu could not be rebuilt (stopped at %llu)", path, (unsigned long long)s->seq, (unsigned long long)dbs->seq); return 0; }
        return 1; }
    if (at_time) { snprintf(err, 256, "%s: --at-time needs a database directory", path); return 0; }
    DbFile *f = xmalloc(sizeof *f); dbfile_open(f, path, 0, 1); DbRoot r; if (!at) at = f->seq;
    if (!bk_root_at(f, at, &r)) { snprintf(err, 256, "%s: no complete commit %llu", path, (unsigned long long)at); return 0; }
    s->root = bk_root_ptr(f, &r); s->seq = r.seq; s->src = r.self; return 1;
}

/* write one backup file atomically (temporary file, fsync, rename, fsync of the directory) */
/* root at commit seq (its identity src) as a full backup, or as an incremental over broot, the root the
 * base backup bh/be was taken from.  Sources are roots, not files: any store that can hand out a pinned
 * root per commit can be backed up. */
static int bk_write(const char *path, int kind, i64 root, u64 seq, H src, const BkHdr *bh, const BkEnd *be, i64 broot, BkEnd *out, char *err) {
    char tmp[4200]; snprintf(tmp, sizeof tmp, "%s.tmp.%d", path, getpid());
    BkW w = { 0 }; w.fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644); if (w.fd < 0) { snprintf(err, 256, "cannot create %s", tmp); return 0; }
    BkHdr h = { BK_MAGIC, BK_VERSION, kind, seq, 0, 0, PURE_BUILD_ID };
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); h.time_ns = ts.tv_sec * 1000000000ULL + ts.tv_nsec; h.src = src;
    BkState s = { 0 };
    if (kind == BK_INC) { h.base_seq = bh->seq; h.base_src = bh->src; h.base_state = be->state; h.base_count = be->count; s.count = be->count; s.sum = be->state; }
    h.self = hbytes(&h, offsetof(BkHdr, self)); if (bk_wall(w.fd, &h, sizeof h)) w.err = 1;
    w.chain = h.self; bput(&w.b, &(BkFrame){ 0 }, sizeof(BkFrame));
    if (kind == BK_FULL) bk_full(&w, root, &s); else bk_inc(&w, broot, root, &s);
    bk_flush(&w);
    w.end.count = s.count; w.end.state = s.sum; w.end.chain = w.chain;
    BkFrame t = { 0, sizeof(BkEnd), hbytes(&w.end, sizeof w.end) };
    if (bk_wall(w.fd, &t, sizeof t) || bk_wall(w.fd, &w.end, sizeof w.end) || fsync(w.fd)) w.err = 1;
    close(w.fd); free(w.b.p);
    if (w.err || rename(tmp, path)) { unlink(tmp); snprintf(err, 256, "cannot write %s", path); return 0; }
    char dir[4200]; snprintf(dir, sizeof dir, "%s", path); char *sl = strrchr(dir, '/'); if (sl) *sl = 0; else strcpy(dir, ".");
    int dfd = open(dir, O_RDONLY | O_DIRECTORY); if (dfd >= 0) { fsync(dfd); close(dfd); }
    if (s.count != (u64)db_count(root)) { snprintf(err, 256, "%s: state count %llu but the root holds %lld keys (wrong base?)", path, (unsigned long long)s.count, (long long)db_count(root)); return 0; }
    *out = w.end; return 1;
}

/* ---- reader: a mapped file, verified as a whole before any record is used */
typedef struct { const char *path; u8 *m; size_t n; BkHdr h; BkEnd e; u8 *fp, *p, *fe; u32 left; int op, done, fstart; Buf k, pk; const u8 *v; i64 vl; } BkR;
static int bk_open(BkR *R, const char *path, char *err) {
    memset(R, 0, sizeof *R); R->path = path; int fd = open(path, O_RDONLY); struct stat st;
    if (fd < 0 || fstat(fd, &st)) { snprintf(err, 256, "%s: cannot open", path); if (fd >= 0) close(fd); return 0; }
    R->n = st.st_size; if (R->n < sizeof(BkHdr) + sizeof(BkFrame) + sizeof(BkEnd)) { close(fd); snprintf(err, 256, "%s: too short for a backup", path); return 0; }
    R->m = mmap(NULL, R->n, PROT_READ, MAP_PRIVATE, fd, 0); close(fd); if (R->m == MAP_FAILED) { R->m = 0; snprintf(err, 256, "%s: cannot map", path); return 0; }
    madvise(R->m, R->n, MADV_SEQUENTIAL);
    memcpy(&R->h, R->m, sizeof R->h);
    if (R->h.magic != BK_MAGIC) { snprintf(err, 256, "%s: not a Pure backup", path); return 0; }
    if (R->h.version != BK_VERSION) { snprintf(err, 256, "%s: backup format version %u, this build reads %d", path, R->h.version, BK_VERSION); return 0; }
    if (!heq(hbytes(&R->h, offsetof(BkHdr, self)), R->h.self) || (R->h.kind != BK_FULL && R->h.kind != BK_INC)) { snprintf(err, 256, "%s: header checksum mismatch", path); return 0; }
    H c = R->h.self; u64 at = sizeof(BkHdr), nf = 0, nr = 0;
    for (;;) {
        if (at + sizeof(BkFrame) > R->n) { snprintf(err, 256, "%s: truncated after frame %llu", path, (unsigned long long)nf); return 0; }
        BkFrame f; memcpy(&f, R->m + at, sizeof f); at += sizeof f;
        if (f.nbytes > R->n - at) { snprintf(err, 256, "%s: frame %llu runs past the end", path, (unsigned long long)nf); return 0; }
        if (!heq(hbytes(R->m + at, f.nbytes), f.hash)) { snprintf(err, 256, "%s: checksum mismatch in frame %llu (offset %llu)", path, (unsigned long long)nf, (unsigned long long)at); return 0; }
        if (!f.nrec) {
            if (f.nbytes != sizeof(BkEnd) || at + f.nbytes != R->n) { snprintf(err, 256, "%s: malformed trailer", path); return 0; }
            memcpy(&R->e, R->m + at, sizeof R->e);
            if (!heq(R->e.chain, c) || R->e.nframes != nf || R->e.nrec != nr) { snprintf(err, 256, "%s: frames missing, reordered or replaced", path); return 0; }
            break; }
        c = bk_chain(c, &f); nf++; nr += f.nrec; at += f.nbytes;
    }
    R->fp = R->m + sizeof(BkHdr); return 1;
}
static void bk_close(BkR *R) { if (R->m) munmap(R->m, R->n); free(R->k.p); free(R->pk.p); R->m = 0; }
static int bk_uv(BkR *R, u64 *v) { *v = 0; for (int s = 0; s < 64; s += 7) { if (R->p >= R->fe) return 0; u8 c = *R->p++; *v |= (u64)(c & 127) << s; if (!(c & 128)) return 1; } return 0; }
/* the next record into R->k (a [len][data] block), R->op, R->v/R->vl: 1, 0 at the end, -1 if malformed.
 * Keys must ascend strictly across the whole file. */
static int bk_next(BkR *R) {
    if (R->done) return 0;
    if (!R->left) { BkFrame f; memcpy(&f, R->fp, sizeof f); if (!f.nrec) { R->done = 1; return 0; }
        R->p = R->fp + sizeof f; R->fe = R->p + f.nbytes; R->left = f.nrec; R->fp = R->fe; R->fstart = 1; }
    Buf t = R->pk; R->pk = R->k; R->k = t; /* the previous key moves to pk; the new one is built in k */
    i64 pl = R->pk.n ? *(i64 *)R->pk.p : -1; u64 sh, sl;
    if (R->p >= R->fe) return -1; R->op = *R->p++;
    if ((R->op != BK_PUT && R->op != BK_DEL) || !bk_uv(R, &sh) || !bk_uv(R, &sl) || sl > (u64)(R->fe - R->p)) return -1;
    if (sh && (R->fstart || sh > (u64)pl)) return -1; /* frames decode on their own: the first key of one shares nothing */
    R->fstart = 0;
    i64 kl = sh + sl; R->k.n = 0; bput(&R->k, &kl, 8); if (sh) bput(&R->k, R->pk.p + 8, sh); bput(&R->k, R->p, sl); R->p += sl;
    if (pl >= 0 && kcmp((i64)R->k.p, (i64)R->pk.p) <= 0) return -1;
    R->v = 0; R->vl = 0;
    if (R->op == BK_PUT) { u64 vl; if (!bk_uv(R, &vl) || vl > (u64)(R->fe - R->p)) return -1; R->v = R->p; R->vl = vl; R->p += vl; }
    if (--R->left == 0 && R->p != R->fe) return -1;
    return 1;
}

/* ---- bulk load: sorted entries, bottom-up.  Each level buffers up to 2B entries and emits a full node of
 * B when it reaches 2B, so every node but the last two of a level is full and those two share at least
 * B entries (each >= B/2): the invariants of src/db.c hold without a single split.  Nodes are built by
 * dn_new in the arena (reset after each) and copied into the committed heap with a count of one. */
typedef struct { i64 e[4 * DB_B]; int n; u64 emitted; } BkLv;
static BkLv bkl[24]; static int bknl;
/* restoring into a directory: every node goes into the file as soon as it is full, children before parents, so the
 * restore holds one path of the tree and an 8 MB record, whatever the database's size.  A child is then its file
 * offset and every key a private copy with, in the word before it, how many keys its subtree has: a node's first key
 * moves up to its parent.  Nothing names the nodes until
 * the state check has passed and bk_seal writes the checkpoint and its superblock. */
static Em *bk_em;
static u64 bk_emit(int leaf, int n, i64 *e) {
    i64 k[2 * DB_B], v[2 * DB_B], c = 0; u64 mark = arena_ctl[0], o; for (int i = 0; i < n; i++) { k[i] = e[2 * i]; v[i] = e[2 * i + 1]; c += leaf ? 1 : ((i64 *)k[i])[-1]; }
    if (leaf) { o = em_put_leaf(bk_em, n, k, v); for (int i = 0; i < n; i++) free((void *)v[i]); }
    else { DN *x = dn_new(0, n, e, c); em_room(bk_em, em_packed_size(x)); o = em_put_node(bk_em, x, (u64 *)v); }
    for (int i = 1; i < n; i++) free((i64 *)k[i] - 1);
    ((i64 *)k[0])[-1] = c; arena_ctl[0] = mark; return o;
}
static void bk_seal(u64 ro) {
    u64 begin = bk_em->begin, at = em_ckpt(bk_em, ro); DbLog *l = bk_em->l; dbs->prev = l->prev; dbs->end = l->end;
    dbs_fsync(); dbs_super(dbsf.fd, dbs->seq, at, dbs->nsuper + 1, dbs->live, dbs->txh); dbs_fsync(); dbs->nsuper++;
    dbs->ck_root = ro; dbs->ck_begin = begin; dbs->ck_bytes = l->end - begin; dbs->ckpt_off = at; dbs->root = ro ? (i64)(dbsf.map + ro) : 0;
}
static DN *bk_node(int leaf, int n, i64 *e) {
    u64 mark = arena_ctl[0]; DN *x = dn_new(leaf, n, e, -1), *y = heap_alloc(x->size); memcpy(y, x, x->size); y->rc = 1;
    for (int i = 0; i < n; i++) dv_set(y, i, DV(x, i)); arena_ctl[0] = mark; db_nodes_kept++;
    if (leaf) for (int i = 0; i < n; i++) free((void *)e[2 * i]); /* leaf keys were private copies; the node holds its own */
    return y;
}
/* n entries of level L as a node: what its parent holds for it, and in k0 the key */
static i64 bk_out(int L, int n, i64 *e, i64 *k0) {
    if (bk_em) { *k0 = e[0]; return bk_emit(L == 0, n, e); }
    DN *x = bk_node(L == 0, n, e); *k0 = DK(x, 0); return (i64)x;
}
static void bk_push(int L, i64 k, i64 v) {
    if (L == bknl) { if (L == 24) die("bulk load: tree too tall"); bknl++; bkl[L].n = 0; bkl[L].emitted = 0; }
    BkLv *l = &bkl[L]; l->e[2 * l->n] = k; l->e[2 * l->n + 1] = v; l->n++;
    if (l->n == 2 * DB_B) { i64 k0, x = bk_out(L, DB_B, l->e, &k0); memmove(l->e, l->e + 2 * DB_B, 16 * DB_B); l->n = DB_B; l->emitted++; bk_push(L + 1, k0, x); }
}
static void bk_load(const u8 *k, i64 kl, const u8 *v, i64 vl) {
    i64 *kb = bk_em ? (i64 *)xmalloc(16 + kl) + 1 : xmalloc(8 + kl); kb[0] = kl; memcpy(kb + 1, k, kl);
    if (bk_em) { i64 *vb = xmalloc(8 + vl); vb[0] = vl; memcpy(vb + 1, v, vl); bk_push(0, (i64)kb, (i64)vb); return; }
    i64 *vb = heap_alloc(16 + vl); vb[0] = 1; vb[1] = vl; memcpy(vb + 2, v, vl); /* a committed value block: [rc][len][data] */
    bk_push(0, (i64)kb, (i64)(vb + 1));
}
static i64 bk_finish(void) {
    for (int L = 0; L < bknl; L++) { BkLv *l = &bkl[L]; int n = l->n; i64 k0, k1;
        if (!l->emitted && L == bknl - 1 && n <= DB_B) { i64 r = n ? bk_out(L, n, l->e, &k0) : 0; if (n && bk_em) free((i64 *)k0 - 1); bknl = 0; return r; }
        l->n = 0; if (n <= DB_B) { i64 x = bk_out(L, n, l->e, &k0); bk_push(L + 1, k0, x); }
        else { int h = n / 2; i64 a = bk_out(L, h, l->e, &k0), b = bk_out(L, n - h, l->e + 2 * h, &k1); bk_push(L + 1, k0, a); bk_push(L + 1, k1, b); }
        l->emitted++; }
    bknl = 0; return 0;
}

static int bk_before(BkR *R, int a, int b) { int c = kcmp((i64)R[a].k.p, (i64)R[b].k.p); return c ? c < 0 : a > b; }
static void bk_sift(BkR *R, int *q, int m, int i) {
    for (int c; (c = 2 * i + 1) < m; i = c) { if (c + 1 < m && bk_before(R, q[c + 1], q[c])) c++; if (!bk_before(R, q[c], q[i])) return; int t = q[i]; q[i] = q[c]; q[c] = t; }
}
/* ---- restore a chain: verify every file and the links between them, merge (the newest file wins each
 * key; a delete drops it), bulk-load unless dry, and check the state of the result against the last
 * trailer.  Returns the root (in the committed heap) or -1 with err set. */
static i64 bk_restore(char **paths, int n, int dry, BkState *out, u64 *seq, char *err) {
    BkR *R = xcalloc(n, sizeof *R); i64 root = -1; BkState s = { 0 };
    for (int i = 0; i < n; i++) {
        if (!bk_open(&R[i], paths[i], err)) goto done;
        if (i == 0 && R[i].h.kind != BK_FULL) { snprintf(err, 256, "%s: a chain starts with a full backup", paths[i]); goto done; }
        if (i > 0 && (R[i].h.kind != BK_INC || R[i].h.base_seq != R[i - 1].h.seq || !heq(R[i].h.base_src, R[i - 1].h.src) || !heq(R[i].h.base_state, R[i - 1].e.state) || R[i].h.base_count != R[i - 1].e.count)) {
            snprintf(err, 256, "%s: not an incremental on top of %s", paths[i], paths[i - 1]); goto done; }
    }
    int *q = xmalloc(n * sizeof(int)), m = 0; /* a heap of the files by their next key, the newest first among equals: a day of minute files costs a full's record two comparisons, not one per file */
    for (int i = 0; i < n; i++) { int r = bk_next(&R[i]); if (r < 0) { snprintf(err, 256, "%s: malformed record", paths[i]); free(q); goto done; } if (r) q[m++] = i; }
    for (int i = m / 2; i-- > 0;) bk_sift(R, q, m, i);
    Buf wk = { 0 };
    while (m) {
        int w = q[0]; if (R[w].op == BK_PUT) { const u8 *k = (u8 *)R[w].k.p + 8; i64 kl = *(i64 *)R[w].k.p; bk_st(&s, k, kl, R[w].v, R[w].vl, 1); if (!dry) bk_load(k, kl, R[w].v, R[w].vl); }
        wk.n = 0; bput(&wk, R[w].k.p, R[w].k.n);
        while (m && !kcmp((i64)R[q[0]].k.p, (i64)wk.p)) { int r = bk_next(&R[q[0]]); if (r < 0) { snprintf(err, 256, "%s: malformed record", paths[q[0]]); free(wk.p); free(q); goto done; }
            if (!r) q[0] = q[--m]; if (m) bk_sift(R, q, m, 0); }
    }
    free(wk.p); free(q);
    root = dry ? 0 : bk_finish();
    if (s.count != R[n - 1].e.count || !heq(s.sum, R[n - 1].e.state)) {
        snprintf(err, 256, "restored state differs from %s's (%llu keys, want %llu): a file in the chain is not what its base says", paths[n - 1], (unsigned long long)s.count, (unsigned long long)R[n - 1].e.count);
        if (root > 0 && !bk_em) db_release(root); root = -1; goto done; }
    *out = s; *seq = R[n - 1].h.seq;
done:
    if (root < 0) bknl = 0;
    for (int i = 0; i < n; i++) bk_close(&R[i]); free(R); return root;
}

/* ---- a backup directory: files named SEQ.full.pbk and SEQ.inc.pbk (SEQ: the commit, 20 digits).  The
 * chain to a point T is the newest full at or below T and every incremental after it up to T. */
typedef struct { u64 seq; int kind; char name[64]; } BkFile;
static int bk_fcmp(const void *a, const void *b) { u64 x = ((BkFile *)a)->seq, y = ((BkFile *)b)->seq; return (x > y) - (x < y); }
static int bk_list(const char *dir, BkFile **out) {
    DIR *d = opendir(dir); if (!d) { *out = 0; return 0; } int n = 0, cap = 16; BkFile *f = xmalloc(cap * sizeof *f); struct dirent *e;
    while ((e = readdir(d))) { unsigned long long s; char k[8]; int len;
        if (sscanf(e->d_name, "%20llu.%4[a-z].pbk%n", &s, k, &len) != 2 || e->d_name[len] || (strcmp(k, "full") && strcmp(k, "inc"))) continue;
        if (n == cap) f = realloc(f, (cap *= 2) * sizeof *f); f[n].seq = s; f[n].kind = strcmp(k, "full") ? BK_INC : BK_FULL; snprintf(f[n].name, 64, "%s", e->d_name); n++; }
    closedir(d); qsort(f, n, sizeof *f, bk_fcmp); *out = f; return n;
}
static int bk_peek(const char *path, BkHdr *h) { int fd = open(path, O_RDONLY); int ok = fd >= 0 && read(fd, h, sizeof *h) == sizeof *h; if (fd >= 0) close(fd); return ok && h->magic == BK_MAGIC; }
/* the chain ending at the newest file at or below `to`: follow each incremental's base link back to a
 * full.  Links are read from the headers, not guessed from names, and restore checks them again. */
static int bk_chain_to(const char *dir, BkFile *f, int n, u64 to, char ***paths) {
    int at = -1; for (int i = 0; i < n && f[i].seq <= to; i++) if (at < 0 || f[i].seq > f[at].seq || f[i].kind == BK_FULL) at = i; /* a full beats an incremental of the same commit */
    char **p = xmalloc((n + 1) * sizeof(char *)); int m = 0;
    while (at >= 0) { p[m] = xmalloc(strlen(dir) + 70); sprintf(p[m], "%s/%s", dir, f[at].name); BkHdr h; if (!bk_peek(p[m], &h)) die("%s: not a Pure backup", p[m]); m++;
        if (h.kind == BK_FULL) break; int b = -1; for (int i = 0; i < n; i++) if (f[i].seq == h.base_seq && (b < 0 || f[i].kind == BK_FULL)) b = i;
        if (b < 0) die("%s: its base, a backup of commit %llu, is missing", p[m - 1], (unsigned long long)h.base_seq); at = b; }
    for (int i = 0; i < m / 2; i++) { char *t = p[i]; p[i] = p[m - 1 - i]; p[m - 1 - i] = t; }
    *paths = p; return m;
}
static void bk_hex(char *o, H h) { sprintf(o, "%016llx%016llx", (unsigned long long)h.a, (unsigned long long)h.b); }

/* ---- import: entries in any order, laid out as a TXN payload without tombstones ([len][key] then [len][value],
 * lengths 8-byte little-endian, each block padded to 8), from files or stdin.  Sorted here (radix on the first 8
 * key bytes, then the ties by key), a key given twice is refused, and the result is written bottom-up as a new
 * database at commit 1: the counterpart of COPY for an initial load. */
typedef struct { u64 pre; i64 k; } BkIe;
static int bk_iecmp(const void *a, const void *b) { const BkIe *x = a, *y = b; return x->pre != y->pre ? (x->pre > y->pre) - (x->pre < y->pre) : kcmp(x->k, y->k); }
static void bk_isort(BkIe *a, BkIe *t, u64 n) {
    u64 *c = xmalloc(65536 * 8); BkIe *src = a, *dst = t;
    for (int s = 0; s < 64; s += 16) { memset(c, 0, 65536 * 8); for (u64 i = 0; i < n; i++) c[(src[i].pre >> s) & 0xffff]++;
        int one = 0; for (int j = 0; j < 65536; j++) if (c[j] == n) one = 1; if (one) continue; /* every key has the same 16 bits here */
        u64 o = 0; for (int j = 0; j < 65536; j++) { u64 x = c[j]; c[j] = o; o += x; }
        for (u64 i = 0; i < n; i++) dst[c[(src[i].pre >> s) & 0xffff]++] = src[i];
        BkIe *x = src; src = dst; dst = x; }
    if (src != a) memcpy(a, src, n * sizeof *a); free(c);
    for (u64 i = 0, j; i < n; i = j) { for (j = i + 1; j < n && a[j].pre == a[i].pre; j++) {} if (j - i > 1) qsort(a + i, j - i, sizeof *a, bk_iecmp); }
}
static int bk_import(char **paths, int np, const char *o) {
    { char dp[4200]; struct stat st; snprintf(dp, sizeof dp, "%s/data", o); if (!stat(dp, &st)) die("%s exists: import writes a new database", dp); }
    double t0 = now(); typedef struct { const u8 *p; u64 n; } In; In *in = xcalloc(np, sizeof *in); u64 n = 0;
    for (int f = 0; f < np; f++) {
        if (!strcmp(paths[f], "-")) { size_t cap = 1 << 26, m = 0; u8 *b = xmalloc(cap); ssize_t r;
            while ((r = read(0, b + m, cap - m)) > 0) { m += r; if (m == cap) { b = realloc(b, cap *= 2); if (!b) die("oom"); } }
            in[f].p = b; in[f].n = m; }
        else { int fd = open(paths[f], O_RDONLY); struct stat st; if (fd < 0 || fstat(fd, &st)) die("cannot open %s", paths[f]);
            in[f].n = st.st_size; in[f].p = st.st_size ? mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0) : (u8 *)""; if (in[f].p == MAP_FAILED) die("cannot map %s", paths[f]); close(fd); }
        const u8 *p = in[f].p, *e = p + in[f].n;
        while (p < e) { if (e - p < 16) break; i64 kl = *(i64 *)p; if (kl < 0 || (u64)kl > (u64)(e - p) - 16) break; p += (8 + kl + 7) & ~7UL;
            i64 vl = *(i64 *)p; if (vl < 0 || (u64)vl > (u64)(e - p) - 8) break; p += (8 + vl + 7) & ~7UL; n++; }
        if (p != e) die("%s: malformed entry at byte %llu (want [len][key][len][value], 8-byte lengths, blocks padded to 8)", paths[f], (unsigned long long)(p - in[f].p));
    }
    double t1 = now(); BkIe *a = xmalloc((n ? n : 1) * sizeof *a), *t = xmalloc((n ? n : 1) * sizeof *t); u64 i = 0;
    for (int f = 0; f < np; f++) for (const u8 *p = in[f].p, *e = p + in[f].n; p < e; i++) { i64 kl = *(i64 *)p; a[i].k = (i64)p; a[i].pre = slice(p + 8, kl, 0); p += (8 + kl + 7) & ~7UL; p += (8 + *(i64 *)p + 7) & ~7UL; }
    bk_isort(a, t, n);
    i64 *kv = (i64 *)t; /* the scratch array becomes the (key, value) pairs */
    for (i = 0; i < n; i++) { if (i && !kcmp(a[i - 1].k, a[i].k)) { i64 k = a[i].k, kl = *(i64 *)k; fprintf(stderr, "import: key given twice: \"");
            for (i64 j = 0; j < kl && j < 64; j++) { u8 c = ((u8 *)k)[8 + j]; fprintf(stderr, c >= 32 && c < 127 && c != '"' && c != '\\' ? "%c" : "\\x%02x", c); } die("\""); }
        kv[2 * i] = a[i].k; kv[2 * i + 1] = a[i].k + ((8 + *(i64 *)a[i].k + 7) & ~7); }
    free(a); double t2 = now();
    dbs_build(o, 1, kv, n); double t3 = now();
    printf("imported %llu keys into %s: read %.3f s, sort %.3f s, build and write %.3f s\n", (unsigned long long)n, o, t1 - t0, t2 - t1, t3 - t2);
    return 0;
}

/* ---- pure backup ... */
static void bk_usage(void) {
    die("usage:\n"
        "  pure backup export DB (-o OUT | -d DIR) [--at SEQ | --at-time NS] [--since BACKUP] [--full-every K] [--keep-fulls K]\n"
        "      DB: a database directory (pure serve --db) or a node log file (fixtures); NS: CLOCK_REALTIME nanoseconds\n"
        "  pure backup verify FILE...                 every file on its own (frames, chain hash, order; state of a full)\n"
        "  pure backup restore (FILE... | -d DIR [--to SEQ]) [-o NEWDBDIR | --fixture NEWLOGFILE]   neither: verify the chain end to end only\n"
        "  pure backup list DIR\n"
        "  pure backup ship DIR URL [--ca FILE]       upload every file the bucket lacks, oldest first; URL https://BUCKET.s3.REGION.amazonaws.com/PREFIX\n"
        "  pure backup fetch URL DIR [--to COMMIT] [--all] [--ca FILE]   download the newest chain (then restore -d DIR), or every file; keys from AWS_ACCESS_KEY_ID, AWS_SECRET_ACCESS_KEY\n"
        "  pure backup import (FILE | -)... -o NEWDBDIR   a new database from entries in any order: [len][key][len][value], 8-byte lengths, padded to 8");
}
static int bk_ship(const char *dir, const char *url); static int bk_fetch(const char *url, const char *dir, u64 to, int all); static char cl_ca[1024];
static int backup_main(int argc, char **argv) {
    if (argc < 3) bk_usage(); const char *cmd = argv[2]; char err[512] = ""; arena_reset(); /* bulk load builds each node in the arena first */
    const char *o = 0, *dir = 0, *since = 0; u64 at = ~0ULL, to = ~0ULL, at_time = 0; const char *fix = 0; int full_every = 0, keep = 0, all = 0; char *pos[256]; int np = 0;
    for (int i = 3; i < argc; i++) {
        const char *a = argv[i]; const char *nx = i + 1 < argc ? argv[i + 1] : 0;
        if (!strcmp(a, "-o") && nx) o = argv[++i]; else if (!strcmp(a, "-d") && nx) dir = argv[++i]; else if (!strcmp(a, "--since") && nx) since = argv[++i];
        else if (!strcmp(a, "--at") && nx) at = strtoull(argv[++i], 0, 10); else if (!strcmp(a, "--to") && nx) to = strtoull(argv[++i], 0, 10);
        else if (!strcmp(a, "--at-time") && nx) at_time = strtoull(argv[++i], 0, 10); else if (!strcmp(a, "--fixture") && nx) fix = argv[++i];
        else if (!strcmp(a, "--full-every") && nx) full_every = atoi(argv[++i]); else if (!strcmp(a, "--keep-fulls") && nx) keep = atoi(argv[++i]);
        else if (!strcmp(a, "--all")) all = 1; else if (!strcmp(a, "--ca") && nx) snprintf(cl_ca, sizeof cl_ca, "%s", argv[++i]);
        else if (a[0] == '-' && a[1]) bk_usage(); else if (np < 256) pos[np++] = argv[i];
    }
    if (!strcmp(cmd, "export")) {
        if (np != 1 || (!o == !dir)) bk_usage();
        BkSrc t, bs; if (!bk_src_open(pos[0], at == ~0ULL ? 0 : at, at_time, &t, err)) die("%s", err); at = t.seq;
        BkR base; int inc = 0;
        const char *bpath = since; char bbuf[4200]; BkFile *fl = 0; int nfl = 0;
        if (dir) { mkdir(dir, 0755); nfl = bk_list(dir, &fl);
            if (nfl && fl[nfl - 1].seq == at) { BkHdr h; snprintf(bbuf, sizeof bbuf, "%s/%s", dir, fl[nfl - 1].name);
                if (bk_peek(bbuf, &h) && heq(h.src, t.src)) { printf("%s: commit %llu is already backed up\n", dir, (unsigned long long)at); return 0; } }
            int since_full = 0; for (int i = nfl - 1; i >= 0 && fl[i].kind == BK_INC; i--) since_full++;
            if (nfl && fl[nfl - 1].seq < at && (!full_every || since_full + 1 < full_every)) { snprintf(bbuf, sizeof bbuf, "%s/%s", dir, fl[nfl - 1].name); bpath = bbuf; } }
        if (bpath) {
            if (!bk_open(&base, bpath, err)) die("%s", err);
            if (base.h.seq <= at && bk_src_open(pos[0], base.h.seq, 0, &bs, err) && heq(bs.src, base.h.src) && (u64)db_count(bs.root) == base.e.count) inc = 1;
            else if (since) die("%s: its commit %llu is not in %s (compacted, restored, or another database): take a full backup", since, (unsigned long long)base.h.seq, pos[0]);
            else fprintf(stderr, "%s: the base's commit is not in this database any more; taking a full backup\n", bpath);
        }
        char path[4200]; if (dir) snprintf(path, sizeof path, "%s/%020llu.%s.pbk", dir, (unsigned long long)at, inc ? "inc" : "full"); else snprintf(path, sizeof path, "%s", o);
        BkEnd e; double t0 = now();
        if (!bk_write(path, inc ? BK_INC : BK_FULL, t.root, t.seq, t.src, inc ? &base.h : 0, inc ? &base.e : 0, inc ? bs.root : 0, &e, err)) die("%s", err);
        double dt = now() - t0; struct stat st; stat(path, &st); char hx[40]; bk_hex(hx, e.state);
        printf("%s: %s backup of commit %llu: %llu records, %llu keys, %lld bytes, state %s, %.3f s\n", path, inc ? "incremental" : "full", (unsigned long long)at,
               (unsigned long long)e.nrec, (unsigned long long)e.count, (long long)st.st_size, hx, dt);
        if (bpath) bk_close(&base);
        if (dir && keep > 0 && !inc) { /* retention: drop every file older than the keep-th newest full */
            free(fl); nfl = bk_list(dir, &fl); int seen = 0; u64 cut = 0;
            for (int i = nfl - 1; i >= 0; i--) if (fl[i].kind == BK_FULL && ++seen == keep) { cut = fl[i].seq; break; }
            for (int i = 0; i < nfl && seen == keep; i++) if (fl[i].seq < cut) { char p[4200]; snprintf(p, sizeof p, "%s/%s", dir, fl[i].name); unlink(p); } }
        free(fl); return 0;
    }
    if (!strcmp(cmd, "verify")) {
        if (!np) bk_usage(); int bad = 0;
        for (int i = 0; i < np; i++) { BkR R; double t0 = now();
            if (!bk_open(&R, pos[i], err)) { printf("BAD %s\n", err); bad++; continue; }
            BkState s = { 0 }; int r, nr = 0; while ((r = bk_next(&R)) > 0) { nr++; if (R.h.kind == BK_FULL) bk_st(&s, (u8 *)R.k.p + 8, *(i64 *)R.k.p, R.v, R.vl, 1); }
            if (r < 0) { printf("BAD %s: malformed record %d\n", pos[i], nr); bad++; }
            else if (R.h.kind == BK_FULL && (s.count != R.e.count || !heq(s.sum, R.e.state))) { printf("BAD %s: contents do not match the recorded state\n", pos[i]); bad++; }
            else { char hx[40]; bk_hex(hx, R.e.state); printf("ok %s: %s, commit %llu, %llu records in %llu frames, %llu keys after, state %s, format %u, %.3f s\n", pos[i], R.h.kind == BK_FULL ? "full" : "incremental",
                                    (unsigned long long)R.h.seq, (unsigned long long)R.e.nrec, (unsigned long long)R.e.nframes, (unsigned long long)R.e.count, hx, R.h.version, now() - t0);
                if (R.h.kind == BK_INC) printf("   base: commit %llu, %llu keys\n", (unsigned long long)R.h.base_seq, (unsigned long long)R.h.base_count); }
            bk_close(&R); }
        return bad != 0;
    }
    if (!strcmp(cmd, "restore")) {
        char **paths = pos; int n = np; BkFile *fl = 0;
        if (dir) { if (np) bk_usage(); int nfl = bk_list(dir, &fl); n = bk_chain_to(dir, fl, nfl, to, &paths); if (!n) die("%s: no full backup at or below commit %llu", dir, (unsigned long long)to); }
        if (!n) bk_usage();
        char dp[4200]; if (o) snprintf(dp, sizeof dp, "%s/data", o); struct stat st;
        if ((o && !stat(dp, &st)) || (fix && !stat(fix, &st))) die("%s exists: restore writes a new database", o && !stat(dp, &st) ? dp : fix);
        BkState s; u64 seq = 0; double t0 = now(); DbLog l; Em m = { 0 };
        if (o) { BkHdr h; if (!bk_peek(paths[n - 1], &h)) die("%s: not a Pure backup", paths[n - 1]); dbstore_open(o, 0, 1, 0, 1); dbs->seq = h.seq; dbs->txh = h.src.b == BK_TXN ? h.src.a : 0; /* the same commit: the chain goes on */
            l = (DbLog){ dbsf.fd, dbs->end, dbs->prev, dbs_segt, (int)dbs->fsh }; m = (Em){ &l, &dbs_em, h.seq, 1, dbsf.map, dbsf.mapn, dbs_segt, dbs->end, 0, 0 }; em_start(&m); bk_em = &m; }
        i64 root = bk_restore(paths, n, !o && !fix, &s, &seq, err); if (root < 0) { if (o) unlink(dp); die("restore failed: %s", err); }
        double tm = now() - t0, tw = 0;
        double t1 = now();
        if (fix) { DbFile f; dbfile_open(&f, fix, 1, 1); dbfile_commit(&f, root); dbfile_close(&f); } /* a node log: usable as (fixture name "path") */
        else if (o) { bk_seal(root); bk_em = 0; } /* one checkpoint at the backup's commit number: the next commit continues the sequence */
        tw = now() - t1; const char *dst = fix ? fix : o;
        char hx[40]; bk_hex(hx, s.sum);
        printf("%s %d file%s up to commit %llu: %llu keys, state %s verified; merge%s %.3f s%s", dst ? "restored" : "verified", n, n > 1 ? "s" : "", (unsigned long long)seq, (unsigned long long)s.count, hx, dst ? " and load" : "", tm, dst ? "" : "\n");
        if (dst) printf(", write %.3f s -> %s\n", tw, dst);
        return 0;
    }
    if (!strcmp(cmd, "import")) { if (!np || !o) bk_usage(); return bk_import(pos, np, o); }
    if (!strcmp(cmd, "ship")) { if (np != 2) bk_usage(); return bk_ship(pos[0], pos[1]); }
    if (!strcmp(cmd, "fetch")) { if (np != 2) bk_usage(); return bk_fetch(pos[0], pos[1], to, all); }
    if (!strcmp(cmd, "list")) {
        if (np != 1) bk_usage(); BkFile *fl; int n = bk_list(pos[0], &fl);
        for (int i = 0; i < n; i++) printf("%020llu %s %s\n", (unsigned long long)fl[i].seq, fl[i].kind == BK_FULL ? "full" : "inc ", fl[i].name);
        return 0;
    }
    bk_usage(); return 1;
}
