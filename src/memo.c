/* ------------------------------------------------------------ cached functions: (cached NAME F) (docs/caching.md)
 * NAME is F under another name: (def NAME (params of F) R (F params...)), so tests, traces, selection and proofs see
 * an ordinary call and nothing else.  F's parameters are int and bytes only (no db), so F is a pure function of
 * the bytes of its arguments: the cache key is those bytes, compared in full, and a hit returns exactly what the
 * call would.  Nothing is ever invalidated, because nothing can go stale: a caller that wants the fragment of a
 * row passes the row's fields, so a changed row is a different key.  Old keys age out under a memory budget.
 *
 * Only `pure serve` caches: after compiling it points NAME's production slot at a trampoline that looks the key
 * up and, on a miss, calls NAME's own code and copies the result out of the arena.  NAME is never inlined
 * (inlinable() checks memo_mark), so every production call goes through the slot.  Each worker has its own
 * cache (forked processes: no locks, no sharing); --cache-mb N bounds each (default 64), and a CLOCK sweep
 * evicts entries not hit since the hand last passed.  Results are int, bytes, or a record of int and bytes
 * fields (html is one), copied out flat.
 *
 * F may also take a db first: a view.  Its result is then a function of its other arguments and of the keys it
 * read, which production code logs as closed intervals (db_wlog, src/db.c) for the same reason a raced commit can
 * be rebased.  A miss stores those intervals with the commit the request's snapshot holds; a later call on a
 * newer snapshot is a hit if no commit since wrote a key inside them (their TXN records, the last 1024 of which
 * dbs->roff finds in the file), which is exactly the test dbs_rebase trusts: every read F makes returns the same
 * on both versions, so F returns the same.  A hit appends the stored intervals to the request's own log, so its
 * conflict check, rebase and remote commit see the reads a call would have made.  Only a call on the snapshot
 * itself is cached (a db the handler already changed has no commit number), and only inside `pure serve`. */
static int memo_np[MEMO_MAX], memo_pty[MEMO_MAX][6], memo_rty[MEMO_MAX], memo_db[MEMO_MAX];
static i64 (*memo_orig[MEMO_MAX])(i64, i64, i64, i64, i64, i64);
static u64 memo_hits, memo_misses, memo_evicted, memo_bytes, memo_budget = 64UL << 20, memo_stale, memo_moved;
/* the snapshot the running handler was given (src/host.c txn): a view is cached only when called on it.  ep counts
 * handler runs: an entry used in this run keeps its intervals, which the run's read log points into, until it ends.
 * lk: the run holds the commit lock (a serial rerun), so entries are checked against no commit after their own. */
static i64 memo_root; static u64 memo_seq, memo_ep; static int memo_lk;
static inline void memo_at(i64 root, u64 seq, int lk) { memo_root = root; memo_seq = seq; memo_lk = lk; memo_ep++; dbn_at(root); }
typedef struct ME { struct ME *next; u64 h; int fn; u8 ref; i64 klen; i64 nf; size_t sz; u8 *key; i64 *val; u64 seq, ep; int nr; i64 *iv; } ME; /* seq, nr, iv: a view's commit and read intervals (0: unbounded) */
/* val: int -> [v]; bytes -> [len][data]; record -> [nfields][field words] then each bytes field's [len][data],
 * fields that are bytes holding the offset of their copy in val (in words) */
#define MEMO_NB (1 << 16)
static ME *memo_tab[MEMO_NB]; static u32 memo_hand;
static i64 memo_key(int i, const i64 *a, u8 **out) { /* ints: 8 bytes; bytes: 8-byte length then the bytes: self-delimiting */
    i64 n = 0; for (int k = memo_db[i]; k < memo_np[i]; k++) n += 8 + (memo_pty[i][k] == T_BYTES ? *(i64 *)a[k] : 0);
    u8 *b = xmalloc(n ? n : 1), *p = b;
    for (int k = memo_db[i]; k < memo_np[i]; k++) { if (memo_pty[i][k] == T_INT) { memcpy(p, &a[k], 8); p += 8; } else { i64 l = *(i64 *)a[k]; memcpy(p, (u8 *)a[k], 8 + l); p += 8 + l; } }
    *out = b; return n;
}
/* what a malloc'd block of n bytes takes from the heap (a header word, 16-byte steps, 32 at least): counted, so that
 * --cache-mb bounds the memory the cache holds.  Counting only the bytes asked for let a full cache of small entries
 * (Pure Draw's room deltas: one per cursor) grow its heap past the budget by the headers of every entry. */
static size_t memo_blk(size_t n) { if (!n) return 0; n = (n + 8 + 15) & ~(size_t)15; return n < 32 ? 32 : n; }
static void memo_free(ME *e) { free(e->key); free(e->val); free(e->iv); free(e); }
static void memo_evict(void) {
    for (u32 spins = 0; memo_bytes > memo_budget && spins < 4 * MEMO_NB; spins++, memo_hand = (memo_hand + 1) & (MEMO_NB - 1))
        for (ME **pp = &memo_tab[memo_hand]; *pp;) { ME *e = *pp; if (e->ref || e->ep == memo_ep) { e->ref = 0; pp = &e->next; continue; }
            *pp = e->next; memo_bytes -= e->sz; memo_evicted++; memo_free(e); }
}
static i64 *memo_store(int i, i64 r, size_t *sz) {
    int t = memo_rty[i]; i64 *v;
    if (t == T_INT) { v = xmalloc(8); v[0] = r; *sz = 8; return v; }
    if (t == T_BYTES) { i64 l = *(i64 *)r; *sz = 8 + l; v = xmalloc(*sz); memcpy(v, (void *)r, *sz); return v; }
    Def *R = defs[telem[t]]; i64 *w = (i64 *)r, n = 1 + R->nf; size_t words = n;
    for (int f = 0; f < R->nf; f++) if (R->fty[f] == T_BYTES) words += 1 + (*(i64 *)w[1 + f] + 7) / 8;
    v = xcalloc(words, 8); v[0] = R->nf; size_t at = n;
    for (int f = 0; f < R->nf; f++) { if (R->fty[f] == T_INT) { v[1 + f] = w[1 + f]; continue; } i64 l = *(i64 *)w[1 + f]; memcpy(v + at, (void *)w[1 + f], 8 + l); v[1 + f] = at; at += 1 + (l + 7) / 8; }
    *sz = 8 * words; return v;
}
static i64 memo_load(int i, const i64 *v) { /* a fresh copy in the arena: the caller may keep it for the rest of the call */
    int t = memo_rty[i]; if (t == T_INT) return v[0];
    if (t == T_BYTES) { i64 *b = db_alloc(8 + v[0]); memcpy(b, v, 8 + v[0]); return (i64)b; }
    Def *R = defs[telem[t]]; i64 *w = db_alloc(8 * (1 + R->nf)); w[0] = R->nf;
    for (int f = 0; f < R->nf; f++) { if (R->fty[f] == T_INT) { w[1 + f] = v[1 + f]; continue; } const i64 *s = v + v[1 + f]; i64 *b = db_alloc(8 + s[0]); memcpy(b, s, 8 + s[0]); w[1 + f] = (i64)b; }
    return (i64)w;
}
/* does a key fall inside one of a view's read intervals */
static int memo_meets(const ME *e, i64 k) {
    return db_iv_meets(e->iv, e->nr, k);
}
/* is a view's result still its result on the running snapshot: no commit in (e->seq, memo_seq] wrote inside its
 * intervals.  The TXN records are read under the commit lock (as dbs_rebase does), and only within the last 1024
 * commits of this file; anything else is a miss.  A pass moves the entry to memo_seq, so each commit is read once. */
static int memo_valid(ME *e) {
    if (e->seq == memo_seq) return 1;
    if (e->seq > memo_seq || memo_seq - e->seq > 1024 || !dbs_file) return 0;
    int ok = 1; if (!memo_lk) dbs_lock(); /* memo_lk: a rerun holds it already */
    for (u64 j = e->seq + 1; j <= memo_seq && ok; j++) { DbRec *r = (DbRec *)(dbsf.map + dbs->roff[j & 1023]); if (r->seq != j || r->kind != REC_TXN) { ok = 0; break; }
        const u8 *p = (const u8 *)(r + 1), *q = p + r->len - r->pad;
        while (p < q) { if (memo_meets(e, (i64)p)) { ok = 0; break; } p += (8 + *(i64 *)p + 7) & ~7UL; i64 vl = *(i64 *)p; p += vl < 0 ? 8 : (8 + vl + 7) & ~7UL; } }
    if (!memo_lk) dbs_unlock(); if (ok) { e->seq = memo_seq; memo_moved++; } return ok;
}
/* the intervals a view's miss added to the read log, as the entry's own copies (key blocks kept 8-aligned in one buffer
 * after the 2*nr bounds); -1 if there are too many to be worth keeping */
#define MEMO_IVMAX (1 << 15)
static i64 memo_ivs(ME *e, int from) {
    int nr = db_wlog_n - from; if (nr > MEMO_IVMAX) return -1; nr = db_iv_join(db_wlog + 2 * from, nr); db_wlog_n = from + nr; dbn_ep++; /* the kept positions name log entries by number */ size_t sz = 16 * (size_t)nr;
    for (int j = 2 * from; j < 2 * db_wlog_n; j++) { i64 k = db_wlog[j]; if (k && !(j & 1 && k == db_wlog[j - 1])) sz += (8 + *(i64 *)k + 7) & ~7UL; }
    i64 *iv = xmalloc(sz ? sz : 8); u8 *at = (u8 *)(iv + 2 * nr);
    for (int j = 2 * from, o = 0; j < 2 * db_wlog_n; j++, o++) { i64 k = db_wlog[j];
        if (!k) iv[o] = 0; else if (j & 1 && k == db_wlog[j - 1]) iv[o] = iv[o - 1];
        else { size_t l = 8 + *(i64 *)k; memcpy(at, (void *)k, l); iv[o] = (i64)at; at += (l + 7) & ~7UL; } }
    e->iv = iv; e->nr = nr; return (i64)sz;
}
static i64 memo_call(int i, i64 a0, i64 a1, i64 a2, i64 a3, i64 a4, i64 a5) {
    int v = memo_db[i]; /* a view: cached only on the handler's snapshot, with room left in the read log */
    if (v && (!memo_root || a0 != memo_root || db_wlog_full)) return memo_orig[i](a0, a1, a2, a3, a4, a5);
    i64 a[6] = { a0, a1, a2, a3, a4, a5 }; u8 *k; i64 kn = memo_key(i, a, &k);
    H hh = hbytes(k, kn); u64 h = hh.a ^ (u64)i * 0x9E3779B97F4A7C15ULL; ME **b = &memo_tab[h & (MEMO_NB - 1)];
    for (ME **pp = b; *pp; pp = &(*pp)->next) { ME *e = *pp; if (e->h != h || e->fn != i || e->klen != kn || memcmp(e->key, k, kn)) continue;
        if (v && !memo_valid(e)) { *pp = e->next; memo_bytes -= e->sz; memo_stale++; memo_free(e); break; } /* a commit since wrote what it read: computed afresh below */
        free(k); e->ref = 1; e->ep = memo_ep; memo_hits++;
        for (int j = 0; j < e->nr; j++) db_wl(e->iv[2 * j], e->iv[2 * j + 1]); /* the reads the call would have made, for this request's commit */
        return memo_load(i, e->val); }
    memo_misses++; int from = db_wlog_n; dbn_ep++; /* what it reads is logged from here on, also what was read before */ i64 r = memo_orig[i](a0, a1, a2, a3, a4, a5);
    ME *e = xcalloc(1, sizeof *e); i64 ivn = 0;
    if (v && (db_wlog_full || (ivn = memo_ivs(e, from)) < 0)) { free(e); free(k); return r; } /* reads not all logged: not kept */
    size_t sz; i64 *val = memo_store(i, r, &sz);
    e->next = *b; e->h = h; e->fn = i; e->klen = kn; e->sz = memo_blk(sz) + memo_blk(kn) + memo_blk(sizeof *e) + memo_blk(ivn); e->key = k; e->val = val; e->seq = memo_seq; e->ep = memo_ep;
    *b = e; memo_bytes += e->sz; memo_evict();
    return r;
}
#define MT(n) static i64 memo_t##n(i64 a, i64 b, i64 c, i64 d, i64 e, i64 f) { return memo_call(n, a, b, c, d, e, f); }
#define MT8(n) MT(n##0) MT(n##1) MT(n##2) MT(n##3) MT(n##4) MT(n##5) MT(n##6) MT(n##7)
MT8() MT8(1) MT8(2) MT8(3) MT8(4) MT8(5) MT8(6) MT8(7)
#undef MT
#define MT(n) memo_t##n,
static i64 (*memo_tramp[MEMO_MAX])(i64, i64, i64, i64, i64, i64) = { MT8() MT8(1) MT8(2) MT8(3) MT8(4) MT8(5) MT8(6) MT8(7) };
#undef MT
#undef MT8
/* after compile_all, in pure serve only */
static void memo_install(void) {
    if (!memo_budget) return;
    for (int i = 0; i < memo_n; i++) { Def *d = defs[memo_sym[i]]; if (!d || !d->code[0]) continue;
        memo_np[i] = d->np; for (int k = 0; k < d->np; k++) memo_pty[i][k] = d->pty[k]; memo_rty[i] = d->rty; memo_db[i] = d->np && d->pty[0] == T_DB;
        memo_orig[i] = (i64(*)(i64, i64, i64, i64, i64, i64))d->code[0]; slots[0][d->sym] = (u64)memo_tramp[i]; }
}
/* pure serve --reload: an accepted edit may change F, so a cached result may no longer be F's.  Drop every
 * entry and point the slots at the trampolines again (a rebuild of NAME's code set its slot to the code). */
static void memo_reset(void) {
    for (int b = 0; b < MEMO_NB; b++) for (ME *e = memo_tab[b], *nx; e; e = nx) { nx = e->next; memo_free(e); }
    memset(memo_tab, 0, sizeof memo_tab); memo_bytes = 0; memo_install();
}
