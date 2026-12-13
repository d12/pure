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
 * Old versions are released when no worker pins an epoch at or below them. */
#include <pthread.h>
#include <sys/file.h>
#define DBS_MAGIC 0x3230424445525550ULL /* "PUREDB02" */
#define DBS_RECM 0x3143455245525550ULL  /* "PUREREC1" */
#define DBS_SUPM 0x3150555345525550ULL  /* "PURESUP1" */
#define DBS_HDR 4096
#define DBS_MAXW 256
#define DBS_NPEND (1 << 16)
enum { REC_TXN = 1, REC_CKPT = 2 };
typedef struct { H hash; u64 magic; u32 kind, pad; u64 len, seq, time, aux; H prev; } DbRec; /* 80 bytes: hash covers bytes 16.. and the payload */
typedef struct { H hash; u64 magic, seq, ckpt, n, pad[2]; } DbSuper; /* 64 bytes, at 1024 + 64 * (n % 2) */
typedef struct {
    pthread_mutex_t lock, synclock;      /* commit lock: heap, reference counts, the file's tail; sync lock: one fdatasync at a time */
    u64 pubv, epoch, seq; i64 root;      /* the published version, under the seqlock pubv */
    u64 written, durable;                /* highest sequence number appended, and covered by an fdatasync */
    u64 pins[DBS_MAXW];                  /* the epoch each worker reads, or ~0 */
    u64 end, ckpt_off, since, nsuper; H prev;
    u64 ph, pt; struct { u64 epoch; i64 root; } pend[DBS_NPEND]; /* superseded heap roots waiting for readers */
    HeapState heap;
    u64 commits, reruns, nsync, ckpts; double tsync;
} DbShared;
static DbShared *dbs; static DbFile dbsf; static int dbs_w, dbs_file; static Buf dbs_tx;
static u64 dbs_ckpt_bytes = 64UL << 20, dbs_ckpt_heap = 1UL << 30;
static u64 dbs_now(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return (u64)t.tv_sec * 1000000000ULL + t.tv_nsec; }
static void dbs_pwrite(const void *p, size_t n, u64 off) { const u8 *q = p; while (n) { ssize_t w = pwrite(dbsf.fd, q, n, off); if (w <= 0) die("database write failed"); q += w; n -= w; off += w; } }
static void dbs_fsync(void) { double t0 = now(); if (fdatasync(dbsf.fd)) die("database fdatasync failed"); dbs->tsync += now() - t0; dbs->nsync++; }
/* finish the record that starts at the beginning of b (header space reserved) and append it */
static u64 dbs_append(Buf *b, int kind, u64 seq, u64 aux) {
    while (b->n & 7) bput(b, "", 1);
    DbRec *r = (DbRec *)b->p; r->magic = DBS_RECM; r->kind = kind; r->pad = 0; r->len = b->n - sizeof *r; r->seq = seq; r->time = dbs_now(); r->aux = aux; r->prev = dbs->prev;
    r->hash = hbytes((u8 *)r + 16, b->n - 16); u64 at = dbs->end; dbs_pwrite(b->p, b->n, at);
    dbs->end += b->n; dbs->prev = r->hash; return at;
}
/* the record at off if it is complete, intact and follows prev */
static DbRec *dbs_rec(u64 off, u64 size, const H *prev) {
    if (off + sizeof(DbRec) > size) return NULL; DbRec *r = (DbRec *)(dbsf.map + off);
    if (r->magic != DBS_RECM || (r->kind != REC_TXN && r->kind != REC_CKPT) || r->len > size - off - sizeof *r || (r->len & 7)) return NULL;
    if (prev && !heq(r->prev, *prev)) return NULL;
    return heq(hbytes((u8 *)r + 16, sizeof *r - 16 + r->len), r->hash) ? r : NULL;
}

/* ---- versions: publish under the seqlock; pin with a full fence so a writer either sees the pin or the
 * reader sees the newer version and retries (the store-fence-load pattern on both sides) */
static void dbs_reclaim(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST); u64 m = ~0ULL;
    for (int w = 0; w < DBS_MAXW; w++) { u64 p = __atomic_load_n(&dbs->pins[w], __ATOMIC_RELAXED); if (p < m) m = p; }
    while (dbs->ph < dbs->pt && dbs->pend[dbs->ph % DBS_NPEND].epoch < m) { db_release(dbs->pend[dbs->ph % DBS_NPEND].root); dbs->ph++; }
}
static void dbs_publish(i64 root, u64 seq) {
    i64 old = dbs->root; u64 e = dbs->epoch, v = dbs->pubv;
    __atomic_store_n(&dbs->pubv, v + 1, __ATOMIC_RELAXED); __atomic_thread_fence(__ATOMIC_RELEASE);
    dbs->root = root; dbs->seq = seq; dbs->epoch = e + 1;
    __atomic_store_n(&dbs->pubv, v + 2, __ATOMIC_RELEASE);
    if (db_ours((void *)old)) { while (dbs->pt - dbs->ph >= DBS_NPEND) { dbs_reclaim(); if (dbs->pt - dbs->ph >= DBS_NPEND) sched_yield(); }
        dbs->pend[dbs->pt % DBS_NPEND].epoch = e; dbs->pend[dbs->pt % DBS_NPEND].root = old; dbs->pt++; }
    dbs_reclaim();
}
static i64 dbs_snap(u64 *seq) {
    for (;;) { u64 v = __atomic_load_n(&dbs->pubv, __ATOMIC_ACQUIRE); if (v & 1) continue;
        u64 e = dbs->epoch; __atomic_store_n(&dbs->pins[dbs_w], e, __ATOMIC_SEQ_CST); __atomic_thread_fence(__ATOMIC_SEQ_CST);
        i64 r = dbs->root; u64 s = dbs->seq; __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&dbs->pubv, __ATOMIC_RELAXED) == v) { *seq = s; return r; } }
}
static void dbs_unpin(void) { __atomic_store_n(&dbs->pins[dbs_w], ~0ULL, __ATOMIC_RELEASE); }
static void dbs_lock(void) { pthread_mutex_lock(&dbs->lock); }
static void dbs_unlock(void) { pthread_mutex_unlock(&dbs->lock); }

/* ---- checkpoint: write the current tree (only the nodes not in the file yet), fsync, point a superblock
 * at it, and publish the mapped root in place of the heap root, whose nodes are freed once no reader holds them */
static void dbs_checkpoint(void) {
    i64 r = dbs->root; Buf *b = &dbsf.w; b->n = 0; DbRec z = { 0 }; bput(b, &z, sizeof z); dbsf.end = dbs->end;
    u64 ro = r ? dbf_node(&dbsf, (DN *)r) : 0; u64 at = dbs_append(b, REC_CKPT, dbs->seq, ro);
    dbs_fsync();
    DbSuper s = { { 0, 0 }, DBS_SUPM, dbs->seq, at, dbs->nsuper + 1, { 0, 0 } }; s.hash = hbytes((u8 *)&s + 16, sizeof s - 16);
    dbs_pwrite(&s, sizeof s, 1024 + 64 * (s.n % 2)); dbs_fsync(); dbs->nsuper = s.n;
    dbs->ckpt_off = at; dbs->since = 0; dbs->ckpts++; __atomic_store_n(&dbs->written, dbs->seq, __ATOMIC_RELEASE); __atomic_store_n(&dbs->durable, dbs->seq, __ATOMIC_RELEASE);
    dbs_publish(ro ? (i64)(dbsf.map + ro) : 0, dbs->seq);
}
/* ---- commit, under the lock: start is the version the result was computed from (its seq is the current
 * one), nd the result.  Appends the write set and publishes; returns the new seq, or 0 if nothing changed. */
static u64 dbs_commit(i64 start, i64 nd) {
    if (nd == start) return 0; u64 seq = dbs->seq + 1;
    if (dbs_file) {
        int n = db_diff(start, nd); if (!n) return 0;
        Buf *b = &dbs_tx; b->n = 0; DbRec z = { 0 }; bput(b, &z, sizeof z);
        for (int i = 0; i < n; i++) { i64 k = db_dk[i], v = db_find(nd, k), kl = *(i64 *)k; bput(b, (void *)k, 8 + kl); while (b->n & 7) bput(b, "", 1);
            if (v) { bput(b, (void *)v, 8 + *(i64 *)v); while (b->n & 7) bput(b, "", 1); } else { i64 t = -1; bput(b, &t, 8); } }
        u64 at = dbs_append(b, REC_TXN, seq, n); (void)at; dbs->since += b->n;
    }
    dbs_publish(db_keep(nd), seq); dbs->commits++;
    __atomic_store_n(&dbs->written, seq, __ATOMIC_RELEASE);
    if (dbs_file && (dbs->since > dbs_ckpt_bytes || hs->used > dbs_ckpt_heap)) dbs_checkpoint();
    return seq;
}
/* wait until every commit up to need is on disk: whoever takes the sync lock first syncs for everyone
 * whose record was already appended (group commit) */
static void dbs_sync(u64 need) {
    if (!dbs_file || __atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE) >= need) return;
    pthread_mutex_lock(&dbs->synclock);
    if (__atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE) < need) { u64 t = __atomic_load_n(&dbs->written, __ATOMIC_ACQUIRE); dbs_fsync(); __atomic_store_n(&dbs->durable, t, __ATOMIC_RELEASE); }
    pthread_mutex_unlock(&dbs->synclock);
}

/* ---- open: dir NULL is a database in memory only.  shared: map the heap and control block for forked
 * workers.  at_seq (0 = all) stops replay at that commit, read-only, for backups and point-in-time reads. */
static void dbs_replay(DbRec *r, i64 *root, u64 *nops) {
    const u8 *p = (const u8 *)(r + 1), *e = p + r->len; i64 x = *root;
    while (p < e) { i64 k = (i64)p, kl = *(i64 *)p; p += (8 + kl + 7) & ~7UL; i64 vl = *(i64 *)p;
        if (vl < 0) { x = db_del(x, k); p += 8; } else { x = db_put(x, k, (i64)p); p += (8 + vl + 7) & ~7UL; }
        if (++*nops % 4096 == 0) { i64 kept = db_keep(x); db_release(*root); arena_reset(); *root = x = kept; } }
    i64 kept = db_keep(x); db_release(*root); arena_reset(); *root = kept;
}
static i64 dbstore_open(const char *dir, int shared, int writable, u64 at_seq, int quiet) {
    if (shared) { dbs = mmap(NULL, sizeof *dbs, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0); if (dbs == MAP_FAILED) die("mmap db control");
        if (heap_base) die("database heap mapped before the store"); hs = &dbs->heap; heap_map(1); }
    else { dbs = xcalloc(1, sizeof *dbs); if (!heap_base) heap_map(0); }
    pthread_mutexattr_t a; pthread_mutexattr_init(&a); if (shared && pthread_mutexattr_setpshared(&a, PTHREAD_PROCESS_SHARED)) die("process-shared mutexes unsupported");
    pthread_mutex_init(&dbs->lock, &a); pthread_mutex_init(&dbs->synclock, &a); pthread_mutexattr_destroy(&a);
    for (int w = 0; w < DBS_MAXW; w++) dbs->pins[w] = ~0ULL;
    const char *e; if ((e = getenv("PURE_DB_CKPT_MB"))) dbs_ckpt_bytes = (u64)(atof(e) * (1 << 20)); if ((e = getenv("PURE_DB_HEAP_MB"))) dbs_ckpt_heap = (u64)(atof(e) * (1 << 20));
    if (!dir) return 0;
    dbs_file = 1; memset(&dbsf, 0, sizeof dbsf);
    if (writable) mkdir(dir, 0755);
    char path[4096]; snprintf(path, sizeof path, "%s/data", dir);
    dbsf.fd = open(path, writable ? O_RDWR | O_CREAT : O_RDONLY, 0644); if (dbsf.fd < 0) die("cannot open database %s", path);
    if (writable && flock(dbsf.fd, LOCK_EX | LOCK_NB)) die("database %s is in use by another process", path);
    struct stat st; fstat(dbsf.fd, &st); u64 size = st.st_size;
    if (!size && writable) { u8 h[DBS_HDR] = { 0 }; ((u64 *)h)[0] = DBS_MAGIC; ((u64 *)h)[1] = 1; dbs_pwrite(h, DBS_HDR, 0); if (fdatasync(dbsf.fd)) die("cannot write %s", path);
        int dfd = open(dir, O_RDONLY); if (dfd >= 0) { fsync(dfd); close(dfd); } size = DBS_HDR; }
    if (size < DBS_HDR) die("%s: not a database", path);
    for (u64 n = 1UL << 40; n >= 1UL << 30; n >>= 1) { dbsf.map = mmap(NULL, n, PROT_READ, MAP_SHARED, dbsf.fd, 0); if (dbsf.map != MAP_FAILED) { dbsf.mapn = n; break; } }
    if (dbsf.map == MAP_FAILED || !dbsf.mapn) die("cannot map %s", path);
    if (*(u64 *)dbsf.map != DBS_MAGIC) die("%s: not a database (magic)", path);
    if (ndbmaps == 64) die("too many database files"); dbmaps[ndbmaps].base = dbsf.map; dbmaps[ndbmaps].n = dbsf.mapn; dbmaps[ndbmaps].dev = st.st_dev; dbmaps[ndbmaps++].ino = st.st_ino;
    /* the newest superblock whose checkpoint record checks */
    DbSuper *sb[2] = { (DbSuper *)(dbsf.map + 1024), (DbSuper *)(dbsf.map + 1088) }; DbRec *ck = NULL; u64 off = DBS_HDR, seq = 0; H prev = { 0, 0 }; i64 root = 0;
    int ok[2]; for (int i = 0; i < 2; i++) ok[i] = sb[i]->magic == DBS_SUPM && heq(hbytes((u8 *)sb[i] + 16, sizeof(DbSuper) - 16), sb[i]->hash);
    int order[2] = { 0, 1 }; if (ok[1] && (!ok[0] || sb[1]->n > sb[0]->n)) { order[0] = 1; order[1] = 0; }
    for (int j = 0; j < 2 && !ck; j++) { DbSuper *s = sb[order[j]];
        if (ok[order[j]] && (!at_seq || s->seq <= at_seq) && (ck = dbs_rec(s->ckpt, size, NULL)) && ck->kind == REC_CKPT && ck->seq == s->seq) { dbs->nsuper = s->n; off = s->ckpt; } else ck = NULL; }
    u64 nops = 0, nrec = 0;
    if (ck) { root = ck->aux ? (i64)(dbsf.map + ck->aux) : 0; seq = ck->seq; prev = ck->hash; dbs->ckpt_off = off; off += sizeof *ck + ck->len; }
    arena_reset();
    for (DbRec *r; (r = dbs_rec(off, size, &prev)); off += sizeof *r + r->len) {
        if (at_seq && r->seq > at_seq) break;
        if (r->kind == REC_TXN) { if (r->seq != seq + 1) break; dbs_replay(r, &root, &nops); seq = r->seq; nrec++; dbs->since += sizeof *r + r->len; }
        else { db_release(root); root = r->aux ? (i64)(dbsf.map + r->aux) : 0; seq = r->seq; dbs->ckpt_off = off; dbs->since = 0; }
        prev = r->hash; }
    if (off < size && !at_seq) { if (!quiet) fprintf(stderr, "%s: dropped %llu bytes of an incomplete commit after commit %llu\n", path, (unsigned long long)(size - off), (unsigned long long)seq);
        if (writable) { if (ftruncate(dbsf.fd, off) || fdatasync(dbsf.fd)) die("cannot truncate %s", path); } }
    if (!quiet && writable) fprintf(stderr, "%s: commit %llu, %lld keys; replayed %llu commits (%llu writes) after the checkpoint\n", path, (unsigned long long)seq, (long long)db_count(root), (unsigned long long)nrec, (unsigned long long)nops);
    dbs->end = off; dbs->prev = prev; dbs->root = root; dbs->seq = dbs->written = dbs->durable = seq; dbsf.end = off;
    return root;
}
