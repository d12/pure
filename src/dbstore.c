/* ------------------------------------------------------------ the production database: one directory, many workers
 * `pure serve FILES H --db DIR --workers N` keeps one database in DIR/data and serves it from N processes.
 * The design (docs/db.md, "The production database") in brief:
 *
 * One append-only file of records.  A 4 KB header holds two superblock slots, then records follow, each
 * [hash][magic][kind][len][seq][time][aux][prev hash] + payload, where hash is BLAKE3 over everything after
 * it and prev is the hash of the record before, so the records form a chain.  A TXN record is the logical
 * write set of one commit (the keys at which the new database differs from the one it replaced, each with
 * its new value or a tombstone); a CKPT record is the tree itself in the node log format of src/dbfile.c
 * (self-relative nodes, read in place) plus its root.  A commit costs one small record and, with every
 * other commit that arrives meanwhile, one fdatasync (group commit).  Node paths are written once per
 * checkpoint instead of once per commit, so a hot path (the root, a busy leaf) costs one write per
 * checkpoint, not one per commit.
 *
 * Recovery reads the superblock with the higher sequence number, maps the checkpoint it names, and replays
 * the TXN records after it.  It walks forward record by record, so a key or value that happens to contain
 * the bytes of a record is never parsed as one; it stops at the first record whose magic, length, chain or
 * hash is wrong (a torn or corrupt tail) and truncates there.  A commit is acknowledged only after the
 * fdatasync that covers its record, so every acknowledged commit survives a crash, and a reader never
 * answers from a version that is not yet durable either (it waits for the same group sync).
 *
 * Workers are processes (the arena and slot tables sit at fixed addresses, one per process).  Before the
 * fork, the store maps the committed heap and a control block MAP_SHARED, and the file over a large
 * reserved range, so every worker sees every committed node at the same address and self-relative
 * pointers between heap and file agree everywhere.  A request pins the current version (an epoch, with a
 * seqlock-protected root) and runs the handler on it without any lock: reads never block and never wait
 * for writers.  A handler whose result database differs from its input commits under the commit lock: if
 * no commit happened since its snapshot, its result is kept as is; otherwise it is rerun under the lock on
 * the current version.  Rerunning is sound because a handler is a pure function of (db, request): the
 * rerun is exactly the serial execution, so every commit is serializable with no read or write tracking.
 * Old versions are released when no worker pins an epoch at or below them.
 *
 * Compaction.  Superseded nodes and old records are garbage in an append-only file.  When the file
 * outgrows twice its live size, a checkpoint leaves the current tree entirely in the file and a forked
 * child copies just that tree into DIR/data.new, reading the parent's mapping and touching no shared
 * memory.  Commits go on meanwhile.  The next commit after the child finishes copies the TXN records
 * written since into the new file, replays them onto the copied tree, syncs, renames the file over
 * DIR/data and publishes the result as a new generation.  The file is mapped at one of two reserved
 * address ranges by generation, so every worker maps generation g at the same address (self-relative
 * pointers between the shared heap and the file stay valid) and remaps lazily when it first sees g; a
 * commit computed on an older generation reruns.  The old range is unmapped (freeing the old file's
 * blocks) once no version from before the switch is pinned or held. */
#include <pthread.h>
#include <sched.h>
#include <sys/file.h>
#include <sys/resource.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#define DBS_MAGIC 0x3230424445525550ULL /* "PUREDB02" */
#define DBS_RECM 0x3143455245525550ULL  /* "PUREREC1" */
#define DBS_SUPM 0x3150555345525550ULL  /* "PURESUP1" */
#define DBS_HDR 4096
#define DBS_MAXW 256
#define DBS_NPEND (1 << 16)
#define DBS_RECMAX (8UL << 20) /* a checkpoint is cut into node records of about this size */
enum { REC_TXN = 1, REC_CKPT = 2, REC_NODES = 3 };
typedef struct { H hash; u64 magic; u32 kind, pad; u64 len, seq, time, aux; H prev; } DbRec; /* 80 bytes: hash covers bytes 16.. and the payload */
typedef struct { H hash; u64 magic, seq, ckpt, n, pad[2]; } DbSuper; /* 64 bytes, at 1024 + 64 * (n % 2) */
typedef struct { int fd; u64 end; H prev; u32 *seg; int sh; } DbLog; /* sh: log2 of the segment size (0: a file from before segments); seg: its usage table */
typedef struct {
    pthread_mutex_t lock, synclock;      /* commit lock: heap, reference counts, the file's tail; sync lock: one fdatasync at a time */
    u64 pubv, epoch, seq, gen; i64 root; /* the published version, under the seqlock pubv */
    u64 written, durable;                /* highest sequence number appended, and covered by an fdatasync */
    u64 pins[DBS_MAXW];                  /* the epoch each worker reads, or ~0 */
    u64 end, ckpt_off, since, nsince, nsuper, txh; H prev; /* txh: names the newest commit, by the hash of the record it was written as (superblocks keep it: src/backup.c); since: log bytes after the newest checkpoint; nsince: commits */
    u64 ph, pt; struct { u64 epoch; i64 root; } pend[DBS_NPEND]; /* superseded heap roots waiting for readers */
    u64 live, switch_epoch, drop_gen;    /* compaction: live bytes after the last one; the epoch of the last switch; the generation whose predecessor may be unmapped */
    u64 cstate, c_from, c_seq, c_root, c_end, c_live; H c_prev; u64 alloc, full; /* 1 running, 2 done: copied tree of commit c_seq (file offset c_from) in data.new */
    HeapState heap;
    u64 roff[1024]; i64 c_pid;          /* roff: where the TXN record of commit seq is, at seq % 1024 (what raced handlers check against); c_pid: the compaction child, so that one that died does not block compaction for good */
    u64 fsh, acct, ck_root, ck_begin, ck_bytes, ck_clean, used, npq, pq_lo, c_ck; /* segments (below): the newest checkpoint's root and where it began; disk use; queued segments and their lowest epoch */
    u64 commits, reruns, rebases, nsync, ckpts, compactions, cleaned, punched; double tsync, c_secs; int verbose;
} DbShared;
typedef struct { i64 root; u64 seq, tok; } DbSnap; /* tok: generation << 48 | epoch, which moves with every publish (commit, checkpoint, compaction): a result
 * computed at tok commits as it is only while tok is current.  A checkpoint counts: a result computed before it may hold
 * nodes the checkpoint replaced, which the segment table no longer counts (see Segments), so it is rebased onto the
 * checkpointed tree instead. */
#define DBS_TOK(g, e) ((g) << 48 | ((e) & ((1ULL << 48) - 1)))
static DbShared *dbs; static DbFile dbsf; static int dbs_w, dbs_file, dbs_shared; static Buf dbs_tx, dbs_em;
static u8 *dbs_slot[2]; static u64 dbs_slotn, dbs_mygen, dbs_mydrop; static char dbs_dir[4096];
/* Segments.  The file is cut into aligned segments of 2^sh bytes (8 MB; the header's word 3 names sh, 0 in a
 * file from before them).  No record crosses a segment boundary unless it is larger than the rest of one: a
 * pad record (a NODES record of zeros) fills the rest first, so a segment starts with a record and can be read
 * on its own.  Each checkpoint keeps a table of the live bytes per segment (tree nodes and value blobs reachable
 * from its root): bytes are credited when written and debited when a checkpoint no longer reaches them (the old
 * tree walked down to the subtrees the new one reuses).  The table travels in the CKPT record.  Every value blob
 * belongs to one leaf (a leaf written again copies its values), so it dies with that leaf and the walk needs no
 * reference counts.  A segment with no live bytes below the newest checkpoint is dead: one checkpoint later
 * (the older superblock's checkpoint and the log after it stay whole, for recovery and point-in-time reads),
 * and once no reader can hold a version from before, its blocks are returned to the file system (hole
 * punching).  A checkpoint also cleans: while the file uses more than 1.25 times its live bytes, it picks the
 * sparsest segments and writes their live nodes again (each node is found from its first key), so they die. */
#define DBS_SEGM 0x3147455345525550ULL /* "PURESEG1": a CKPT payload that is a segment table */
#define DBS_CONT (1U << 31)             /* the segment starts inside a record larger than the rest of the one before */
#define DBS_VIC (1U << 30)              /* a segment being cleaned by this checkpoint */
#define DBS_LIVE ((1U << 30) - 1)
static int dbs_sh_new = 23, dbs_rfd = -1; static u32 *dbs_segt; static u8 *dbs_sst; static u64 *dbs_sqe, dbs_nseg; /* sst: 0 in use, 1 dead (waits a checkpoint), 2 queued at epoch sqe, 3 punched */
static int dbs_acct_bad;
static double dbs_clean_ratio = 1.25;
static double dbs_compact_ratio = 2; static u64 dbs_ckpt_commits = 50000, dbs_ckpt_bytes = 64UL << 20, dbs_ckpt_heap = 1UL << 30, dbs_compact_min = 256UL << 20;
/* a compaction child paces its writes: dirty pages are written back in 8 MB steps and it waits for the step
 * before, so it never builds the backlog that the serving fdatasyncs would wait behind (a device flush
 * writes back everything), and it keeps under PURE_DB_COMPACT_MBPS (default 64; 0 = no limit) unless the file
 * has grown past (ratio + 0.5) times its live size, when finishing matters more */
static int dbs_pace_on; static u64 dbs_pace_w, dbs_pace_p, dbs_pace_mbps; static double dbs_pace_t0;
static void dbs_pace(int fd, u64 end) {
    if (end < dbs_pace_w + (8UL << 20)) return;
#ifdef __linux__
    sync_file_range(fd, dbs_pace_w, end - dbs_pace_w, SYNC_FILE_RANGE_WRITE);
    if (dbs_pace_w > dbs_pace_p) sync_file_range(fd, dbs_pace_p, dbs_pace_w - dbs_pace_p, SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER);
#endif
    dbs_pace_p = dbs_pace_w; dbs_pace_w = end;
    double t = now(), chunk = (end - dbs_pace_p) / (dbs_pace_mbps * 1048576.0);
    if (!dbs_pace_mbps || __atomic_load_n(&dbs->used, __ATOMIC_RELAXED) > (dbs_compact_ratio + 0.5) * dbs->live + dbs_compact_min) { dbs_pace_t0 = t; return; }
    dbs_pace_t0 = (dbs_pace_t0 > t ? dbs_pace_t0 : t) + chunk; if (dbs_pace_t0 > t) usleep((useconds_t)((dbs_pace_t0 - t) * 1e6));
}
static u64 dbs_now(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return (u64)t.tv_sec * 1000000000ULL + t.tv_nsec; }
static void dbs_pwrite_fd(int fd, const void *p, size_t n, u64 off) { const u8 *q = p; while (n) { ssize_t w = pwrite(fd, q, n, off); if (w <= 0) die("database write failed: %s", w ? strerror(errno) : "no progress"); q += w; n -= w; off += w; } }
static void dbs_fsync(void) { double t0 = now(); if (os_datasync(dbsf.fd)) die("database fdatasync failed"); dbs->tsync += now() - t0; dbs->nsync++; }
static void dbs_path(char *p, size_t n, const char *name) { snprintf(p, n, "%s/%s", dbs_dir, name); }
static void dbs_syncdir(void) { int d = open(dbs_dir, O_RDONLY); if (d >= 0) { fsync(d); close(d); } }
/* finish the record that starts at the beginning of b (header space reserved) and append it to l */
static void bzeros(Buf *b, size_t n) { if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2; b->p = realloc(b->p, b->cap); } memset(b->p + b->n, 0, n); b->n += n; b->p[b->n] = 0; }
static u64 dbs_rec_write(DbLog *l, Buf *b, int kind, u64 seq, u64 aux, u64 time, u32 tail) {
    DbRec *r = (DbRec *)b->p; r->magic = DBS_RECM; r->kind = kind; r->pad = tail; r->len = b->n - sizeof *r; r->seq = seq; r->time = time; r->aux = aux; r->prev = l->prev;
    r->hash = hbytes((u8 *)r + 16, b->n - 16); u64 at = l->end; dbs_pwrite_fd(l->fd, b->p, b->n, at);
    l->end += b->n; l->prev = r->hash; if (dbs_pace_on) dbs_pace(l->fd, l->end); return at;
}
/* a NODES record of zeros up to the next segment boundary (the rest of a segment is 0 or at least a header) */
static void dbs_pad(DbLog *l, u64 seq) {
    u64 S = 1ULL << l->sh, rem = S - (l->end & (S - 1)); if (!l->sh || rem == S) return;
    static Buf z; z.n = 0; bzeros(&z, rem); dbs_rec_write(l, &z, REC_NODES, seq, 0, dbs_now(), 0);
}
static void dbs_spans(u32 *seg, int sh, u64 off, u64 n) { if (seg) for (u64 b = (off | ((1ULL << sh) - 1)) + 1; b < off + n; b += 1ULL << sh) seg[b >> sh] |= DBS_CONT; }
/* append the record that starts at the beginning of b (header space reserved): inside the current segment if
 * it fits and leaves either nothing or room for a header, else from the next boundary; one larger than a
 * segment spans, padded at its end (r->pad bytes, not payload) so that it never leaves less than a header */
static u64 dbs_append_to(DbLog *l, Buf *b, int kind, u64 seq, u64 aux, u64 time) {
    while (b->n & 7) bput(b, "", 1);
    u32 tail = 0;
    if (l->sh) { u64 S = 1ULL << l->sh, rem = S - (l->end & (S - 1)), n = b->n;
        if (n != rem && n + sizeof(DbRec) > rem) {
            if (rem < S) dbs_pad(l, seq);
            u64 t = (l->end + n) & (S - 1); if (t && S - t < sizeof(DbRec)) { tail = S - t; bzeros(b, tail); }
            dbs_spans(l->seg, l->sh, l->end, b->n); } }
    return dbs_rec_write(l, b, kind, seq, aux, time, tail);
}
/* the log is extended ahead of its end in 64 MB steps, so an append writes inside the file and its fdatasync
 * need not commit a size change (75 -> 42 us per sync on the sandbox's ext4); recovery stops at the zeros */
/* 1 if the file has blocks allocated through need.  A full disk (ENOSPC, EDQUOT) is 0, retried at the next commit; a file
 * system without fallocate is 1 for good (alloc ~0: plain appends, and a full disk there stops the server as before) */
static int dbs_room(u64 need) { if (need <= dbs->alloc) return 1; u64 a = (need + (64UL << 20)) & ~((1UL << 20) - 1);
    if (!os_prealloc(dbsf.fd, dbs->alloc, a - dbs->alloc)) { dbs->alloc = a; return 1; }
    if (errno != ENOSPC && errno != EDQUOT) { dbs->alloc = ~0ULL; return 1; }
    a = (need + (1UL << 20) - 1) & ~((1UL << 20) - 1); if (!os_prealloc(dbsf.fd, dbs->alloc, a - dbs->alloc)) { dbs->alloc = a; return 1; } /* the last few MB */
    return 0; }
static void dbs_prealloc(u64 need) { dbs_room(need); }
/* Disk full: a commit is refused before anything is written unless the file already holds, allocated, its record, two
 * segments of padding and dbs_reserve for the checkpoint after it (checkpoints and the log write inside that allocation,
 * so they never meet ENOSPC).  Reads go on from the mapped file; the host answers the refused commit as a database trap
 * (the framework's 503).  fdatasync failing is different: the page cache may have dropped what it held, so that still
 * stops the server (exit, then crash recovery from the log). */
#define DBS_FULL (~0ULL)
static u64 dbs_reserve = 64ULL << 20; static double dbs_full_t;
static void dbs_full_note(const char *what) { double t = now(); if (t - dbs_full_t > 10) { dbs_full_t = t; fprintf(stderr, "pure db: disk full: %s (reads go on); %llu commits refused so far\n", what, (unsigned long long)dbs->full); } }
static int dbs_full_check(u64 n) { if (dbs_room(dbs->end + n + (dbs->fsh ? 2ULL << dbs->fsh : 0) + dbs_reserve)) return 0;
    dbs->full++; dbs_full_note("commits refused"); return 1; }
static u64 dbs_append(Buf *b, int kind, u64 seq, u64 aux) { dbs_prealloc(dbs->end + b->n + 8); DbLog l = { dbsf.fd, dbs->end, dbs->prev, dbs->acct ? dbs_segt : NULL, (int)dbs->fsh }; u64 at = dbs_append_to(&l, b, kind, seq, aux, dbs_now()); dbs->prev = l.prev; __atomic_store_n(&dbs->end, l.end, __ATOMIC_RELEASE); return at; } /* a compaction reads up to end without the lock */
static void dbs_super(int fd, u64 seq, u64 ckpt, u64 n, u64 live, u64 txh) { DbSuper s = { { 0, 0 }, DBS_SUPM, seq, ckpt, n, { live, txh } }; /* live: the size of the last compacted file */ s.hash = hbytes((u8 *)&s + 16, sizeof s - 16); dbs_pwrite_fd(fd, &s, sizeof s, 1024 + 64 * (n % 2)); }
/* the record at off of the mapping at map if it is complete, intact and follows prev */
static DbRec *dbs_rec_at(u8 *map, u64 off, u64 size, const H *prev) {
    if (off + sizeof(DbRec) > size) return NULL; DbRec *r = (DbRec *)(map + off);
    if (r->magic != DBS_RECM || r->kind < REC_TXN || r->kind > REC_NODES || r->len > size - off - sizeof *r || (r->len & 7)) return NULL;
    if (prev && !heq(r->prev, *prev)) return NULL;
    return heq(hbytes((u8 *)r + 16, sizeof *r - 16 + r->len), r->hash) ? r : NULL;
}
static DbRec *dbs_rec(u64 off, u64 size, const H *prev) { return dbs_rec_at(dbsf.map, off, size, prev); }

/* the whole chain from the first record: the offset where it breaks, or size if every record checks.
 * Recovery checks only what follows the newest checkpoint (where a crash can tear); the nodes a checkpoint
 * reuses from older records are covered by this scrub instead (media corruption, not crashes). */
static u64 dbs_scrub(u8 *map, u64 size) {
    int sh = ((u64 *)map)[3]; H prev = { 0, 0 }; u64 off = DBS_HDR; int any = 0;
    for (;;) { DbRec *r = dbs_rec_at(map, off, size, any ? NULL : &prev);
        if (r) { prev = r->hash; any = 0; off += sizeof *r + r->len; continue; }
        if (!sh) return off;
        /* zeros up to the next boundary: a punched segment (the chain resumes, unverifiable, after it) or the unwritten tail */
        u64 nb = (off | ((1ULL << sh) - 1)) + 1; if (nb > size) nb = size;
        for (u64 z = off; z < nb; z++) if (map[z]) return off;
        if (nb == size) return size; off = nb; any = 1; }
}

/* ---- writing a tree: nodes after their children (a leaf right after its values), cut into NODES records
 * that keep to their segment, then a CKPT record naming the root and carrying the segment table.  reuse:
 * nodes already in this file (mapped) are referenced, not written, unless they sit in a segment being cleaned
 * (t: the first keys of the nodes found there, sorted, which lead the walk to them); a compaction writes
 * everything into a fresh file.  Values are always written with their leaf (see Segments). */
typedef struct { DbLog *l; Buf *b; u64 seq; int reuse; u8 *map; u64 mapn; u32 *seg; u64 begin; const i64 *t; int nt; } Em; /* map: the file's mapping; seg: its table (0: no accounting) */
static void em_start(Em *m) { m->b->n = 0; DbRec z = { 0 }; bput(m->b, &z, sizeof z); }
static void em_flush(Em *m) { if (m->b->n > sizeof(DbRec)) dbs_append_to(m->l, m->b, REC_NODES, m->seq, 0, dbs_now()); em_start(m); }
/* room for n more bytes in the record being built, which is appended where the log ends now: offsets taken
 * from l->end + b->n stay true because such a record never needs a pad in front */
static void em_room(Em *m, size_t n) {
    for (DbLog *l = m->l;;) {
        if (!l->sh) { if (m->b->n > sizeof(DbRec) && m->b->n + n > DBS_RECMAX) em_flush(m); return; }
        u64 S = 1ULL << l->sh, rem = S - (l->end & (S - 1)), z = m->b->n + n;
        if (z == rem || z + sizeof(DbRec) <= rem) return;
        if (m->b->n > sizeof(DbRec)) { em_flush(m); continue; }
        if (rem < S) { dbs_pad(l, m->seq); continue; }
        return; /* larger than a segment: its record spans */
    }
}
/* live bytes per segment: what a checkpoint writes is credited, what it no longer reaches is debited */
static void dbs_credit(u32 *seg, int sh, u64 off, u64 n, int add) {
    if (!seg) return;
    while (n) { u64 s = off >> sh, e = (s + 1) << sh, k = off + n < e ? n : e - off; u32 v = seg[s] & DBS_LIVE;
        if (add) v += k; else if (v < k) { dbs_acct_bad = 1; v = 0; } else v -= k;
        seg[s] = (seg[s] & ~DBS_LIVE) | v; off += k; n -= k; }
}
static int em_in(Em *m, const void *p) { return m->reuse && (const u8 *)p >= m->map && (const u8 *)p < m->map + m->mapn; }
static int em_vic(Em *m, const void *p) { return m->seg && em_in(m, p) && (m->seg[((const u8 *)p - m->map) >> m->l->sh] & DBS_VIC); }
static size_t em_blob_size(i64 b) { return (8 + *(i64 *)b + 7) & ~7UL; }
static u64 em_put_blob(Em *m, i64 b) {
    size_t n = 8 + *(i64 *)b; u64 off = m->l->end + m->b->n; bput(m->b, (void *)b, n); while (m->b->n & 7) bput(m->b, "", 1);
    dbs_credit(m->seg, m->l->sh, off, em_blob_size(b), 1); return off;
}
/* a node as written to the file: packed, without the zero word heap nodes keep in front of each key (a file
 * node is immutable and uncounted, so the word has no use there; 8 bytes per key), marked by pad = 1 so
 * that src/db.c never copies its bytes into a heap node.  An empty value is no block at all: it points at
 * file offset 16, a zero word of the header that nothing ever writes, which reads as length 0 (40M of the
 * 63M values of bench/db at 1M users are empty).  Returns the copy inside b, at the end of b. */
#define DBS_ZERO 16
static size_t em_packed_size(DN *x) { size_t z = sizeof(DN) + 24 * x->n; for (int i = 0; i < x->n; i++) z += 8 + ((*(i64 *)DK(x, i) + 7) & ~7); return z; }
static DN *em_pack(Buf *b, DN *x) {
    size_t at = b->n, z = em_packed_size(x); bput(b, x, sizeof(DN) + 24 * x->n); DN *y = (DN *)(b->p + at); y->rc = 0; y->pad = 1; y->size = z; size_t off = sizeof(DN) + 24 * x->n;
    for (int i = 0; i < x->n; i++) { i64 k = DK(x, i), l = *(i64 *)k; bput(b, (void *)k, 8 + l); while ((b->n - at) & 7) bput(b, "", 1); y = (DN *)(b->p + at); y->e[3 * i + 1] = off; off += 8 + ((l + 7) & ~7); }
    return y;
}
/* a leaf as written now: compact (src/db.c, pad = 2), its values inside it */
static u64 em_put_leaf(Em *m, int n, const i64 *k, const i64 *v) {
    static Buf lb; lb.n = 0; cl_build(&lb, n, k, v); em_room(m, lb.n);
    u64 off = m->l->end + m->b->n; bput(m->b, lb.p, lb.n); while (m->b->n & 7) bput(m->b, "", 1);
    dbs_credit(m->seg, m->l->sh, off, (lb.n + 7) & ~7UL, 1); return off;
}
/* bytes a file node and what it owns take: a compact leaf holds its values; an older packed leaf (pad 1) owns
 * the value blocks written before it */
static u64 dbs_nsize(DN *x) { return x->pad == 2 ? (x->size + 7) & ~7UL : x->size; }
static void em_empty(DN *y, u64 *c) { if (y->leaf) for (int i = 0; i < y->n; i++) if (!c[i]) c[i] = DBS_ZERO; }
/* x with children or values at file offsets c, at the end of the record (room already made) */
static u64 em_put_node(Em *m, DN *x, u64 *c) {
    u64 off = m->l->end + m->b->n; DN *y = em_pack(m->b, x); em_empty(y, c);
    for (int i = 0; i < x->n; i++) *DVP(y, i) = c[i] - (off + ((u8 *)DVP(y, i) - (u8 *)y));
    dbs_credit(m->seg, m->l->sh, off, y->size, 1); return off;
}
/* offsets of mapped nodes a checkpoint reuses (their subtrees stay live): an open-addressing set */
static u64 *dbs_sv, dbs_sn, dbs_sc;
static void dbs_sclear(void) { if (dbs_sn) memset(dbs_sv, 0, 8 * dbs_sc); dbs_sn = 0; }
static void dbs_sadd(u64 o) {
    if (2 * (dbs_sn + 1) > dbs_sc) { u64 *ov = dbs_sv, oc = dbs_sc; dbs_sc = oc ? 2 * oc : 4096; dbs_sv = xcalloc(dbs_sc, 8); dbs_sn = 0; for (u64 i = 0; i < oc; i++) if (ov[i]) dbs_sadd(ov[i]); free(ov); }
    for (u64 h = (o * 0x9E3779B97F4A7C15ULL) >> 20;; h++) { u64 *p = &dbs_sv[h & (dbs_sc - 1)]; if (*p == o) return; if (!*p) { *p = o; dbs_sn++; return; } }
}
static int dbs_shas(u64 o) { if (!dbs_sc) return 0; for (u64 h = (o * 0x9E3779B97F4A7C15ULL) >> 20;; h++) { u64 v = dbs_sv[h & (dbs_sc - 1)]; if (v == o) return 1; if (!v) return 0; } }
static u64 em_node(Em *m, DN *x, const i64 *t, int nt) {
    int in = em_in(m, x), vic = em_vic(m, x); u64 xo = in ? (u64)((u8 *)x - m->map) : 0;
    if (in && !nt && !vic) return xo;
    u64 c[DB_B]; int ch = !in || vic;
    if (x->leaf) {
        if (x->pad == 1) for (int i = 0; i < x->n && !ch; i++) ch = em_vic(m, (void *)DV(x, i)) && *(i64 *)DV(x, i);
        if (!ch) return xo;
        u64 mark = arena_ctl[0]; i64 k[DB_B], v[DB_B]; for (int i = 0; i < x->n; i++) { k[i] = dk(x, i); v[i] = dv(x, i); }
        u64 o = em_put_leaf(m, x->n, k, v); arena_ctl[0] = mark; return o;
    }
    for (int i = 0, j = 0; i < x->n; i++) { int k = j; if (i + 1 == x->n) k = nt; else while (k < nt && kcmp(t[k], DK(x, i + 1)) < 0) k++;
        DN *cx = (DN *)DV(x, i); c[i] = em_node(m, cx, t + j, k - j); j = k; if (in && c[i] != (u64)((u8 *)cx - m->map)) ch = 1; }
    if (!ch) return xo;
    if (m->seg) for (int i = 0; i < x->n; i++) if (c[i] < m->begin) dbs_sadd(c[i]);
    em_room(m, em_packed_size(x)); return em_put_node(m, x, c);
}
/* debit what the tree at offset o (the previous checkpoint's) has that the new one does not reach */
static void dbs_dead(Em *m, u64 o) {
    if (dbs_shas(o)) return;
    DN *x = (DN *)(m->map + o); dbs_credit(m->seg, m->l->sh, o, dbs_nsize(x), 0); if (x->pad == 2) return;
    for (int i = 0; i < x->n; i++) { u64 v = (u8 *)DV(x, i) - m->map; if (!x->leaf) dbs_dead(m, v); else if (v != DBS_ZERO) dbs_credit(m->seg, m->l->sh, v, em_blob_size(DV(x, i)), 0); }
}
/* the CKPT record: the last nodes (so a small checkpoint is checked whole by its hash at recovery), then the table
 * [PURESEG1][segments][where the checkpoint began][sh] and a u32 of live bytes per segment, then the table's offset
 * in the payload as the last word.  Entries past the end are zero (ns has room for the record moving on). */
static u64 em_ckpt(Em *m, u64 ro) {
    if (m->seg && !dbs_acct_bad) { u64 ns = ((m->l->end + m->b->n) >> m->l->sh) + 3; em_room(m, 32 + 4 * ns + 8);
        u64 at = m->b->n - sizeof(DbRec), h[4] = { DBS_SEGM, ns, m->begin, (u64)m->l->sh }; bput(m->b, h, sizeof h);
        for (u64 s = 0; s < ns; s++) { u32 v = m->seg[s] & ~DBS_VIC; bput(m->b, &v, 4); } while (m->b->n & 7) bput(m->b, "", 1); bput(m->b, &at, 8); }
    return dbs_append_to(m->l, m->b, REC_CKPT, m->seq, ro, dbs_now());
}
/* the tree at root as a checkpoint; old: the previous checkpoint's root in this file, for the accounting */
static u64 em_tree(Em *m, i64 root, u64 *ro, u64 old) {
    m->begin = m->l->end; em_start(m); dbs_sclear(); dbs_acct_bad = 0;
    *ro = root ? em_node(m, (DN *)root, m->t, m->nt) : 0;
    if (m->seg) { if (*ro && *ro < m->begin) dbs_sadd(*ro); if (old && old != *ro) dbs_dead(m, old); }
    return em_ckpt(m, *ro);
}

/* ---- versions: publish under the seqlock; pin with a full fence so a writer either sees the pin or the
 * reader sees the newer version and retries (the store-fence-load pattern on both sides) */
static void dbs_punch(u64 g);
static void dbs_reclaim(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST); u64 m = ~0ULL;
    for (int w = 0; w < DBS_MAXW; w++) { u64 p = __atomic_load_n(&dbs->pins[w], __ATOMIC_RELAXED); if (p < m) m = p; }
    while (dbs->ph < dbs->pt && dbs->pend[dbs->ph % DBS_NPEND].epoch < m) { db_release(dbs->pend[dbs->ph % DBS_NPEND].root); dbs->ph++; }
    /* nothing from before the last switch is pinned or held: the previous file's range may be unmapped and reused */
    if (dbs->gen && dbs->drop_gen < dbs->gen && m >= dbs->switch_epoch && (dbs->ph == dbs->pt || dbs->pend[dbs->ph % DBS_NPEND].epoch >= dbs->switch_epoch)) dbs->drop_gen = dbs->gen;
    if (dbs->npq) dbs_punch(dbs->ph < dbs->pt && dbs->pend[dbs->ph % DBS_NPEND].epoch < m ? dbs->pend[dbs->ph % DBS_NPEND].epoch : m);
}
static void dbs_publish_gen(i64 root, u64 seq, u64 gen) {
    i64 old = dbs->root; u64 e = dbs->epoch, v = dbs->pubv;
    __atomic_store_n(&dbs->pubv, v + 1, __ATOMIC_RELAXED); __atomic_thread_fence(__ATOMIC_RELEASE);
    dbs->root = root; dbs->seq = seq; dbs->gen = gen; dbs->epoch = e + 1;
    __atomic_store_n(&dbs->pubv, v + 2, __ATOMIC_RELEASE);
    if (old != root && db_ours((void *)old)) { while (dbs->pt - dbs->ph >= DBS_NPEND) { dbs_reclaim(); if (dbs->pt - dbs->ph >= DBS_NPEND) sched_yield(); }
        dbs->pend[dbs->pt % DBS_NPEND].epoch = e; dbs->pend[dbs->pt % DBS_NPEND].root = old; dbs->pt++; }
    dbs_reclaim();
}
static void dbs_publish(i64 root, u64 seq) { dbs_publish_gen(root, seq, dbs->gen); }
/* this process maps generation g at range g % 2, and drops the previous range once it is free */
static void dbs_maps(u64 gen) {
    if (!dbs_file) return;
    if (gen != dbs_mygen) { char p[4200]; dbs_path(p, sizeof p, "data"); int fd = open(p, O_RDWR); if (fd < 0) die("cannot reopen %s", p);
        u8 *b = dbs_slot[gen & 1]; if (mmap(b, dbs_slotn, PROT_READ, MAP_SHARED | MAP_FIXED, fd, 0) != b) die("cannot map %s", p);
        close(dbsf.fd); dbsf.fd = fd; dbsf.map = b; dbs_mygen = gen; }
    u64 dg = __atomic_load_n(&dbs->drop_gen, __ATOMIC_ACQUIRE);
    if (dg > dbs_mydrop && dg == dbs_mygen) { u8 *b = dbs_slot[(dg - 1) & 1]; mmap(b, dbs_slotn, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0); dbs_mydrop = dg; }
}
static DbSnap dbs_snap(void) {
    for (;;) { u64 v = __atomic_load_n(&dbs->pubv, __ATOMIC_ACQUIRE); if (v & 1) continue;
        u64 e = dbs->epoch; __atomic_store_n(&dbs->pins[dbs_w], e, __ATOMIC_SEQ_CST); __atomic_thread_fence(__ATOMIC_SEQ_CST);
        i64 r = dbs->root; u64 s = dbs->seq, g = dbs->gen; __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&dbs->pubv, __ATOMIC_RELAXED) == v) { dbs_maps(g); return (DbSnap){ r, s, DBS_TOK(g, e) }; } }
}
static void dbs_unpin(void) { __atomic_store_n(&dbs->pins[dbs_w], ~0ULL, __ATOMIC_RELEASE); }
static void dbs_switch(void);
static void dbs_lock(void) { pthread_mutex_lock(&dbs->lock); if (__atomic_load_n(&dbs->cstate, __ATOMIC_ACQUIRE) == 2) dbs_switch(); dbs_maps(dbs->gen); }
static void dbs_unlock(void) { pthread_mutex_unlock(&dbs->lock); }
/* under the lock: the current version, mapped in this process */
static DbSnap dbs_cur(void) { return (DbSnap){ dbs->root, dbs->seq, DBS_TOK(dbs->gen, dbs->epoch) }; }

/* ---- compaction: copy the (fully checkpointed) current tree into data.new */
static void dbs_replay(DbRec *r, i64 *root, u64 *nops);
/* bulk build: the keys in order, bottom-up, straight into records.  Each level buffers entries and emits a
 * node of DBS_FILL when it holds DBS_FILL + DB_B, so every node is nearly full (a little room keeps the
 * first inserts from splitting) and the last ones of a level share at least DB_B entries (each >= DB_B/2). */
#define DBS_FILL (DB_B - 2)
typedef struct { i64 k[DBS_FILL + DB_B]; u64 off[DBS_FILL + DB_B]; i64 cnt[DBS_FILL + DB_B]; int n; u64 emitted; } CbLv;
static CbLv cbl[24]; static int cbn; static Em *cbm;
/* off: children's file offsets, or for a leaf its values (blocks in memory or the old file, 0 = empty), which
 * go inside it.  cbown: the keys are the builder's own copies (key_copy, a leaf's key with its value after it),
 * freed once their node is written */
static int cbown;
static u64 cb_node(int leaf, int n, i64 *k, u64 *off, i64 *cnt, i64 *total) {
    if (leaf) { *total = n; return em_put_leaf(cbm, n, k, (i64 *)off); }
    i64 e[2 * DB_B], c = 0; for (int i = 0; i < n; i++) { e[2 * i] = k[i]; e[2 * i + 1] = 0; c += cnt[i]; }
    u64 mark = arena_ctl[0]; DN *x = dn_new(0, n, e, c); em_room(cbm, em_packed_size(x));
    u64 o = em_put_node(cbm, x, off); arena_ctl[0] = mark; *total = c; return o;
}
static void cb_free(i64 *k, int n) { if (cbown) for (int i = 0; i < n; i++) free((void *)k[i]); }
static void cb_push(int L, i64 k, u64 off, i64 cnt) {
    if (L == cbn) { if (L == 24) die("compaction: tree too tall"); cbn++; cbl[L].n = 0; cbl[L].emitted = 0; }
    CbLv *l = &cbl[L]; if (cbown && L) k = key_copy(k); l->k[l->n] = k; l->off[l->n] = off; l->cnt[l->n++] = cnt;
    if (l->n == DBS_FILL + DB_B) { i64 t; u64 o = cb_node(L == 0, DBS_FILL, l->k, l->off, l->cnt, &t); cb_push(L + 1, l->k[0], o, t); cb_free(l->k, DBS_FILL);
        memmove(l->k, l->k + DBS_FILL, 8 * DB_B); memmove(l->off, l->off + DBS_FILL, 8 * DB_B); memmove(l->cnt, l->cnt + DBS_FILL, 8 * DB_B); l->n = DB_B; l->emitted++; }
}
static u64 cb_finish(void) {
    for (int L = 0; L < cbn; L++) { CbLv *l = &cbl[L]; int n = l->n; i64 t, t2;
        if (!l->emitted && L == cbn - 1 && n <= DB_B) { u64 r = n ? cb_node(L == 0, n, l->k, l->off, l->cnt, &t) : 0; cb_free(l->k, n); cbn = 0; return r; }
        l->n = 0; if (n <= DB_B) { u64 o = cb_node(L == 0, n, l->k, l->off, l->cnt, &t); cb_push(L + 1, l->k[0], o, t); }
        else { int h = n / 2; u64 a = cb_node(L == 0, h, l->k, l->off, l->cnt, &t), b = cb_node(L == 0, n - h, l->k + h, l->off + h, l->cnt + h, &t2);
            cb_push(L + 1, l->k[0], a, t); cb_push(L + 1, l->k[h], b, t2); }
        cb_free(l->k, n); l->emitted++; }
    cbn = 0; return 0;
}
/* ---- a new database directory holding one checkpoint of n sorted entries (kv: key and value blocks) at
 * commit seq: compaction's bottom-up builder writing straight into the file, so nothing passes through the
 * heap (pure backup import) */
static u64 dbs_nsegs(int sh) { return (sh < 20 ? 1ULL << 36 : 1ULL << 44) >> sh; } /* table entries: offsets stay below 16 TB, the most a generation's range reserves (64 GB with the small segments of tests) */
static void dbs_header(int fd, int sh) { u8 h[DBS_HDR] = { 0 }; ((u64 *)h)[0] = DBS_MAGIC; ((u64 *)h)[1] = 1; ((u64 *)h)[3] = sh; dbs_pwrite_fd(fd, h, DBS_HDR, 0); }
static u64 dbs_tsum(const u32 *seg, u64 end, int sh) { u64 v = 0; for (u64 s = 0; s <= end >> sh; s++) v += seg[s] & DBS_LIVE; return v; }
static void dbs_build(const char *dir, u64 seq, const i64 *kv, u64 n) {
    char p[4200]; mkdir(dir, 0755); snprintf(p, sizeof p, "%s/data", dir);
    int fd = open(p, O_RDWR | O_CREAT | O_EXCL, 0644); if (fd < 0) die("cannot create %s: import writes a new database", p);
    int sh = dbs_sh_new; dbs_header(fd, sh); u32 *seg = xcalloc(dbs_nsegs(sh), 4); dbs_acct_bad = 0;
    DbLog l = { fd, DBS_HDR, { 0, 0 }, seg, sh }; Buf b = { 0 }; Em m = { &l, &b, seq, 0, 0, 0, seg, DBS_HDR, 0, 0 }; cbm = &m; em_start(&m);
    for (u64 i = 0; i < n; i++) cb_push(0, kv[2 * i], *(i64 *)kv[2 * i + 1] ? kv[2 * i + 1] : 0, 1);
    u64 ro = cb_finish(), at = em_ckpt(&m, ro);
    if (os_datasync(fd)) die("import fdatasync failed"); dbs_super(fd, seq, at, 1, dbs_tsum(seg, l.end, sh), 0); if (os_datasync(fd)) die("import fdatasync failed");
    close(fd); free(b.p); free(seg); int d = open(dir, O_RDONLY); if (d >= 0) { fsync(d); close(d); }
}
/* ---- compaction: rebuild the (fully checkpointed) current tree into data.new with full nodes, then catch
 * up: copy the TXN records appended since, replay them, checkpoint, and repeat while the tail is long, so
 * the switch under the lock only has a short tail left.  In a forked child the replay uses a private heap
 * (the shared one belongs to the workers); the child reads the old file through its inherited mapping. */
static void dbs_compact_write(i64 root, u64 seq, int forked) {
    double t0 = now();
    char p[4200]; dbs_path(p, sizeof p, "data.new"); int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644); if (fd < 0) die("cannot create %s", p);
    int sh = dbs->fsh ? (int)dbs->fsh : dbs_sh_new; dbs_header(fd, sh); u32 *seg = xcalloc(dbs_nsegs(sh), 4); dbs_acct_bad = 0; /* this file's table: private to the child */
    DbLog l = { fd, DBS_HDR, { 0, 0 }, seg, sh }; Buf b = { 0 }; Em m = { &l, &b, seq, 0, 0, 0, seg, DBS_HDR, 0, 0 }; cbm = &m; em_start(&m);
    DbIt it; it_init(&it, root);
    static Buf ks, vs; cbown = 1; /* compact leaves give their keys and values as copies: the builder keeps its own */
    for (; it.h; it_next(&it)) { DN *x = it.n[it.h - 1]; int i = it.i[it.h - 1]; i64 k = dks(x, i, &ks), v = dvs(x, i, &vs), kl = *(i64 *)k, vl = *(i64 *)v, kz = (8 + kl + 7) & ~7;
        i64 *c = xmalloc(kz + 8 + vl + 8); memcpy(c, (void *)k, 8 + kl); memcpy((u8 *)c + kz, (void *)v, 8 + vl); cb_push(0, (i64)c, vl ? (u64)((u8 *)c + kz) : 0, 1); }
    u64 ro = cb_finish(); cbown = 0; u64 at = em_ckpt(&m, ro);
    if (os_datasync(fd)) die("compaction fdatasync failed"); dbs_super(fd, seq, at, 1, dbs_tsum(seg, l.end, sh), 0); if (os_datasync(fd)) die("compaction fdatasync failed");
    u64 from = dbs->c_from, nops = 0; Buf w = { 0 };
    if (forked) { heap_base = NULL; heap_size = 1UL << 36; memset(&heap_local, 0, sizeof heap_local); hs = &heap_local; heap_map(0); }
    u64 nmn = dbs_slotn; u8 *nm = MAP_FAILED; for (; nmn >= 2 * l.end + (1UL << 30) && (nm = mmap(NULL, nmn, PROT_READ, MAP_SHARED, fd, 0)) == MAP_FAILED; nmn >>= 1) {}
    if (nm == MAP_FAILED) { close(fd); unlink(p); dbs->cstate = 0; free(seg); return; } /* no address space for the catch-up: give up this time */
    i64 t = ro ? (i64)(nm + ro) : 0; u64 since = 0;
    for (int round = 0; round < 64; round++) {
        u64 e = __atomic_load_n(&dbs->end, __ATOMIC_ACQUIRE); if (e - from < (1UL << 20) && round) break;
        for (; from < e;) { DbRec *r = (DbRec *)(dbsf.map + from); u64 n = sizeof *r + r->len;
            if (r->kind == REC_TXN) { w.n = 0; bput(&w, r, n - r->pad); u64 a2 = dbs_append_to(&l, &w, REC_TXN, r->seq, r->aux, r->time); dbs_replay((DbRec *)(nm + a2), &t, &nops); seq = r->seq; since += n; }
            from += n; }
        /* by heap use, not log bytes: every intermediate checkpoint leaves superseded nodes in the new file (a
         * catch-up under a bulk load checkpointed every 64 MB and left the copy at 2.2x its live size) */
        if (hs->used > dbs_ckpt_heap || round == 63 || __atomic_load_n(&dbs->end, __ATOMIC_ACQUIRE) - from < (1UL << 20)) { /* checkpoint the replayed tree into the new file */
            Em c = { &l, &b, seq, 1, nm, nmn, seg, 0, 0, 0 }; u64 r2; at = em_tree(&c, t, &r2, ro); db_release(t); t = r2 ? (i64)(nm + r2) : 0; ro = r2; since = 0; }
    }
    if (since) { Em c = { &l, &b, seq, 1, nm, nmn, seg, 0, 0, 0 }; u64 r2; at = em_tree(&c, t, &r2, ro); db_release(t); ro = r2; }
    if (os_datasync(fd)) die("compaction fdatasync failed"); munmap(nm, nmn); close(fd); free(b.p); free(w.p);
    if (dbs_acct_bad) { unlink(p); dbs->cstate = 0; free(seg); return; } /* the accounting broke (a bug): no file with a wrong table */
    dbs->c_from = from; dbs->c_seq = seq; dbs->c_root = ro; dbs->c_ck = at; dbs->c_end = l.end; dbs->c_prev = l.prev; dbs->c_live = dbs_tsum(seg, l.end, sh); dbs->c_secs = now() - t0; free(seg);
    __atomic_store_n(&dbs->cstate, 2, __ATOMIC_RELEASE);
}
static void dbs_compact_start(void) {
    { struct statvfs f; if (!fstatvfs(dbsf.fd, &f) && (u64)f.f_bavail * f.f_frsize < dbs->live + dbs->live / 4 + dbs_reserve) return; } /* a copy that cannot fit would fill the disk and fail */
    dbs->cstate = 1; dbs->c_pid = 0; dbs->c_from = dbs->end; dbs->c_seq = dbs->seq; i64 root = dbs->root;
    if (!dbs_shared) { dbs_compact_write(root, dbs->c_seq, 0); return; }
    pid_t p = fork(); if (p < 0) { dbs->cstate = 0; return; }
    if (!p) { if (fork()) _exit(0); /* the grandchild is adopted by init: nobody has to reap it */
        for (int fd = 3; fd < 4096; fd++) if (fd != dbsf.fd) close(fd);
        /* the copy is background work, held back by pacing (below), not by priority: an idle CPU or I/O class
         * starves it whenever the workers are busy, and a file that never compacts serves slower (bench/db at
         * 1M users: 18.6 to 22 GB for minutes, 15 to 28% slower than compact).  The lowest best-effort I/O
         * level only orders its requests behind the workers'. */
        if (!getenv("PURE_DB_COMPACT_FG")) {
#ifdef __linux__
        syscall(SYS_ioprio_set, 1 /* IOPRIO_WHO_PROCESS */, 0, 2 << 13 | 7 /* IOPRIO_CLASS_BE, level 7 */);
#elif defined(__APPLE__)
        setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS, IOPOL_THROTTLE);
#endif
        dbs_pace_on = 1; } dbs_pace_t0 = now(); const char *e = getenv("PURE_DB_COMPACT_MBPS"); dbs_pace_mbps = e ? atof(e) : 64;
        dbs->c_pid = getpid(); dbs_compact_write(root, dbs->c_seq, 1); _exit(0); }
    waitpid(p, 0, 0);
}
static void dbs_checkpoint(void);
/* ---- segments: the table of a CKPT record (in map at off) into the shared one; 1 if it has one */
static int dbs_load_table(u8 *map, u64 off, u64 upto) { /* upto: entries that may be nonzero now */
    DbRec *r = (DbRec *)(map + off); u64 pl = r->len - r->pad, at = pl >= 40 ? *(u64 *)((u8 *)(r + 1) + pl - 8) : ~0ULL; if (!dbs_segt || at > pl - 40) return 0;
    u64 *h = (u64 *)((u8 *)(r + 1) + at); if (h[0] != DBS_SEGM || h[3] != dbs->fsh || h[1] > dbs_nseg || at + 32 + 4 * h[1] > pl - 8) return 0;
    memset(dbs_segt, 0, 4 * (upto < dbs_nseg ? upto : dbs_nseg)); memcpy(dbs_segt, h + 4, 4 * h[1]); dbs->ck_begin = h[2]; dbs->ck_root = r->aux; return 1;
}
static void dbs_usage(void) {
    struct stat st; dbs->used = dbs->acct && !fstat(dbsf.fd, &st) ? (u64)st.st_blocks * 512 : dbs->end;
    if (dbs->acct && dbs->alloc != ~0ULL && dbs->alloc > dbs->end) dbs->used -= dbs->used < dbs->alloc - dbs->end ? dbs->used : dbs->alloc - dbs->end; /* not the zeros allocated ahead */
    if (dbs->acct) dbs->live = dbs_tsum(dbs_segt, dbs->end, dbs->fsh);
}
/* the first keys of the nodes in segment s: each leads a walk from the root to its node if it is still live */
static Buf dbs_ksb, dbs_kown; /* first keys of compact leaves: copies, freed by the next dbs_victims */
static void dbs_seg_keys(u64 s, Buf *tb) {
    int sh = dbs->fsh; u64 off = s << sh, e = off + (1ULL << sh); if (off < DBS_HDR) off = DBS_HDR; if (e > dbs->end) e = dbs->end;
    while (off + sizeof(DbRec) <= e) { DbRec *r = (DbRec *)(dbsf.map + off); if (r->magic != DBS_RECM || r->len > dbs->end - off - sizeof *r) return;
        u8 *p = (u8 *)(r + 1), *q = p + r->len - r->pad;
        if (r->kind == REC_CKPT) { u64 at = q - p >= 40 ? *(u64 *)(q - 8) : ~0ULL; q = at <= (u64)(q - p) - 40 && *(u64 *)(p + at) == DBS_SEGM ? p + at : p; } /* its nodes, before the table */
        if (r->kind != REC_TXN) for (; p + 8 <= q;) { u64 w = *(u64 *)p;
            if (!(w & 0xffffffff) && ((w >> 40 & 0xff) == 1 || (w >> 40 & 0xff) == 2)) { DN *x = (DN *)p; if (x->size < sizeof(DN) || x->size > (u64)(q - p)) break; /* a node: rc 0, pad 1 or 2 */
                if (x->n) { i64 k = x->pad == 2 ? key_copy(dks(x, 0, &dbs_ksb)) : DK(x, 0); if (x->pad == 2) bput(&dbs_kown, &k, 8); bput(tb, &k, 8); } p += dbs_nsize(x); }
            else { u64 z = (8 + w + 7) & ~7UL; if (z > (u64)(q - p)) break; p += z; } } /* a value blob, or a pad's zeros */
        off += sizeof *r + r->len; }
}
static int dbs_kcmp(const void *a, const void *b) { return kcmp(*(const i64 *)a, *(const i64 *)b); }
static int dbs_lcmp(const void *a, const void *b) { u32 x = dbs_segt[*(const u64 *)a] & DBS_LIVE, y = dbs_segt[*(const u64 *)b] & DBS_LIVE; return (x > y) - (x < y); }
/* cleaning: while the file uses more than dbs_clean_ratio times its live bytes, the sparsest segments below
 * the newest checkpoint (up to about one checkpoint's worth of live bytes) are marked, and their nodes' first
 * keys returned sorted in tb; the checkpoint writes their live nodes again.  Returns how many were marked. */
static u64 dbs_victims(Buf *tb) {
    int sh = dbs->fsh; u64 S = 1ULL << sh, lim = dbs->ck_begin >> sh, dead = 0; tb->n = 0; dbs_usage();
    for (size_t i = 0; i < dbs_kown.n / 8; i++) free(((void **)dbs_kown.p)[i]); dbs_kown.n = 0;
    for (u64 s = 0; s <= dbs->end >> sh; s++) if (dbs_sst[s] == 1 || dbs_sst[s] == 2) dead += S; /* free already, waiting to be punched: cleaning cannot do better */
    if (dbs->used <= dbs_clean_ratio * dbs->live + 8 * S + dead) return 0;
    static Buf ix; ix.n = 0;
    for (u64 s = 0; s < lim; s++) { u32 v = dbs_segt[s]; if (!dbs_sst[s] && !(v & DBS_CONT) && (v & DBS_LIVE) && (v & DBS_LIVE) < S - S / 4) bput(&ix, &s, 8); }
    u64 n = ix.n / 8, *v = (u64 *)ix.p, budget = dbs->ck_bytes - dbs->ck_clean > 4 * S ? dbs->ck_bytes - dbs->ck_clean : 4 * S, got = 0, k = 0; qsort(v, n, 8, dbs_lcmp);
    for (; k < n && k < 256 && got < budget; k++) { got += dbs_segt[v[k]] & DBS_LIVE; dbs_segt[v[k]] |= DBS_VIC; dbs_seg_keys(v[k], tb); }
    qsort(tb->p, tb->n / 8, 8, dbs_kcmp); dbs->cleaned += got; dbs->ck_clean = got; return k;
}
/* after a checkpoint is durable: segments found dead by the one before are queued (for readers, see dbs_punch),
 * and dead ones below where this one began wait for the next */
static void dbs_retire(u64 begin) {
    int sh = dbs->fsh; u64 E = dbs->epoch + 1, lim = begin >> sh, top = dbs->end >> sh;
    for (u64 s = 0; s <= top; s++) {
        if (dbs_sst[s] == 1) { dbs_sst[s] = 2; dbs_sqe[s] = E; if (!dbs->npq++ || E < dbs->pq_lo) dbs->pq_lo = E; }
        else if (!dbs_sst[s] && s < lim && !(dbs_segt[s] & DBS_LIVE)) dbs_sst[s] = 1; }
}
/* punch the queued segments that no version a reader can still hold reaches (g: the oldest epoch pinned or
 * pending), unless a backup reads the file (DIR/readers, a shared lock) or a compaction copies it */
static void dbs_punch(u64 g) {
    if (!dbs->npq || dbs->cstate || !dbs->acct || g < dbs->pq_lo) return;
    if (dbs_rfd >= 0 && flock(dbs_rfd, LOCK_EX | LOCK_NB)) return;
    int sh = dbs->fsh; u64 lo = ~0ULL, top = dbs->end >> sh;
    for (u64 s = 0; s <= top && dbs->npq; s++) if (dbs_sst[s] == 2) {
        if (dbs_sqe[s] > g) { if (dbs_sqe[s] < lo) lo = dbs_sqe[s]; continue; }
        u64 a = s << sh, b = a + (1ULL << sh); if (a < DBS_HDR) a = DBS_HDR; os_punch(dbsf.fd, a, b - a); dbs_sst[s] = 3; dbs->npq--; dbs->punched += b - a; }
    dbs->pq_lo = lo; if (dbs_rfd >= 0) flock(dbs_rfd, LOCK_UN);
}
/* PURE_DB_ACCT_CHECK: the table against a full walk of the tree just written */
static void dbs_walk_credit(u32 *t, int sh, u64 o) {
    DN *x = (DN *)(dbsf.map + o); dbs_credit(t, sh, o, dbs_nsize(x), 1); if (x->pad == 2) return;
    for (int i = 0; i < x->n; i++) { u64 v = (u8 *)DV(x, i) - dbsf.map; if (!x->leaf) dbs_walk_credit(t, sh, v); else if (v != DBS_ZERO) dbs_credit(t, sh, v, em_blob_size(DV(x, i)), 1); }
}
static void dbs_acct_check(u64 ro, u64 end) {
    int sh = dbs->fsh; u64 ns = (end >> sh) + 1; u32 *t = xcalloc(ns, 4); if (ro) dbs_walk_credit(t, sh, ro);
    for (u64 s = 0; s < ns; s++) if (t[s] != (dbs_segt[s] & DBS_LIVE)) die("segment accounting: segment %llu has %u live bytes, the table says %u", (unsigned long long)s, t[s], dbs_segt[s] & DBS_LIVE);
    free(t);
}
/* under the lock, after the copy is done: append the records written since, replay them, swap files */
static void dbs_switch(void) {
    char p[4200], q[4200]; dbs_path(p, sizeof p, "data.new"); dbs_path(q, sizeof q, "data"); double t0 = now(); u64 old = dbs->end;
    int fd = open(p, O_RDWR); if (fd < 0) die("cannot open %s", p); u64 g = dbs->gen + 1; u8 *b = dbs_slot[g & 1];
    if (mmap(b, dbs_slotn, PROT_READ, MAP_SHARED | MAP_FIXED, fd, 0) != b) die("cannot map %s", p);
    u64 ue = dbs->fsh ? (dbs->end >> dbs->fsh) + 1 : dbs_nseg; if (ue > dbs_nseg) ue = dbs_nseg;
    dbs->fsh = ((u64 *)b)[3]; memset(dbs_sst, 0, ue); dbs->npq = 0; dbs->acct = dbs_load_table(b, dbs->c_ck, ue); /* the copy's table; nothing of the old file is queued any more */
    DbLog l = { fd, dbs->c_end, dbs->c_prev, dbs->acct ? dbs_segt : NULL, (int)dbs->fsh }; i64 root = dbs->c_root ? (i64)(b + dbs->c_root) : 0; u64 seq = dbs->c_seq, nops = 0, since = 0; Buf w = { 0 };
    for (u64 off = dbs->c_from; off < dbs->end;) { DbRec *r = (DbRec *)(dbsf.map + off); u64 n = sizeof *r + r->len;
        if (r->kind == REC_TXN) { w.n = 0; bput(&w, r, n - r->pad); u64 at = dbs_append_to(&l, &w, REC_TXN, r->seq, r->aux, r->time); dbs_replay((DbRec *)(b + at), &root, &nops); seq = r->seq; since += n; }
        off += n; }
    free(w.p);
    if (seq != dbs->seq) die("compaction: replayed to commit %llu, not %llu", (unsigned long long)seq, (unsigned long long)dbs->seq);
    if (os_datasync(fd) || rename(p, q)) die("cannot install the compacted database"); dbs_syncdir();
    if (flock(fd, LOCK_EX | LOCK_NB)) die("cannot lock the compacted database");
    close(dbsf.fd); dbsf.fd = fd; dbsf.map = b; dbs_mygen = g;
    dbs->end = l.end; dbs->alloc = l.end; dbs->prev = l.prev; dbs->nsuper = 1; dbs->since = since; dbs->nsince = 0; dbs->live = dbs->c_live; dbs->used = l.end; dbs->compactions++;
    dbs->switch_epoch = dbs->epoch + 1; dbs->cstate = 0;
    dbs_publish_gen(root, seq, g); /* the gen moved with it, so any result computed on the old file reruns */
    dbs_checkpoint();
    if (dbs->verbose) fprintf(stderr, "pure db: compacted %.1f MB to %.1f MB (live copy %.1f MB) at commit %llu: copy %.0f ms in the background, switch %.1f ms under the lock (%llu commits replayed)\n",
                             old / 1e6, dbs->end / 1e6, dbs->c_live / 1e6, (unsigned long long)dbs->c_seq, dbs->c_secs * 1e3, (now() - t0) * 1e3, (unsigned long long)(seq - dbs->c_seq));
}

/* ---- checkpoint: write the current tree (only the nodes not in the file yet), fsync, point a superblock
 * at it, and publish the mapped root in place of the heap root, whose nodes are freed once no reader holds
 * them.  A commit that checkpoints then starts a compaction if the file has outgrown twice its live size. */
static void dbs_checkpoint(void) {
    u32 *seg = dbs->acct ? dbs_segt : NULL; int sh = dbs->fsh; DbLog l = { dbsf.fd, dbs->end, dbs->prev, seg, sh };
    /* disk full: a checkpoint writes the values committed since the last (TXN bytes, `since`), their paths and up to a
     * cleaning budget, all inside space allocated first.  Without room for cleaning it only checkpoints; without room for
     * that it is put off (the log holds every commit, recovery replays them), never half written */
    u64 S = sh ? 1ULL << sh : 0, base = dbs->end + 2 * dbs->since + 4 * S + (8ULL << 20), cb = dbs->ck_bytes > 4 * S ? dbs->ck_bytes : 4 * S;
    int clean = dbs_room(base + cb); if (!clean && !dbs_room(base)) { dbs_full_note("checkpoint put off"); return; }
    Em m = { &l, &dbs_em, dbs->seq, 1, dbsf.map, dbsf.mapn, seg, 0, 0, 0 }; static Buf tb; u64 nv = 0;
    dbs->ck_clean = 0; if (seg && !dbs->cstate && clean) { nv = dbs_victims(&tb); m.t = (i64 *)tb.p; m.nt = tb.n / 8; }
    u64 begin = dbs->end, ro, at = em_tree(&m, dbs->root, &ro, dbs->ck_root); dbs->prev = l.prev; __atomic_store_n(&dbs->end, l.end, __ATOMIC_RELEASE);
    if (nv) for (u64 s = 0; s <= begin >> sh; s++) dbs_segt[s] &= ~DBS_VIC;
    if (seg && dbs_acct_bad) { dbs->acct = 0; fprintf(stderr, "pure db: segment accounting went wrong; nothing more is reclaimed until the next compaction\n"); }
    if (dbs->acct && getenv("PURE_DB_ACCT_CHECK")) dbs_acct_check(ro, l.end);
    dbs_fsync(); dbs_super(dbsf.fd, dbs->seq, at, dbs->nsuper + 1, dbs->live, dbs->txh); dbs_fsync(); dbs->nsuper++;
    if (dbs->acct) { dbs_retire(begin); dbs->ck_root = ro; dbs->ck_begin = begin; dbs->ck_bytes = l.end - begin; }
    dbs_usage();
    dbs->ckpt_off = at; dbs->since = dbs->nsince = 0; dbs->ckpts++; __atomic_store_n(&dbs->written, dbs->seq, __ATOMIC_RELEASE); __atomic_store_n(&dbs->durable, dbs->seq, __ATOMIC_RELEASE);
    dbs_publish(ro ? (i64)(dbsf.map + ro) : 0, dbs->seq);
}
/* the write set of a commit, straight into the record: db_diff's walk (shared subtrees skipped), emitting
 * each changed key with its new value from the new tree, or a tombstone */
static void dbs_op(Buf *b, i64 k, i64 v) { bput(b, (void *)k, 8 + *(i64 *)k); while (b->n & 7) bput(b, "", 1);
    if (v) { bput(b, (void *)v, 8 + *(i64 *)v); while (b->n & 7) bput(b, "", 1); } else { i64 t = -1; bput(b, &t, 8); } }
/* the same walk for any visitor: f(ctx, key, new value or 0 for a deletion); a nonzero return stops it */
static int dbs_walk(i64 a, i64 bb, int (*f)(void *, i64, i64), void *ctx) {
    DbIt x, y; it_init(&x, a); it_init(&y, bb); int n = 0;
#define DBS_V(k, v) do { n++; if (f(ctx, k, v)) return n; } while (0)
    while (x.h && y.h) {
        int fx = it_fresh(&x), fy = it_fresh(&y), skip = 0;
        for (int p = fx; p < x.h && !skip; p++) for (int q = fy; q < y.h; q++) if (x.n[p] == y.n[q]) { it_pop(&x, p); it_pop(&y, q); skip = 1; break; }
        if (skip) continue;
        DN *lx = x.n[x.h - 1], *ly = y.n[y.h - 1]; int ix = x.i[x.h - 1], iy = y.i[y.h - 1]; i64 kx = dk(lx, ix), ky = dk(ly, iy); int c = kcmp(kx, ky);
        if (c < 0) { DBS_V(kx, 0); it_next(&x); }
        else if (c > 0) { DBS_V(ky, dv(ly, iy)); it_next(&y); }
        else { i64 vy = dv(ly, iy); if (!blob_eq(dv(lx, ix), vy)) DBS_V(ky, vy); it_next(&x); it_next(&y); } }
    for (; x.h; it_next(&x)) DBS_V(dk(x.n[x.h - 1], x.i[x.h - 1]), 0);
    for (; y.h; it_next(&y)) DBS_V(dk(y.n[y.h - 1], y.i[y.h - 1]), dv(y.n[y.h - 1], y.i[y.h - 1]));
#undef DBS_V
    return n;
}
static int dbs_op_v(void *b, i64 k, i64 v) { dbs_op(b, k, v); return 0; }
/* a write set as (key, value or 0) pointers into the result's nodes, valid while its snapshot is pinned: computed
 * by a worker before it takes the commit lock, so the lock covers only the append and the publish */
typedef struct { i64 *p; int n, cap; } DbWs;
static int dbs_ws_v(void *w, i64 k, i64 v) { DbWs *x = w; if (x->n == x->cap) { x->cap = x->cap ? 2 * x->cap : 256; x->p = realloc(x->p, 16 * x->cap); } x->p[2 * x->n] = k; x->p[2 * x->n + 1] = v; x->n++; return 0; }
static void dbs_ws(DbWs *w, i64 a, i64 b) { w->n = 0; if (a != b) dbs_walk(a, b, dbs_ws_v, w); }
/* the same from the keys the handler put or deleted (db_wkeys), looked up in its result, whose new paths are
 * still in cache: a superset of the diff (a key put back to its old value is written again, which replay and
 * rebase both treat as a no-op, since a rebase requires that no commit since touched that key).  Every key at
 * which b differs from a was put or deleted on the way, unless db-empty was used: then the diff. */
static void dbs_ws_keys(DbWs *w, i64 a, i64 b) {
    if (db_wk_full || db_wlog_full) { dbs_ws(w, a, b); return; }
    w->n = 0; if (a == b) return;
    for (int i = 0; i < db_wkn; i++) { i64 k = db_wkeys[i]; int dup = 0; for (int j = 0; j < i && !dup; j++) dup = !kcmp(db_wkeys[j], k); if (dup) continue; dbs_ws_v(w, k, db_find(b, k)); }
}
static int dbs_diff_ops(i64 a, i64 bb, Buf *b) { return dbs_walk(a, bb, dbs_op_v, b); }
/* a handler ran on snapshot s (commit sseq) and returned nd, but commits up to c's moved the database meanwhile.
 * If none of their write sets (their TXN records, still in this file) touches what the handler read or wrote
 * (db_wlog), it would compute the same on c, so its own write set replayed onto c is exactly the rerun's result:
 * returns that, or -1 to rerun.  Under the lock, same file generation. */
static int dbs_apply_v(void *x, i64 k, i64 v) { *(i64 *)x = v ? db_put(*(i64 *)x, k, v) : db_del(*(i64 *)x, k); return 0; }
static i64 dbs_met; /* the written key that made the last rebase fail, 0: the log was full or too far behind */
static i64 dbs_rebase(DbWs *w, u64 sseq, i64 c, u64 cseq) {
    dbs_met = 0;
    if (db_wlog_full || cseq - sseq > 1024 || !dbs_file) return -1;
    for (u64 j = sseq + 1; j <= cseq; j++) { DbRec *r = (DbRec *)(dbsf.map + dbs->roff[j & 1023]); if (r->seq != j || r->kind != REC_TXN) return -1;
        const u8 *p = (const u8 *)(r + 1), *e = p + r->len - r->pad;
        while (p < e) { i64 k = (i64)p; if (db_wlog_meets(k)) { dbs_met = k; return -1; } p += (8 + *(i64 *)p + 7) & ~7UL; i64 vl = *(i64 *)p; p += vl < 0 ? 8 : (8 + vl + 7) & ~7UL; } }
    /* a value the handler took from its snapshot may be a blob in the file that a checkpoint since has replaced and
     * that will be punched once the snapshot is released: the result gets its own copy */
    i64 x = c; for (int i = 0; i < w->n; i++) { i64 v = w->p[2 * i + 1];
        if (v && (u8 *)v >= dbs_slot[0] && (u8 *)v < dbs_slot[0] + 2 * dbs_slotn) { i64 *q = db_alloc(8 + *(i64 *)v); memcpy(q, (void *)v, 8 + *(i64 *)v); v = (i64)q; }
        dbs_apply_v(&x, w->p[2 * i], v); }
    return x;
}
/* ---- commit, under the lock: start is the version the result was computed from (still current), nd the
 * result.  Appends the write set and publishes; returns the new seq, or 0 if nothing changed. */
static u64 dbs_commit_ws(i64 start, i64 nd, DbWs *w) { /* start: current; nd: start plus the write set w */
    if (nd == start || !w->n) return 0; u64 seq = dbs->seq + 1;
    if (dbs_file) {
        Buf *b = &dbs_tx; b->n = 0; DbRec z = { 0 }; bput(b, &z, sizeof z); for (int i = 0; i < w->n; i++) dbs_op(b, w->p[2 * i], w->p[2 * i + 1]);
        if (dbs_full_check(b->n)) return DBS_FULL;
        dbs->roff[seq & 1023] = dbs_append(b, REC_TXN, seq, w->n); dbs->txh = dbs->prev.a; dbs->since += b->n; dbs->nsince++;
    }
    dbs_publish(db_keep(nd), seq); dbs->commits++;
    __atomic_store_n(&dbs->written, seq, __ATOMIC_RELEASE);
    if (dbs_file && (dbs->since > dbs_ckpt_bytes || dbs->nsince > dbs_ckpt_commits || hs->used > dbs_ckpt_heap)) { /* commits bound recovery's replay: about 20 us each with a warm cache, 75 us cold, at 1M users */ dbs_checkpoint();
        if (dbs->cstate == 1 && dbs->c_pid > 0 && kill(dbs->c_pid, 0) && errno == ESRCH) { char p[4200]; dbs_path(p, sizeof p, "data.new"); unlink(p);
            if (dbs->verbose) fprintf(stderr, "pure db: the compaction child %lld died; starting over\n", (long long)dbs->c_pid); dbs->c_pid = 0; dbs->cstate = 0; }
        if (!dbs->cstate && dbs->drop_gen == dbs->gen && (dbs->used > dbs_compact_ratio * dbs->live + dbs_compact_min || dbs->end > (dbs->fsh && dbs_nsegs(dbs->fsh) << dbs->fsh < dbs_slotn ? dbs_nsegs(dbs->fsh) << dbs->fsh : dbs_slotn) / 2)) dbs_compact_start(); }
    return seq;
}
/* an empty TXN record: the database as it was under the next sequence number (a new primary's first record in a
 * cluster, src/dbnet.c, so that acknowledging it acknowledges everything before it) */
static u64 dbs_commit_mark(void) {
    u64 seq = dbs->seq + 1;
    if (dbs_file) { Buf *b = &dbs_tx; b->n = 0; DbRec z = { 0 }; bput(b, &z, sizeof z); dbs->roff[seq & 1023] = dbs_append(b, REC_TXN, seq, 0); dbs->txh = dbs->prev.a; dbs->since += b->n; dbs->nsince++; }
    dbs_publish(dbs->root, seq); dbs->commits++; __atomic_store_n(&dbs->written, seq, __ATOMIC_RELEASE); return seq;
}
/* a clean stop (SIGTERM, SIGINT): checkpoint what the log holds after the newest checkpoint, so the next start
 * replays nothing.  Under the commit lock, from the event loop (never from the handler: the lock may be held). */
static int dbs_lock_tries = 200;
static void dbs_shutdown(void) { if (!dbs || !dbs_file) return; dbs_lock(); if (dbs->nsince) dbs_checkpoint(); dbs_unlock(); }
static DbWs dbs_ws1;
static u64 dbs_commit(i64 start, i64 nd) { dbs_ws(&dbs_ws1, start, nd); return dbs_commit_ws(start, nd, &dbs_ws1); }
/* wait until every commit up to need is on disk: whoever takes the sync lock first syncs for everyone
 * whose record was already appended (group commit).  need itself may be above `written`: a version is
 * published (and can be read) just before written moves, but its record was appended before either. */
static void dbs_sync(u64 need) {
    if (!dbs_file || __atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE) >= need) return;
    pthread_mutex_lock(&dbs->synclock);
    if (__atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE) < need) { u64 t = __atomic_load_n(&dbs->written, __ATOMIC_ACQUIRE);
        dbs_maps(__atomic_load_n(&dbs->gen, __ATOMIC_ACQUIRE)); /* a record up to t in a newer file implies that file's generation is visible; older records were synced by the switch */
        double t0 = now(); if (os_datasync(dbsf.fd)) die("database fdatasync failed"); dbs->tsync += now() - t0; dbs->nsync++; __atomic_store_n(&dbs->durable, t > need ? t : need, __ATOMIC_RELEASE); }
    pthread_mutex_unlock(&dbs->synclock);
}
/* the same from a worker's sync thread (src/host.c), which must not remap the file under the event loop: it
 * fsyncs its own descriptor of DIR/data, reopened when the generation moves.  The path names a generation at
 * least as new as the one read after `written`, and records in an older one were synced by the switch. */
static int dbs_sfd = -1; static u64 dbs_sgen;
static void dbs_sync_bg(u64 need) {
    if (!dbs_file || __atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE) >= need) return;
    pthread_mutex_lock(&dbs->synclock);
    if (__atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE) < need) { u64 t = __atomic_load_n(&dbs->written, __ATOMIC_ACQUIRE), g = __atomic_load_n(&dbs->gen, __ATOMIC_ACQUIRE);
        if (dbs_sfd < 0 || g != dbs_sgen) { char p[4200]; dbs_path(p, sizeof p, "data"); int fd = open(p, O_RDWR); if (fd < 0) die("cannot reopen %s", p); if (dbs_sfd >= 0) close(dbs_sfd); dbs_sfd = fd; dbs_sgen = g; }
        double t0 = now(); if (os_datasync(dbs_sfd)) die("database fdatasync failed"); dbs->tsync += now() - t0; dbs->nsync++; __atomic_store_n(&dbs->durable, t > need ? t : need, __ATOMIC_RELEASE); }
    pthread_mutex_unlock(&dbs->synclock);
}
/* ---- open: dir NULL is a database in memory only.  shared: map the heap and control block for forked
 * workers.  at_seq (0 = all) stops replay at that commit, read-only, for backups and point-in-time reads. */
/* replay applies a TXN record's writes to *x, a tree in the arena above mark (or *root itself), and folds it into
 * the counted heap as *root every 4096 writes; dbs_fold folds the rest.  Recovery replays a run of records
 * before folding, up to dbs_fold_at bytes of arena: folding after each commit copied every touched path into the heap once
 * per commit (half of replay), and while one tree is being built nodes above mark change in place (db_mut_lo).
 * Uses the arena above its current top only: a request may be live below it. */
static void dbs_fold(i64 *x, i64 *root, u64 mark) { if (*x == *root) return; i64 kept = db_keep(*x); db_release(*root); arena_ctl[0] = mark; *root = *x = kept; }
static u64 dbs_fold_at; /* recovery: arena bytes the replayed tree may use before it is folded (fewer, larger folds) */
static void dbs_replay_ops(DbRec *r, i64 *x, i64 *root, u64 *nops, u64 mark) {
    const u8 *p = (const u8 *)(r + 1), *e = p + r->len - r->pad; db_mut_lo = mark;
    while (p < e) { i64 k = (i64)p, kl = *(i64 *)p; p += (8 + kl + 7) & ~7UL; i64 vl = *(i64 *)p;
        if (vl < 0) { *x = db_del(*x, k); p += 8; } else { *x = db_put(*x, k, (i64)p); p += (8 + vl + 7) & ~7UL; }
        if (++*nops % 4096 == 0 && arena_ctl[0] - mark >= dbs_fold_at) dbs_fold(x, root, mark); }
    db_mut_lo = 0;
}
static void dbs_replay(DbRec *r, i64 *root, u64 *nops) { u64 mark = arena_ctl[0]; i64 x = *root; dbs_replay_ops(r, &x, root, nops, mark); dbs_fold(&x, root, mark); }
/* a TXN payload is [len][key] then [len][value] or a -1 tombstone, each padded to 8: checked before replay, because
 * a record whose hash checks may still be one this code wrote wrongly, and replay would read past it (make fuzz) */
static int dbs_txn_ok(DbRec *r) {
    const u8 *p = (const u8 *)(r + 1), *e = p + r->len - r->pad;
    while (p < e) { if (e - p < 16) return 0; i64 kl = *(i64 *)p; if (kl < 0 || (u64)kl > (u64)(e - p) - 16) return 0; p += (8 + kl + 7) & ~7UL;
        if (e - p < 8) return 0; i64 vl = *(i64 *)p; if (vl < -1 || (vl >= 0 && (u64)vl > (u64)(e - p) - 8)) return 0; p += vl < 0 ? 8 : (8 + vl + 7) & ~7UL; }
    return p == e;
}
/* recovery prefetch: replay is one thread descending the checkpoint's tree once per logged write, and on a cold page
 * cache every descent waits on random reads of the file (about 100 us a commit at 1M users).  Threads walk the
 * same records ahead of it, header checks only (the replay thread still checks every hash and drops what fails), and
 * descend the checkpoint tree for each key, so the reads the replay will wait on are in flight together.  They only
 * read the mapping: the result of recovery cannot depend on them. */
enum { DBS_PFT = 16 };
typedef struct { u8 *map; u64 off, size; i64 root; int i; volatile int *stop; } DbPf;
static void *dbs_pf_main(void *a) { DbPf *f = a; u64 off = f->off; volatile i64 sink = 0;
    for (u64 j = 0; !*f->stop && off + sizeof(DbRec) <= f->size; j++) { DbRec *r = (DbRec *)(f->map + off);
        if (r->magic != DBS_RECM || r->kind < REC_TXN || r->kind > REC_NODES || r->len > f->size - off - sizeof *r || (r->len & 7)) break;
        if (r->kind == REC_CKPT) break; /* replay restarts from that checkpoint's tree */
        if (r->kind == REC_TXN && (int)(j % DBS_PFT) == f->i && dbs_txn_ok(r)) {
            const u8 *p = (const u8 *)(r + 1), *e = p + r->len - r->pad;
            while (p < e && !*f->stop) { i64 k = (i64)p, kl = *(i64 *)p; p += (8 + kl + 7) & ~7UL; i64 vl = *(i64 *)p; p += vl < 0 ? 8 : (8 + vl + 7) & ~7UL; sink += db_touch(f->root, k); } }
        off += sizeof *r + r->len; }
    (void)sink; return NULL; }
static i64 dbstore_open(const char *dir, int shared, int writable, u64 at_seq, int quiet) {
    if (shared) { dbs = mmap(NULL, sizeof *dbs, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0); if (dbs == MAP_FAILED) die("mmap db control");
        if (heap_base) die("database heap mapped before the store"); hs = &dbs->heap; heap_map(1); }
    else { dbs = xcalloc(1, sizeof *dbs); if (!heap_base) heap_map(0); }
    pthread_mutexattr_t a; pthread_mutexattr_init(&a); if (shared && pthread_mutexattr_setpshared(&a, PTHREAD_PROCESS_SHARED)) die("process-shared mutexes unsupported");
    pthread_mutex_init(&dbs->synclock, &a);
    pthread_mutex_init(&dbs->lock, &a); pthread_mutexattr_destroy(&a);
    for (int w = 0; w < DBS_MAXW; w++) dbs->pins[w] = ~0ULL;
    const char *e; if ((e = getenv("PURE_DB_CKPT_MB"))) dbs_ckpt_bytes = (u64)(atof(e) * (1 << 20)); if ((e = getenv("PURE_DB_CKPT_COMMITS"))) dbs_ckpt_commits = strtoull(e, 0, 10); if ((e = getenv("PURE_DB_HEAP_MB"))) dbs_ckpt_heap = (u64)(atof(e) * (1 << 20));
    if ((e = getenv("PURE_DB_COMPACT_MB"))) dbs_compact_min = (u64)(atof(e) * (1 << 20)); if ((e = getenv("PURE_DB_COMPACT_RATIO"))) dbs_compact_ratio = atof(e);
    if ((e = getenv("PURE_DB_RESERVE_MB"))) dbs_reserve = (u64)(atof(e) * 1048576); /* headroom a commit must leave allocated (disk full, above) */
    if ((e = getenv("PURE_DB_SEG_KB"))) { int k = 10; while (k < 29 && (1ULL << k) < (u64)(atof(e) * 1024)) k++; dbs_sh_new = k < 14 ? 14 : k; } /* new files only */
    if ((e = getenv("PURE_DB_CLEAN_RATIO"))) dbs_clean_ratio = atof(e);
    dbs_shared = shared; if (!dir) return 0;
    snprintf(dbs_dir, sizeof dbs_dir, "%s", dir); if (writable) { char p[4200]; dbs_path(p, sizeof p, "data.new"); unlink(p); } /* an unfinished compaction */
    dbs_file = 1; memset(&dbsf, 0, sizeof dbsf);
    if (writable) mkdir(dir, 0755);
    char path[4096]; snprintf(path, sizeof path, "%s/data", dir);
    dbsf.fd = open(path, writable ? O_RDWR | O_CREAT : O_RDONLY, 0644); if (dbsf.fd < 0) die("cannot open database %s", path);
    if (writable) for (int i = 0; flock(dbsf.fd, LOCK_EX | LOCK_NB); i++) { /* after kill -9 the dying workers hold it while they unmap: wait up to 10 s (pure serve --takeover: while the old server drains) */
        if (i == dbs_lock_tries) die("database %s is in use by another process", path); usleep(50000); }
    struct stat st; fstat(dbsf.fd, &st); u64 size = st.st_size;
    if (!size && writable) { dbs_header(dbsf.fd, dbs_sh_new); if (os_datasync(dbsf.fd)) die("cannot write %s", path);
        int dfd = open(dir, O_RDONLY); if (dfd >= 0) { fsync(dfd); close(dfd); } size = DBS_HDR; }
    if (size < DBS_HDR) die("%s: not a database", path);
    /* two ranges reserved before any fork: generation g of the file lives at range g % 2 in every worker */
    u8 *rs = MAP_FAILED; for (u64 n = 1UL << 44; n >= 1UL << 30 && rs == MAP_FAILED; n >>= 1) { rs = mmap(NULL, 2 * n, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); dbs_slotn = n; }
    if (rs == MAP_FAILED) die("cannot reserve address space for %s", path); dbs_slot[0] = rs; dbs_slot[1] = rs + dbs_slotn;
    dbsf.map = mmap(rs, dbs_slotn, PROT_READ, MAP_SHARED | MAP_FIXED, dbsf.fd, 0); dbsf.mapn = dbs_slotn; if (dbsf.map != rs) die("cannot map %s", path);
    if (*(u64 *)dbsf.map != DBS_MAGIC) die("%s: not a database (magic)", path);
    dbs->fsh = ((u64 *)dbsf.map)[3]; if (dbs->fsh && (dbs->fsh < 14 || dbs->fsh > 29)) die("%s: bad segment size", path);
    if (writable) { int sh = dbs->fsh ? (int)dbs->fsh : dbs_sh_new; dbs_nseg = dbs_nsegs(sh); size_t z = 13 * dbs_nseg; /* the table, states and epochs: shared, and only touched where used */
        u8 *t = shared ? mmap(NULL, z, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0) : xcalloc(1, z); if (t == MAP_FAILED) die("mmap segment table");
        dbs_sqe = (u64 *)t; dbs_segt = (u32 *)(t + 8 * dbs_nseg); dbs_sst = t + 12 * dbs_nseg; }
    { char rp[4200]; dbs_path(rp, sizeof rp, "readers"); dbs_rfd = open(rp, O_RDWR | O_CREAT, 0644); /* a backup reading beside the server holds it shared: no punching meanwhile */
      if (!writable && dbs_rfd < 0) dbs_rfd = open(rp, O_RDONLY); /* a reader that may not write there locks the file all the same */
      if (!writable && dbs_rfd >= 0) flock(dbs_rfd, LOCK_SH); }
    if (ndbmaps == 64) die("too many database files"); dbmaps[ndbmaps].base = rs; dbmaps[ndbmaps].n = 2 * dbs_slotn; dbmaps[ndbmaps].dev = st.st_dev; dbmaps[ndbmaps++].ino = st.st_ino;
    /* the newest superblock whose checkpoint record checks */
    DbSuper *sb[2] = { (DbSuper *)(dbsf.map + 1024), (DbSuper *)(dbsf.map + 1088) }; DbRec *ck = NULL; u64 off = DBS_HDR, seq = 0; H prev = { 0, 0 }; i64 root = 0;
    int ok[2]; for (int i = 0; i < 2; i++) ok[i] = sb[i]->magic == DBS_SUPM && heq(hbytes((u8 *)sb[i] + 16, sizeof(DbSuper) - 16), sb[i]->hash);
    int order[2] = { 0, 1 }; if (ok[1] && (!ok[0] || sb[1]->n > sb[0]->n)) { order[0] = 1; order[1] = 0; }
    for (int j = 0; j < 2 && !ck; j++) { DbSuper *s = sb[order[j]];
        if (ok[order[j]] && (!at_seq || s->seq <= at_seq) && (ck = dbs_rec(s->ckpt, size, NULL)) && ck->kind == REC_CKPT && ck->seq == s->seq) { dbs->nsuper = s->n; dbs->live = s->pad[0]; dbs->txh = s->pad[1]; off = s->ckpt; } else ck = NULL; }
    dbs->ck_begin = DBS_HDR; dbs->acct = writable && dbs->fsh && (ck ? dbs_load_table(dbsf.map, off, 0) : 1); /* no checkpoint yet: nothing live in the file */
    u64 nops = 0, nrec = 0;
    if (ck) { root = ck->aux ? (i64)(dbsf.map + ck->aux) : 0; seq = ck->seq; prev = ck->hash; dbs->ckpt_off = off; off += sizeof *ck + ck->len; }
    arena_reset(); double t0 = now(); u64 mark = arena_ctl[0]; i64 x = root; dbs_fold_at = 256UL << 20;
    volatile int pf_stop = 0; DbPf pf[DBS_PFT]; pthread_t pft[DBS_PFT]; int npf = 0;
    if (root && size - off > (1 << 20) && !getenv("PURE_DB_NO_PREFETCH")) { sigset_t all, old; sigfillset(&all); pthread_sigmask(SIG_BLOCK, &all, &old);
        for (int i = 0; i < DBS_PFT; i++) { pf[i] = (DbPf){ dbsf.map, off, size, root, i, &pf_stop }; if (pthread_create(&pft[npf], 0, dbs_pf_main, &pf[i])) break; npf++; }
        pthread_sigmask(SIG_SETMASK, &old, 0); }
    for (DbRec *r; (r = dbs_rec(off, size, &prev)); off += sizeof *r + r->len) {
        if (at_seq && r->seq > at_seq) break;
        if (r->kind == REC_TXN) { if (r->seq != seq + 1 || !dbs_txn_ok(r)) break; dbs_replay_ops(r, &x, &root, &nops, mark); seq = r->seq; dbs->txh = r->hash.a; nrec++; dbs->since += sizeof *r + r->len; dbs->nsince++; }
        else if (r->kind == REC_CKPT) { arena_ctl[0] = mark; db_release(root); x = root = r->aux ? (i64)(dbsf.map + r->aux) : 0; seq = r->seq; dbs->ckpt_off = off; dbs->since = dbs->nsince = 0; if (dbs->acct) dbs->acct = dbs_load_table(dbsf.map, off, (off >> dbs->fsh) + 1); }
        if (dbs->acct) dbs_spans(dbs_segt, dbs->fsh, off, sizeof *r + r->len);
        prev = r->hash; }
    u64 top = arena_ctl[0]; dbs_fold(&x, &root, mark); dbs_fold_at = 0; pf_stop = 1; for (int i = 0; i < npf; i++) pthread_join(pft[i], 0);
    { u64 a = (mark + 4095) & ~4095UL; if (top > a) madvise((void *)a, top - a, MADV_DONTNEED); } /* forked workers need not inherit it */
    if (off < size && !at_seq) { u64 z = off; while (z < size && z < off + 4096 && !dbsf.map[z]) z++; if (z == off + 4096) z = size; /* zeros: the preallocated tail, not a torn commit (garbage further on is harmless: it cannot continue the chain) */
        if (!quiet && z < size) fprintf(stderr, "%s: dropped %llu bytes of an incomplete commit after commit %llu\n", path, (unsigned long long)(size - off), (unsigned long long)seq);
        if (writable && z < size) { if (ftruncate(dbsf.fd, off) || os_datasync(dbsf.fd)) die("cannot truncate %s", path); size = off; } }
    dbs->alloc = size; /* the zeros past end stay: appends overwrite them */
    dbs->verbose = !quiet;
    if (!quiet && writable) fprintf(stderr, "%s: commit %llu, %lld keys; replayed %llu commits (%llu writes) after the checkpoint in %.2f s\n", path, (unsigned long long)seq, (long long)db_count(root), (unsigned long long)nrec, (unsigned long long)nops, now() - t0);
    dbs->end = off; dbs->prev = prev; dbs->root = root; dbs->seq = dbs->written = dbs->durable = seq; dbsf.end = off;
    if (dbs->acct) for (u64 s = 0; s < dbs->ck_begin >> dbs->fsh; s++) if (!(dbs_segt[s] & DBS_LIVE)) dbs_sst[s] = 1; /* dead: punched after the next checkpoint (again, if they were) */
    dbs_usage();
    /* a long replay is checkpointed now, before any worker serves: otherwise the first commit would write it under
     * the commit lock while every other writer waits (1M users: about 50,000 commits' worth, a 9 ms p99 for seconds) */
    if (writable && !at_seq && dbs->nsince >= 1000) { double t1 = now(); dbs_checkpoint(); root = dbs->root;
        if (!quiet) fprintf(stderr, "%s: checkpointed the replayed commits in %.2f s\n", path, now() - t1); }
    return root;
}
