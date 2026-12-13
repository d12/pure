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
 * fields (html is one), copied out flat. */
static int memo_np[MEMO_MAX], memo_pty[MEMO_MAX][6], memo_rty[MEMO_MAX];
static i64 (*memo_orig[MEMO_MAX])(i64, i64, i64, i64, i64, i64);
static u64 memo_hits, memo_misses, memo_evicted, memo_bytes, memo_budget = 64UL << 20;
typedef struct ME { struct ME *next; u64 h; int fn; u8 ref; i64 klen; i64 nf; size_t sz; u8 *key; i64 *val; } ME;
/* val: int -> [v]; bytes -> [len][data]; record -> [nfields][field words] then each bytes field's [len][data],
 * fields that are bytes holding the offset of their copy in val (in words) */
#define MEMO_NB (1 << 16)
static ME *memo_tab[MEMO_NB]; static u32 memo_hand;
static i64 memo_key(int i, const i64 *a, u8 **out) { /* ints: 8 bytes; bytes: 8-byte length then the bytes: self-delimiting */
    i64 n = 0; for (int k = 0; k < memo_np[i]; k++) n += 8 + (memo_pty[i][k] == T_BYTES ? *(i64 *)a[k] : 0);
    u8 *b = xmalloc(n ? n : 1), *p = b;
    for (int k = 0; k < memo_np[i]; k++) { if (memo_pty[i][k] == T_INT) { memcpy(p, &a[k], 8); p += 8; } else { i64 l = *(i64 *)a[k]; memcpy(p, (u8 *)a[k], 8 + l); p += 8 + l; } }
    *out = b; return n;
}
static void memo_evict(void) {
    for (u32 spins = 0; memo_bytes > memo_budget && spins < 4 * MEMO_NB; spins++, memo_hand = (memo_hand + 1) & (MEMO_NB - 1))
        for (ME **pp = &memo_tab[memo_hand]; *pp;) { ME *e = *pp; if (e->ref) { e->ref = 0; pp = &e->next; continue; }
            *pp = e->next; memo_bytes -= e->sz; memo_evicted++; free(e->key); free(e->val); free(e); }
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
static i64 memo_call(int i, i64 a0, i64 a1, i64 a2, i64 a3, i64 a4, i64 a5) {
    i64 a[6] = { a0, a1, a2, a3, a4, a5 }; u8 *k; i64 kn = memo_key(i, a, &k);
    H hh = hbytes(k, kn); u64 h = hh.a ^ (u64)i * 0x9E3779B97F4A7C15ULL; ME **b = &memo_tab[h & (MEMO_NB - 1)];
    for (ME *e = *b; e; e = e->next) if (e->h == h && e->fn == i && e->klen == kn && !memcmp(e->key, k, kn)) { free(k); e->ref = 1; memo_hits++; return memo_load(i, e->val); }
    memo_misses++; i64 r = memo_orig[i](a0, a1, a2, a3, a4, a5);
    size_t sz; i64 *v = memo_store(i, r, &sz); ME *e = xmalloc(sizeof *e);
    *e = (ME){ *b, h, i, 0, kn, 0, sz + kn + sizeof *e, k, v }; *b = e; memo_bytes += e->sz; memo_evict();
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
        memo_np[i] = d->np; for (int k = 0; k < d->np; k++) memo_pty[i][k] = d->pty[k]; memo_rty[i] = d->rty;
        memo_orig[i] = (i64(*)(i64, i64, i64, i64, i64, i64))d->code[0]; slots[0][d->sym] = (u64)memo_tramp[i]; }
}
/* pure serve --reload: an accepted edit may change F, so a cached result may no longer be F's.  Drop every
 * entry and point the slots at the trampolines again (a rebuild of NAME's code set its slot to the code). */
static void memo_reset(void) {
    for (int b = 0; b < MEMO_NB; b++) for (ME *e = memo_tab[b], *nx; e; e = nx) { nx = e->next; free(e->key); free(e->val); free(e); }
    memset(memo_tab, 0, sizeof memo_tab); memo_bytes = 0; memo_install();
}
