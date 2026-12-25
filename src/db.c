/* ------------------------------------------------------------ the database: a persistent value
 * A database is an immutable ordered map from bytes to bytes (docs/db.md).  `db-put` returns a new
 * map and leaves its argument intact, sharing every node off the changed path, so a transaction is
 * just a function Db -> Db and a test that builds its own database is still a pure function of the
 * code it executed: exact selection needs nothing new.
 *
 * The tree is a B+tree whose internal entries are (minimum key of child, child), with a subtree key
 * count per node.  Nodes are variable-sized: [rc][leaf][n][count] then n (key, value|child) pairs.
 * A transaction allocates new nodes in the per-call arena like any other block, so reads and writes
 * never touch malloc; db_keep() then copies the nodes and byte blocks a committed root reaches out
 * of the arena into refcounted heap memory (old nodes it reaches just gain a reference), and
 * db_release() drops a root that no snapshot needs any more.  The value `0` is the empty database.
 *
 * The primitives are ordinary definitions to the rest of the compiler: a fixed signature, no body,
 * and C code in both slot tables.  Callers reach them through `call [slot]` like any callee, so code
 * generation is unchanged, and the generated code already keeps the C calling convention (16-byte
 * aligned stack, callee-saved registers preserved).  The traced slot holds a wrapper that marks the
 * primitive as executed and appends what it read to the read log (the test's read set). */
#ifndef DB_B /* the verification harnesses (verify/) shrink it so a small tree already splits and merges */
#define DB_B 32 /* most entries per node; non-root nodes keep at least DB_B / 2 */
#endif
/* [rc][leaf][n][size][cp][count], n (slice, key offset, value|child) triples, then the keys: each a
 * block [len][data] after a zero word.  Every key of a node shares its first cp bytes (the common
 * prefix of the first and last key), and the slice is the next 8 bytes, big-endian, zero-padded: slices
 * that differ order their keys, so a search compares words in one array and reads a key only on a tie. */
typedef struct DN { u32 rc; u8 leaf, pad; u16 n; u32 size; u16 cp, pad2; i64 cnt; i64 e[]; } DN;
#define DS(x, i) ((u64)(x)->e[3 * (i)])
#define DK(x, i) ((i64)(x) + (x)->e[3 * (i) + 1])
/* children and values are self-relative (target minus the slot's address), so a tree means the same
 * wherever it is mapped: an on-disk node log is searched in place (src/dbfile.c) */
#define DVP(x, i) (&(x)->e[3 * (i) + 2])
#define DV(x, i) ((i64)DVP(x, i) + *DVP(x, i))
static void dv_set(DN *x, int i, i64 p) { *DVP(x, i) = p - (i64)DVP(x, i); }
static u64 db_nodes_kept, db_nodes_freed;
static int db_young(const void *p) { return (const u8 *)p >= arena_base && (const u8 *)p < arena_base + arena_size; }
static void *db_alloc(size_t n) { u64 *c = arena_ctl; u64 p = c[0]; c[0] += (n + 7) & ~7UL; if (c[0] > c[1]) __builtin_trap(); return (void *)p; } /* a resource trap: serve aborts the request */
/* The committed heap: its own reserved region, so a block's owner is decided by its address.  Exact
 * 16-byte size classes up to 4 KB, powers of two above, a free list per class; a block is [class][user].
 * The allocator's state is one struct that `pure serve` moves into shared memory before forking workers
 * (src/dbstore.c), so every worker sees one heap at one address; it is only touched under the commit lock. */
typedef struct { u8 *top; u64 used; void *free[320]; } HeapState;
static HeapState heap_local, *hs = &heap_local;
static u8 *heap_base; static size_t heap_size = 1UL << 36;
static int db_ours(const void *p) { return (const u8 *)p >= heap_base && (const u8 *)p < heap_base + heap_size; }
static void heap_map(int shared) {
    for (; heap_size >= 1UL << 26; heap_size >>= 1) { heap_base = mmap(NULL, heap_size, PROT_READ | PROT_WRITE, (shared ? MAP_SHARED : MAP_PRIVATE) | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); if (heap_base != MAP_FAILED) break; }
    if (heap_base == MAP_FAILED) die("mmap db heap"); hs->top = heap_base; os_hugepages(heap_base, heap_size); /* fewer TLB misses on a random walk */
}
static size_t heap_class_size(int c) { return c <= 256 ? 16UL * c : 8192UL << (c - 257); }
static void *heap_alloc(size_t n) {
    if (!heap_base) heap_map(0);
    n += 8; int c; size_t sz;
    if (n <= 4096) { sz = (n + 15) & ~15UL; c = sz / 16; } else { c = 257; for (sz = 8192; sz < n; sz <<= 1) c++; }
    u64 *b = hs->free[c]; if (b) hs->free[c] = *(void **)(b + 1);
    else { if (hs->top + sz > heap_base + heap_size) on_trap(0); b = (u64 *)hs->top; hs->top += sz; }
    hs->used += sz; b[0] = c; return b + 1; /* b[0] >> 16 is the block's offset in the database file once written there (src/dbfile.c) */
}
static void heap_release(void *p) { u64 *b = (u64 *)p - 1; int c = b[0] & 0xffff; hs->used -= heap_class_size(c); *(void **)(b + 1) = hs->free[c]; hs->free[c] = b; }
static int kcmp(i64 a, i64 b) {
    i64 la = *(i64 *)a, lb = *(i64 *)b; int c = memcmp((u8 *)a + 8, (u8 *)b + 8, la < lb ? la : lb);
    return c ? c : (la > lb) - (la < lb);
}
/* db_epoch: a loop that owns its db accumulator (src/ast.c own_loop) starts a new epoch ("copy db" on entry), and
 * its in-place puts and deletes (db_inpl) tag the arena nodes they allocate with it.  A tagged node was made by this
 * loop's own updates since entry, so the accumulator's current root is its only owner and it may change in place;
 * any other node (the start value's, an earlier loop's, a kept or file node) is copied as usual.  Ordinary db-put
 * and db-del never change a node in place, so a loop's result stays a persistent value once the loop ends. */
static u32 db_epoch = 1; static int db_inpl, db_spent; /* db_spent: the epochs wrapped, so a tag may be stale: no more in-place updates in this process */
#define DN_TAG (db_inpl ? db_epoch : 0)
/* a node from entries whose keys may live anywhere; the keys are copied in */
/* d is a block's data: its length word sits before it, so the 8 bytes ending at d + l are always readable; a key's
 * tail shorter than 8 bytes is read that way and shifted up, zero-filled, with no byte loop */
static u64 slice(const u8 *d, i64 l, i64 cp) { u64 v; if (cp + 8 <= l) { memcpy(&v, d + cp, 8); return __builtin_bswap64(v); } if (cp >= l) return 0;
    memcpy(&v, d + l - 8, 8); return __builtin_bswap64(v) << (8 * (8 - (l - cp))); }
static DN *dn_new(int leaf, int n, const i64 *e, i64 cnt) { /* cnt < 0: sum the children (they may be cold) */
    size_t ka = 0; for (int i = 0; i < n; i++) ka += 16 + ((*(i64 *)e[2 * i] + 7) & ~7);
    /* a leaf made by an in-place update gets room to grow in place (dn_room): entries for DB_B, keys for as many */
    int room = db_inpl && leaf && n && n < DB_B; size_t h = sizeof(DN) + 24 * (room ? DB_B : n), sz = h + ka, cap = room ? sz + ka / n * (DB_B - n) : sz;
    if (cap > 65535 * 8) { room = 0; h = sizeof(DN) + 24 * n; cap = sz = h + ka; }
    DN *x = db_alloc(cap); x->rc = DN_TAG; x->leaf = leaf; x->pad = 0; x->n = n; x->size = sz; x->pad2 = room ? cap / 8 : 0;
    if (room) memset(x->e + 3 * n, 0, 24 * (DB_B - n)); /* the gap is copied with the node (dn_copy, files): never arena garbage */
    i64 f = n ? e[0] : 0, g = n ? e[2 * n - 2] : 0, lf = n ? *(i64 *)f : 0, lg = n ? *(i64 *)g : 0, cp = 0;
    while (cp < lf && cp < lg && cp < 65535 && ((u8 *)f)[8 + cp] == ((u8 *)g)[8 + cp]) cp++;
    x->cp = cp; size_t off = h;
    for (int i = 0; i < n; i++) { i64 k = e[2 * i], l = *(i64 *)k; *(i64 *)((u8 *)x + off) = 0; memcpy((u8 *)x + off + 8, (void *)k, 8 + l);
        x->e[3 * i] = slice((u8 *)k + 8, l, cp); x->e[3 * i + 1] = off + 8; dv_set(x, i, e[2 * i + 1]); off += 16 + ((l + 7) & ~7); }
    if (leaf) x->cnt = n; else if (cnt >= 0) x->cnt = cnt; else { x->cnt = 0; for (int i = 0; i < n; i++) x->cnt += ((DN *)DV(x, i))->cnt; }
    return x;
}
/* ---- compact leaves (pad = 2): the leaves of the production file (src/dbstore.c).  After the header, n offsets
 * (u16, or u32 when pad2 = 1) of the entries from the node's start, then the keys' common prefix (cp bytes), then
 * each entry as [suffix length][suffix][value length][value], lengths as LEB128 varints.  No slices, key words,
 * padding or separate value blocks: at 1M users of bench/db a key and its value take about 27 bytes instead of
 * 77.  A key or value read from one is copied out as a block (dk/dv into the arena, or a caller's scratch); a
 * compact leaf is never changed in place: ins and del rebuild it as an ordinary node from those copies. */
static inline u64 cl_uv(const u8 **p) { u64 v = 0; int s = 0; u8 b; do { b = *(*p)++; v |= (u64)(b & 127) << s; s += 7; } while (b & 128 && s < 64); return v; }
static inline const u8 *cl_pre(DN *x) { return (const u8 *)x->e + ((size_t)x->n << (x->pad2 ? 2 : 1)); }
static inline const u8 *cl_ent(DN *x, int i) { return (const u8 *)x + (x->pad2 ? ((u32 *)x->e)[i] : ((u16 *)x->e)[i]); }
/* entry i: its key suffix and its value */
static inline void cl_get(DN *x, int i, const u8 **sp, u64 *sl, const u8 **vp, u64 *vl) {
    const u8 *p = cl_ent(x, i); *sl = cl_uv(&p); *sp = p; p += *sl; *vl = cl_uv(&p); *vp = p; }
static inline void cl_suf(DN *x, int i, const u8 **sp, u64 *sl) { const u8 *p = cl_ent(x, i); *sl = cl_uv(&p); *sp = p; }
/* a block [len][data] with its last word zero-padded, at q (room for 16 + len bytes) */
static i64 cl_block(i64 *q, const u8 *a, u64 al, const u8 *b, u64 bl) { u64 n = al + bl; q[0] = n; q[1 + (n >> 3)] = 0; if (n & 7) q[(n + 7) >> 3] = 0; memcpy(q + 1, a, al); if (bl) memcpy((u8 *)(q + 1) + al, b, bl); return (i64)q; }
static const i64 db_empty_block[2] = { 0, 0 };
static i64 cl_key(DN *x, int i, i64 *q) { const u8 *sp; u64 sl; cl_suf(x, i, &sp, &sl); return cl_block(q, cl_pre(x), x->cp, sp, sl); }
static u64 cl_klen(DN *x, int i) { const u8 *sp; u64 sl; cl_suf(x, i, &sp, &sl); return x->cp + sl; }
static u64 cl_vlen(DN *x, int i) { const u8 *sp, *vp; u64 sl, vl; cl_get(x, i, &sp, &sl, &vp, &vl); return vl; }
/* key and value of a leaf entry as blocks: in place for an ordinary node, else copied into the arena */
static i64 dk(DN *x, int i) { if (x->pad != 2) return DK(x, i); return cl_key(x, i, db_alloc(16 + cl_klen(x, i))); }
static i64 dv(DN *x, int i) { if (x->pad != 2) return DV(x, i); const u8 *sp, *vp; u64 sl, vl; cl_get(x, i, &sp, &sl, &vp, &vl);
    return vl ? cl_block(db_alloc(16 + vl), vp, vl, 0, 0) : (i64)db_empty_block; }
/* the same into a caller's scratch (valid until its next use), for walks over a whole file that keep nothing */
static i64 dks(DN *x, int i, Buf *b) { if (x->pad != 2) return DK(x, i); u64 n = cl_klen(x, i); b->n = 0; bgrow(b, 16 + n); return cl_key(x, i, (i64 *)b->p); }
static i64 dvs(DN *x, int i, Buf *b) { if (x->pad != 2) return DV(x, i); const u8 *sp, *vp; u64 sl, vl; cl_get(x, i, &sp, &sl, &vp, &vl);
    if (!vl) return (i64)db_empty_block; b->n = 0; bgrow(b, 16 + vl); return cl_block((i64 *)b->p, vp, vl, 0, 0); }
static size_t cl_uvlen(u64 v) { size_t n = 1; while (v >= 128) { v >>= 7; n++; } return n; }
static void cl_putuv(Buf *b, u64 v) { while (v >= 128) { u8 c = (v & 127) | 128; bput(b, &c, 1); v >>= 7; } u8 c = v; bput(b, &c, 1); }
/* a compact leaf of n entries (key and value blocks; a value of 0 is empty) appended to b; returns its offset in b */
static size_t cl_build(Buf *b, int n, const i64 *k, const i64 *v) {
    i64 f = k[0], g = k[n - 1], lf = *(i64 *)f, lg = *(i64 *)g, cp = 0;
    while (cp < lf && cp < lg && cp < 65535 && ((u8 *)f)[8 + cp] == ((u8 *)g)[8 + cp]) cp++;
    size_t body = cp; for (int i = 0; i < n; i++) { u64 sl = *(i64 *)k[i] - cp, vl = v[i] ? *(i64 *)v[i] : 0; body += cl_uvlen(sl) + sl + cl_uvlen(vl) + vl; }
    int wide = sizeof(DN) + 2 * (size_t)n + body > 65535; size_t at = b->n, hd = sizeof(DN) + ((size_t)n << (wide ? 2 : 1));
    DN h = { 0, 1, 2, (u16)n, (u32)(hd + body), (u16)cp, (u16)wide, n }; bput(b, &h, sizeof h); bgrow(b, hd - sizeof h); memset(b->p + b->n, 0, hd - sizeof h); b->n = at + hd;
    bput(b, (u8 *)f + 8, cp);
    for (int i = 0; i < n; i++) { size_t o = b->n - at; if (wide) ((u32 *)(b->p + at + sizeof(DN)))[i] = o; else ((u16 *)(b->p + at + sizeof(DN)))[i] = o;
        u64 sl = *(i64 *)k[i] - cp, vl = v[i] ? *(i64 *)v[i] : 0; cl_putuv(b, sl); bput(b, (u8 *)k[i] + 8 + cp, sl); cl_putuv(b, vl); if (vl) bput(b, (u8 *)v[i] + 8, vl); }
    return at;
}
/* how many keys of a compact leaf are < k (up = 0) or <= k (up = 1) */
static int cl_rank(DN *x, i64 k, int up) {
    i64 lk = *(i64 *)k, cp = x->cp, m = lk < cp ? lk : cp; const u8 *kd = (u8 *)k + 8;
    int c = memcmp(kd, cl_pre(x), m); if (c < 0 || (!c && lk < cp)) return 0; if (c > 0) return x->n;
    const u8 *ks = kd + cp; u64 kl = lk - cp; int lo = 0, hi = x->n;
    while (lo < hi) { int mid = (lo + hi) / 2; const u8 *sp; u64 sl; cl_suf(x, mid, &sp, &sl);
        int r = memcmp(sp, ks, sl < kl ? sl : kl); if (!r) r = (sl > kl) - (sl < kl);
        if (r < 0 || (up && !r)) lo = mid + 1; else hi = mid; }
    return lo;
}
static int cl_eq(DN *x, int i, i64 k) { const u8 *sp; u64 sl; cl_suf(x, i, &sp, &sl); i64 lk = *(i64 *)k; return (u64)lk == x->cp + sl && !memcmp((u8 *)k + 8, cl_pre(x), x->cp) && !memcmp((u8 *)k + 8 + x->cp, sp, sl); }
/* entries with absolute key pointers, as dn_new takes them (a compact leaf's copied into the arena) */
static void entries(DN *x, i64 *s) { for (int i = 0; i < x->n; i++) { s[2 * i] = dk(x, i); s[2 * i + 1] = dv(x, i); } }
/* how many keys of x are < k (up = 0) or <= k (up = 1).  A key that leaves the shared prefix is below or
 * above every key; inside it, the slices decide unless they tie. */
/* a prefix compare of m bytes without a libc call for the short prefixes of a node's keys */
static inline int pcmp(const u8 *a, const u8 *b, i64 m) {
    while (m >= 8) { u64 u, v; memcpy(&u, a, 8); memcpy(&v, b, 8); if (u != v) { u = __builtin_bswap64(u); v = __builtin_bswap64(v); return u < v ? -1 : 1; } a += 8; b += 8; m -= 8; }
    for (; m; a++, b++, m--) if (*a != *b) return *a < *b ? -1 : 1; return 0;
}
/* a and b agree on their first t bytes (the prefix and an equal slice, zero-padded): when neither is longer than t,
 * the shorter is the smaller (the padding is not part of it), so no byte compare is needed */
static inline int kcmp_tail(i64 a, i64 b, i64 t) { i64 la = *(i64 *)a, lb = *(i64 *)b; if (la <= t && lb <= t) return (la > lb) - (la < lb); return kcmp(a, b); }
static int rank(DN *x, i64 k, int up) {
    if (x->pad == 2) return cl_rank(x, k, up);
    i64 lk = *(i64 *)k, cp = x->cp, m = lk < cp ? lk : cp; const u8 *kd = (u8 *)k + 8;
    int c = m ? pcmp(kd, (u8 *)DK(x, 0) + 8, m) : 0; if (c < 0 || (!c && lk < cp)) return 0; if (c > 0) return x->n;
    /* the first entry whose slice is >= q, by a binary search with no data-dependent branch (a conditional move a
     * level: a mispredicted branch per level cost more than the compares), then the entries whose slice ties */
    u64 q = slice(kd, lk, cp); const i64 *e = x->e; int n = x->n, b = 0, len = n;
    if (!n) return 0;
    /* every line of the entries requested at once: the search's probes depend on each other, so a cold node would
     * otherwise cost one miss after another; this way they overlap */
    for (const u8 *p = (const u8 *)e + 64, *z = (const u8 *)(e + 3 * n); p < z; p += 64) __builtin_prefetch(p);
    while (len > 1) { int h = len >> 1; b = (u64)e[3 * (b + h - 1)] < q ? b + h : b; len -= h; }
    b += (u64)e[3 * b] < q;
    while (b < n && (u64)e[3 * b] == q) { int r = kcmp_tail(DK(x, b), k, cp + 8); if (r < 0 || (up && !r)) b++; else break; }
    return b;
}
static int lower(DN *x, i64 k) { return rank(x, k, 0); }
static int child_ix(DN *x, i64 k) { int r = rank(x, k, 1); return r ? r - 1 : 0; }
/* a node's entries after an edit, as one node or two halves; the scratch holds up to DB_B + 1 entries */
static void emit(int leaf, int n, const i64 *e, DN **a, DN **b, i64 cnt) {
    if (n <= DB_B) { *a = dn_new(leaf, n, e, cnt); *b = NULL; return; }
    int h = n / 2; *a = dn_new(leaf, h, e, -1); *b = dn_new(leaf, n - h, e + 2 * h, -1);
}
static int db_added; /* did the last ins add a key (or replace a value)? */
/* db_mut_lo: while one owner rebuilds a tree alone (recovery replay), nodes it allocated in the arena above this
 * mark are reachable only from its current root, so ins() may change them in place instead of copying the path */
static u64 db_mut_lo;
static int dn_mine(DN *x) { return db_inpl ? !db_spent && db_young(x) && x->rc == db_epoch && (u64)x < arena_ctl[0] : db_mut_lo && (u64)x >= db_mut_lo && (u64)x < arena_ctl[0]; }
/* a byte copy of x elsewhere: its self-relative children and values move by the distance it moved */
static size_t dn_kstart(DN *x);
static DN *dn_copy(DN *x, size_t sz) {
    if (!x->pad && x->pad2) { /* a leaf with room (dn_new): the copy has none, and no gap before its keys */
        size_t h = sizeof(DN) + 24 * x->n, ks = dn_kstart(x), g = ks - h; DN *y = db_alloc(x->size - g); memcpy(y, x, h); memcpy((u8 *)y + h, (u8 *)x + ks, x->size - ks);
        y->rc = DN_TAG; y->pad2 = 0; y->size = x->size - g; for (int j = 0; j < x->n; j++) { y->e[3 * j + 1] -= g; dv_set(y, j, DV(x, j)); } return y; }
    DN *y = db_alloc(sz); memcpy(y, x, x->size); y->rc = DN_TAG; i64 d = (i64)x - (i64)y; for (int j = 0; j < x->n; j++) *DVP(y, j) += d; return y; }
/* room in a leaf of this loop's (dn_mine) for one more entry before its first key and for k's block after its last */
static size_t dn_kstart(DN *x) { if (!x->pad && x->pad2) return sizeof(DN) + 24 * DB_B; /* a leaf with room keeps entries for DB_B before its keys (dn_new, dn_grow) */
    size_t ks = x->size; for (int j = 0; j < x->n; j++) if ((size_t)x->e[3 * j + 1] - 8 < ks) ks = x->e[3 * j + 1] - 8; return ks; }
static int dn_samecp(DN *x, i64 k) { i64 l = *(i64 *)k; return x->n && l >= x->cp && !memcmp((u8 *)k + 8, (u8 *)DK(x, 0) + 8, x->cp); }
static int dn_room(DN *x, i64 k) {
    i64 l = *(i64 *)k; if (!x->pad2 || x->pad || x->n >= DB_B || !dn_mine(x) || x->size + 16 + ((l + 7) & ~7) > (size_t)x->pad2 * 8) return 0;
    return sizeof(DN) + 24 * (x->n + 1) <= dn_kstart(x);
}
/* x (an ordinary leaf with room for one more entry) with k at i, as a leaf of this loop with room: block copies, as
 * the key keeps the shared prefix.  Then the next inserts into it are in place. */
static DN *dn_grow(DN *x, int i, i64 k, i64 v) {
    int n = x->n; i64 l = *(i64 *)k; size_t ks = dn_kstart(x), ka = x->size - ks, kb = 16 + ((l + 7) & ~7), H = sizeof(DN) + 24 * DB_B;
    size_t sz = H + ka + kb, cap = sz + (ka + kb) / (n + 1) * (DB_B - n - 1); if (cap > 65535 * 8) return NULL;
    DN *y = db_alloc(cap); memcpy(y, x, sizeof(DN)); y->rc = db_epoch; y->n = n + 1; y->size = sz; y->cnt = n + 1; y->pad2 = cap / 8;
    memcpy((u8 *)y + H, (u8 *)x + ks, ka); i64 d = (i64)H - (i64)ks;
    for (int j = 0, o = 0; j <= n; j++) { if (j == i) { o = 1; continue; } int q = j - o;
        y->e[3 * j] = x->e[3 * q]; y->e[3 * j + 1] = x->e[3 * q + 1] + d; dv_set(y, j, DV(x, q)); }
    memset(y->e + 3 * (n + 1), 0, 24 * (DB_B - n - 1));
    i64 *q = (i64 *)((u8 *)y + H + ka); q[0] = 0; q[1 + ((l + 7) >> 3)] = 0; memcpy(q + 1, (void *)k, 8 + l);
    y->e[3 * i] = slice((u8 *)k + 8, l, y->cp); y->e[3 * i + 1] = H + ka + 8; dv_set(y, i, v); return y;
}
static DN *ins(DN *x, i64 k, i64 v, DN **split) {
    i64 s[2 * (DB_B + 1)]; int n = x->n;
    /* x->pad: a node packed for the file (src/dbstore.c, no zero word before its keys).  Its bytes are never
     * copied into a node that can be committed, which needs the zero words: it is rebuilt by dn_new instead. */
    if (x->pad) { if (x->leaf) { int i = lower(x, k); entries(x, s);
            if (i < n && !kcmp(s[2 * i], k)) { s[2 * i + 1] = v; *split = NULL; db_added = 0; return dn_new(1, n, s, n); }
            memmove(s + 2 * i + 2, s + 2 * i, 16 * (n - i)); s[2 * i] = k; s[2 * i + 1] = v; DN *a, *b; emit(1, n + 1, s, &a, &b, n + 1); *split = b; db_added = 1; return a; }
        int i = child_ix(x, k); DN *cs, *c = ins((DN *)DV(x, i), k, v, &cs); entries(x, s); s[2 * i] = DK(c, 0); s[2 * i + 1] = (i64)c;
        if (cs) { memmove(s + 2 * i + 4, s + 2 * i + 2, 16 * (n - i - 1)); s[2 * i + 2] = DK(cs, 0); s[2 * i + 3] = (i64)cs; n++; }
        DN *a, *b; emit(0, n, s, &a, &b, x->cnt + db_added); *split = b; return a; }
    if (x->leaf) {
        int i = lower(x, k);
        if (i < n && !kcmp(DK(x, i), k)) { DN *y = dn_mine(x) ? x : dn_copy(x, x->size); dv_set(y, i, v); *split = NULL; db_added = 0; return y; }
        if (db_inpl && n < DB_B && dn_mine(x) && dn_samecp(x, k) && !dn_room(x, k)) { /* a second insert into a leaf this loop copied: room from now on */ DN *y = dn_grow(x, i, k, v); if (y) { *split = NULL; db_added = 1; return y; } }
        if (db_inpl && dn_samecp(x, k) && dn_room(x, k)) { /* grown in place: a key that keeps the shared prefix leaves every other slice as it was */
            i64 l = *(i64 *)k; size_t off = x->size; for (int j = n; j > i; j--) { x->e[3 * j] = x->e[3 * j - 3]; x->e[3 * j + 1] = x->e[3 * j - 2]; dv_set(x, j, DV(x, j - 1)); }
            i64 *q = (i64 *)((u8 *)x + off); q[0] = 0; q[1 + ((l + 7) >> 3)] = 0; memcpy(q + 1, (void *)k, 8 + l);
            x->e[3 * i] = slice((u8 *)k + 8, l, x->cp); x->e[3 * i + 1] = off + 8; dv_set(x, i, v); x->n = n + 1; x->cnt = n + 1; x->size = off + 16 + ((l + 7) & ~7);
            *split = NULL; db_added = 1; return x; }
        if (i > 0 && i < n && n < DB_B) { /* strictly inside, no split: the first and last keys, so the shared prefix and every slice, stay */
            i64 l = *(i64 *)k; size_t ks = x->pad2 ? dn_kstart(x) : sizeof(DN) + 24 * n, ka = x->size - ks, H = sizeof(DN) + 24 * (n + 1), sz = H + ka + 16 + ((l + 7) & ~7); DN *y = db_alloc(sz);
            memcpy(y, x, sizeof(DN)); y->rc = DN_TAG; y->pad2 = 0; y->n = n + 1; y->size = sz; y->cnt = n + 1;
            memcpy((u8 *)y + H, (u8 *)x + ks, ka); i64 dd = (i64)H - (i64)ks; /* a leaf with room loses its gap */
            for (int j = 0, o = 0; j <= n; j++) { if (j == i) { o = 1; continue; } int q = j - o;
                y->e[3 * j] = x->e[3 * q]; y->e[3 * j + 1] = x->e[3 * q + 1] + dd; dv_set(y, j, DV(x, q)); }
            size_t off = H + ka; *(i64 *)((u8 *)y + off) = 0; memcpy((u8 *)y + off + 8, (void *)k, 8 + l);
            y->e[3 * i] = slice((u8 *)k + 8, l, y->cp); y->e[3 * i + 1] = off + 8; dv_set(y, i, v);
            *split = NULL; db_added = 1; return y; }
        entries(x, s); memmove(s + 2 * i + 2, s + 2 * i, 16 * (n - i)); s[2 * i] = k; s[2 * i + 1] = v;
        DN *a, *b; emit(1, n + 1, s, &a, &b, n + 1); *split = b; db_added = 1; return a;
    }
    int i = child_ix(x, k); DN *cs, *c = ins((DN *)DV(x, i), k, v, &cs);
    if (!cs && (i > 0 || kcmp(k, DK(x, 0)) >= 0)) { DN *y = dn_mine(x) ? x : dn_copy(x, x->size); dv_set(y, i, (i64)c); y->cnt = x->cnt + db_added; *split = NULL; return y; } /* the child's minimum stayed: only its pointer changes */
    entries(x, s); s[2 * i] = DK(c, 0); s[2 * i + 1] = (i64)c;
    if (cs) { memmove(s + 2 * i + 4, s + 2 * i + 2, 16 * (n - i - 1)); s[2 * i + 2] = DK(cs, 0); s[2 * i + 3] = (i64)cs; n++; }
    DN *a, *b; emit(0, n, s, &a, &b, x->cnt + db_added); *split = b; return a;
}
static i64 db_put(i64 d, i64 k, i64 v) {
    DN *x = (DN *)d; if (!x) { i64 e[2] = { k, v }; return (i64)dn_new(1, 1, e, 1); }
    DN *sp, *a = ins(x, k, v, &sp); if (!sp) return (i64)a;
    i64 e[4] = { DK(a, 0), (i64)a, DK(sp, 0), (i64)sp }; return (i64)dn_new(0, 2, e, a->cnt + sp->cnt);
}
/* returns x itself when k is absent: an unchanged map shares every node.  db_gone says whether k was there: a node
 * changed in place (dn_mine) is returned as itself too */
static int db_gone;
static DN *del(DN *x, i64 k) {
    i64 s[2 * (2 * DB_B)]; int n = x->n;
    if (x->leaf) {
        int i = lower(x, k); if (i == n || (x->pad == 2 ? !cl_eq(x, i, k) : kcmp(DK(x, i), k))) { db_gone = 0; return x; } db_gone = 1;
        entries(x, s); memmove(s + 2 * i, s + 2 * i + 2, 16 * (n - i - 1)); return dn_new(1, n - 1, s, n - 1);
    }
    int i = child_ix(x, k); DN *c0 = (DN *)DV(x, i), *c = del(c0, k); if (!db_gone) return x;
    if (c->n >= DB_B / 2 && !x->pad && !kcmp(DK(c, 0), DK(x, i))) { DN *y = dn_mine(x) ? x : dn_copy(x, x->size); dv_set(y, i, (i64)c); y->cnt = x->cnt - 1; return y; } /* the separator stayed */
    entries(x, s);
    if (c->n >= DB_B / 2) { s[2 * i] = DK(c, 0); s[2 * i + 1] = (i64)c; return dn_new(0, n, s, x->cnt - 1); }
    /* underfull: pool its entries with a sibling's and re-split, or merge when they fit in one node */
    int j = i > 0 ? i - 1 : i + 1, l = i < j ? i : j; DN *L = l == i ? c : (DN *)DV(x, l), *R = l == i ? (DN *)DV(x, j) : c;
    i64 m[2 * (2 * DB_B)]; entries(L, m); entries(R, m + 2 * L->n); int t = L->n + R->n;
    DN *a, *b; emit(c->leaf, t, m, &a, &b, L->cnt + R->cnt);
    s[2 * l] = DK(a, 0); s[2 * l + 1] = (i64)a;
    if (b) { s[2 * l + 2] = DK(b, 0); s[2 * l + 3] = (i64)b; }
    else { memmove(s + 2 * l + 2, s + 2 * l + 4, 16 * (n - l - 2)); n--; }
    return dn_new(0, n, s, x->cnt - 1);
}
static i64 db_del(i64 d, i64 k) {
    DN *x = (DN *)d; if (!x) return 0; DN *y = del(x, k); if (!db_gone) return d;
    while (!y->leaf && y->n == 1) y = (DN *)DV(y, 0); /* the root shrinks */
    return y->n ? (i64)y : 0;
}
static i64 db_find(i64 d, i64 k) { /* the stored value block, or 0 */
    DN *x = (DN *)d; if (!x) return 0;
    while (!x->leaf) x = (DN *)DV(x, child_ix(x, k));
    int i = lower(x, k); if (x->pad == 2) return i < x->n && cl_eq(x, i, k) ? dv(x, i) : 0;
    return i < x->n && *(i64 *)DK(x, i) == *(i64 *)k && !pcmp((u8 *)DK(x, i) + 8, (u8 *)k + 8, *(i64 *)k) ? DV(x, i) : 0;
}
/* db_find's walk without copying anything out: safe beside the owner's arena (recovery's prefetch threads) */
static i64 db_touch(i64 d, i64 k) { DN *x = (DN *)d; if (!x) return 0; while (!x->leaf) x = (DN *)DV(x, child_ix(x, k)); return lower(x, k); }
static i64 db_get(i64 d, i64 k, i64 dflt) { i64 v = db_find(d, k); return v ? v : dflt; }
static i64 db_has(i64 d, i64 k) { return db_find(d, k) != 0; }
/* the least key >= k, or dflt.  Separators are exact child minima, so when k is above every key of
 * its child the answer is the next child's separator: one root-to-leaf walk. */
static i64 db_seek(i64 d, i64 k, i64 dflt) {
    DN *x = (DN *)d; if (!x) return dflt; i64 r = dflt;
    while (!x->leaf) { int i = child_ix(x, k); if (i + 1 < x->n) r = DK(x, i + 1); x = (DN *)DV(x, i); }
    int i = lower(x, k); return i < x->n ? dk(x, i) : r;
}
/* the least key > k (db-next) and the greatest key < k (db-prev), or dflt: one walk each.  A forward scan is
 * a loop of db-next with no successor key to build; a backward scan (newest first) is a loop of db-prev. */
static i64 db_next(i64 d, i64 k, i64 dflt) {
    DN *x = (DN *)d; if (!x) return dflt; i64 r = dflt;
    while (!x->leaf) { int i = child_ix(x, k); if (i + 1 < x->n) r = DK(x, i + 1); x = (DN *)DV(x, i); }
    int i = rank(x, k, 1); return i < x->n ? dk(x, i) : r;
}
static i64 db_prev(i64 d, i64 k, i64 dflt) { /* separators are child minima: the child before the first separator >= k holds the answer */
    DN *x = (DN *)d; if (!x) return dflt;
    for (;;) { int i = rank(x, k, 0); if (!i) return dflt; if (x->leaf) return dk(x, i - 1); x = (DN *)DV(x, i - 1); }
}
/* the number of keys < k, and the key of rank i (0-based) or dflt: subtree counts make both one walk, so a
 * range count is two ranks and offset pagination is one nth, at any size */
static i64 db_rank(i64 d, i64 k) {
    DN *x = (DN *)d; i64 r = 0; if (!x) return 0;
    while (!x->leaf) { int i = child_ix(x, k); for (int j = 0; j < i; j++) r += ((DN *)DV(x, j))->cnt; x = (DN *)DV(x, i); }
    return r + rank(x, k, 0);
}
static i64 db_nth(i64 d, i64 i, i64 dflt) {
    DN *x = (DN *)d; if (!x || i < 0 || i >= x->cnt) return dflt;
    while (!x->leaf) { int j = 0; for (; j < x->n - 1; j++) { i64 c = ((DN *)DV(x, j))->cnt; if (i < c) break; i -= c; } x = (DN *)DV(x, j); }
    return dk(x, i);
}
static i64 db_count(i64 d) { return d ? ((DN *)d)->cnt : 0; }
static i64 db_empty(void) { return 0; }

/* ---- commit: copy what a kept root reaches out of the arena into the heap; heap nodes and blocks it
 * reaches gain a reference.  A committed value block is [class][rc][len][data] (rc >= 1); a key inside
 * a heap node has a zero word there instead, so a value taken from a key is copied, not shared.  Any
 * other block (a string literal in machine code) is immutable and never freed: it is shared as is. */
static i64 blob_keep(i64 b) {
    if (db_ours((void *)b) && ((i64 *)b)[-1]) { ((i64 *)b)[-1]++; return b; }
    if (!db_young((void *)b) && !db_ours((void *)b)) return b;
    i64 n = *(i64 *)b; i64 *p = heap_alloc(16 + n); p[0] = 1; memcpy(p + 1, (void *)b, 8 + n); return (i64)(p + 1);
}
static void blob_release(i64 b) { if (db_ours((void *)b) && --((i64 *)b)[-1] == 0) heap_release((i64 *)b - 1); }
static DN *dn_keep(DN *x) {
    if (!db_young(x)) { if (db_ours(x)) x->rc++; return x; } /* a node in a mapped file is immutable and uncounted */
    if (x->rc == 0xFFFFFFFFu) { DN *y = (DN *)x->cnt; y->rc++; return y; } /* already copied by this commit */
    size_t h = sizeof(DN) + 24 * x->n, ks = x->pad2 ? dn_kstart(x) : h, gap = ks - h; /* a leaf's room is not kept */
    DN *y = heap_alloc(x->size - gap); db_nodes_kept++;
    if (!gap) memcpy(y, x, x->size); else { memcpy(y, x, h); memcpy((u8 *)y + h, (u8 *)x + ks, x->size - ks); y->size = x->size - gap; y->pad2 = 0; for (int i = 0; i < x->n; i++) y->e[3 * i + 1] -= gap; }
    y->rc = 1;
    for (int i = 0; i < x->n; i++) dv_set(y, i, x->leaf ? blob_keep(DV(x, i)) : (i64)dn_keep((DN *)DV(x, i)));
    x->rc = 0xFFFFFFFFu; x->cnt = (i64)y; /* forwarding: the arena copy is dead once the call ends */
    return y;
}
static i64 db_keep(i64 d) { return d ? (i64)dn_keep((DN *)d) : 0; }
static void db_release(i64 d) {
    DN *x = (DN *)d; if (!x || !db_ours(x) || --x->rc) return;
    for (int i = 0; i < x->n; i++) { if (x->leaf) blob_release(DV(x, i)); else db_release(DV(x, i)); }
    heap_release(x); db_nodes_freed++;
}

/* ---- read sets: what a traced run observed of any database, as closed key intervals.  0 stands for
 * an unbounded end.  A database a test builds from a fixture differs from the fixture only at keys the
 * test wrote, so the log over-approximates the fixture keys the result depends on (docs/db.md). */
typedef struct { i64 lo, hi; } DbRead; /* copies of the key blocks, outside the arena */
static DbRead *db_rlog; static int db_rlog_n, db_rlog_cap;
static i64 key_copy(i64 k) { if (!k) return 0; i64 n = *(i64 *)k; i64 *p = xmalloc(8 + n); memcpy(p, (void *)k, 8 + n); return (i64)p; }
static void db_rlog_reset(void) { for (int i = 0; i < db_rlog_n; i++) { free((void *)db_rlog[i].lo); if (db_rlog[i].hi != db_rlog[i].lo) free((void *)db_rlog[i].hi); } db_rlog_n = 0; }
/* is a the successor of b (b followed by one zero byte)?  No key lies strictly between them */
static int succ_of(i64 a, i64 b) { i64 la = *(i64 *)a, lb = *(i64 *)b; return la == lb + 1 && !((u8 *)a)[8 + lb] && !memcmp((u8 *)a + 8, (u8 *)b + 8, lb); }
static void db_read(i64 lo, i64 hi) {
    if (db_rlog_n) { DbRead *r = &db_rlog[db_rlog_n - 1]; /* a scan by successor extends one interval */
        if (lo && r->hi && r->lo != r->hi && (succ_of(lo, r->hi) || !kcmp(lo, r->hi))) { free((void *)r->hi); r->hi = key_copy(hi); return; } /* forward: seek by successor, or next */
        if (hi && lo != hi && r->lo && r->lo != r->hi && !kcmp(hi, r->lo)) { free((void *)r->lo); r->lo = key_copy(lo); return; } /* backward: prev */
        if (lo && hi == lo && r->lo == r->hi && r->lo && !kcmp(r->lo, lo)) return; }
    if (db_rlog_n == db_rlog_cap) { db_rlog_cap = db_rlog_cap ? 2 * db_rlog_cap : 64; db_rlog = realloc(db_rlog, db_rlog_cap * sizeof *db_rlog); }
    i64 l = key_copy(lo); db_rlog[db_rlog_n].lo = l; db_rlog[db_rlog_n].hi = hi == lo ? l : key_copy(hi); db_rlog_n++;
}
enum { DB_EMPTY, DB_PUT, DB_DEL, DB_GET, DB_HAS, DB_SEEK, DB_COUNT, DB_NEXT, DB_PREV, DB_RANK, DB_NTH, DB_B3, DB_FNIL, DB_FLINK, DB_FJOIN, DB_MAC, DB_BLOB_OF, DB_BLOB_READ, DB_BLOB_FIND, DB_PRESIGN, DB_SAME, DB_SIGN, DB_PUBKEY, DB_FILE_REF, DB_SIGV, DB_HMAC, DB_ECDH, DB_ECPUB, DB_GCM, DB_ORDI, DB_ORDB, DB_SET, DB_BSET, DB_SETI, DB_BSETI, DB_ACOPY, DB_BCOPY, DB_ENC, DB_DEC, DB_DECH, DB_SHA256, DB_FADD, DB_FSUB, DB_FMUL, DB_FDIV, DB_FMIN, DB_FMAX, DB_FNEG, DB_FABS, DB_FSQRT, DB_FFLOOR, DB_FCEIL, DB_FTRUNC, DB_FROUND, DB_FLT, DB_FLE, DB_FEQ, DB_FNAN, DB_ITOF, DB_FTOI, DB_FBITS, DB_BITSF, DB_FTOS, DB_STOF, DB_FSIN, DB_FCOS, DB_FTAN, DB_FATAN, DB_FEXP, DB_FLOG, DB_FATAN2, DB_FPOW, DB_INFL, DB_DEFL, DB_CRC32, DB_MD5, DB_HMD5, DB_SHA1, DB_HSHA1, DB_SCRYPT, DB_PUTI, DB_DELI, DB_DCOPY, DB_BROOM, DB_BAPPI, DB_AROOM, DB_AAPPI, DB_APUSHI, DB_GRPI, DB_GRPB, DB_SHA256M, DB_SHA256E, DB_BROT, DB_WATCH, DB_SEEN, DB_MAC1, DB_GCMS, DB_GCMO, DB_ENCH, DB_KEEP, DB_NPRIM };
static int db_sym[DB_NPRIM];
#define DB_MARK(p) (((volatile u8 *)TRACE)[db_sym[p]] = 1)
static i64 dbt_empty(void) { DB_MARK(DB_EMPTY); return 0; }
static i64 dbt_put(i64 d, i64 k, i64 v) { DB_MARK(DB_PUT); return db_put(d, k, v); }
static i64 dbt_del(i64 d, i64 k) { DB_MARK(DB_DEL); return db_del(d, k); }
static i64 dbi_put(i64 d, i64 k, i64 v) { db_inpl = 1; i64 r = db_put(d, k, v); db_inpl = 0; return r; }
static i64 dbi_del(i64 d, i64 k) { db_inpl = 1; i64 r = db_del(d, k); db_inpl = 0; return r; }
static i64 dbi_copy(i64 d) { if (++db_epoch == 0xFFFFFFFFu) { db_epoch = 1; db_spent = 1; } return d; }
static i64 dbit_put(i64 d, i64 k, i64 v) { DB_MARK(DB_PUTI); return dbi_put(d, k, v); }
static i64 dbit_del(i64 d, i64 k) { DB_MARK(DB_DELI); return dbi_del(d, k); }
static i64 dbit_copy(i64 d) { DB_MARK(DB_DCOPY); return dbi_copy(d); }
static i64 dbt_get(i64 d, i64 k, i64 x) { DB_MARK(DB_GET); db_read(k, k); return db_get(d, k, x); }
static i64 dbt_has(i64 d, i64 k) { DB_MARK(DB_HAS); db_read(k, k); return db_has(d, k); }
/* seek observes that no key lies in [k, result) and that result is one */
static i64 dbt_seek(i64 d, i64 k, i64 x) { DB_MARK(DB_SEEK); i64 r = db_seek(d, k, 0); db_read(k, r); return r ? r : x; }
static i64 dbt_count(i64 d) { DB_MARK(DB_COUNT); db_read(0, 0); return db_count(d); }
/* next observes (k, result]; prev observes [result, k); rank observes every key below k; nth every key up to its result */
static i64 dbt_next(i64 d, i64 k, i64 x) { DB_MARK(DB_NEXT); i64 r = db_next(d, k, 0); db_read(k, r); return r ? r : x; }
static i64 dbt_prev(i64 d, i64 k, i64 x) { DB_MARK(DB_PREV); i64 r = db_prev(d, k, 0); db_read(r, k); return r ? r : x; }
static i64 dbt_rank(i64 d, i64 k) { DB_MARK(DB_RANK); db_read(0, k); return db_rank(d, k); }
static i64 dbt_nth(i64 d, i64 i, i64 x) { DB_MARK(DB_NTH); i64 r = db_nth(d, i, 0); db_read(0, r); return r ? r : x; }

/* ---- (db-watch d) and (db-seen d x): the rows a computation read, as a database a client can run the same read on
 * (framework/sync.pure, docs/one-codebase.md).  db-watch is d itself; from it until the matching db-seen, the read
 * primitives also note the keys they observed: a get or has its key, a seek, next, prev or nth the key it answered.
 * db-seen takes x, the value computed meanwhile (so it runs after it), and answers d's rows at those keys.  Over any
 * subset of d holding those keys, get, has, seek, next and prev answer as they did over d (no key of d lies between
 * a probe and its answer, so none of the subset does); count, rank and nth answer relative to the subset, which a
 * caller checks by running the read again on the slice (the feed's sync-agrees).  Watching swaps the read slots for
 * wrappers and puts the previous ones back at the outermost db-seen, so code that never watches pays nothing.  The
 * answer is a function of d and of the code run in between, which tests trace like any other code; for proofs it is
 * an uninterpreted function of d and x. */
#define DBW_DEPTH 16
static i64 *dbw_k; static int dbw_n, dbw_cap, dbw_d, dbw_st[DBW_DEPTH]; static u64 dbw_prev[2][DB_NPRIM];
static const int dbw_ps[] = { DB_GET, DB_HAS, DB_SEEK, DB_NEXT, DB_PREV, DB_NTH };
static void dbw_add(i64 k) { if (!k) return; if (dbw_n == dbw_cap) { dbw_cap = dbw_cap ? 2 * dbw_cap : 256; dbw_k = realloc(dbw_k, dbw_cap * sizeof *dbw_k); } dbw_k[dbw_n++] = key_copy(k); }
typedef i64 (*dbw3)(i64, i64, i64); typedef i64 (*dbw2)(i64, i64);
#define DBW_SET(s) \
    static i64 dbw##s##_get(i64 d, i64 k, i64 x) { dbw_add(k); return ((dbw3)dbw_prev[s][DB_GET])(d, k, x); } \
    static i64 dbw##s##_has(i64 d, i64 k) { dbw_add(k); return ((dbw2)dbw_prev[s][DB_HAS])(d, k); } \
    static i64 dbw##s##_seek(i64 d, i64 k, i64 x) { i64 r = ((dbw3)dbw_prev[s][DB_SEEK])(d, k, 0); dbw_add(r); return r ? r : x; } \
    static i64 dbw##s##_next(i64 d, i64 k, i64 x) { i64 r = ((dbw3)dbw_prev[s][DB_NEXT])(d, k, 0); dbw_add(r); return r ? r : x; } \
    static i64 dbw##s##_prev(i64 d, i64 k, i64 x) { i64 r = ((dbw3)dbw_prev[s][DB_PREV])(d, k, 0); dbw_add(r); return r ? r : x; } \
    static i64 dbw##s##_nth(i64 d, i64 i, i64 x) { i64 r = ((dbw3)dbw_prev[s][DB_NTH])(d, i, 0); dbw_add(r); return r ? r : x; }
DBW_SET(0) DBW_SET(1)
static void dbw_swap(int on) {
    static void *w[2][6] = { { dbw0_get, dbw0_has, dbw0_seek, dbw0_next, dbw0_prev, dbw0_nth }, { dbw1_get, dbw1_has, dbw1_seek, dbw1_next, dbw1_prev, dbw1_nth } };
    for (int s = 0; s < 2; s++) for (int i = 0; i < 6; i++) { int p = dbw_ps[i];
        if (on) { dbw_prev[s][p] = slots[s][db_sym[p]]; slots[s][db_sym[p]] = (u64)w[s][i]; } else slots[s][db_sym[p]] = dbw_prev[s][p]; }
}
static void dbw_reset(void) { for (int i = 0; i < dbw_n; i++) free((void *)dbw_k[i]); dbw_n = 0; if (dbw_d) { dbw_swap(0); dbw_d = 0; } }
static i64 dbw_watch(i64 d) { if (dbw_d < DBW_DEPTH) { if (!dbw_d) dbw_swap(1); dbw_st[dbw_d++] = dbw_n; } return d; }
static i64 dbw_seen_(i64 d, int traced) {
    if (!dbw_d) return 0;
    int a = dbw_st[--dbw_d]; i64 s = 0;
    for (int i = a; i < dbw_n; i++) { i64 k = dbw_k[i]; if (traced) db_read(k, k); if (db_has(d, k)) s = db_put(s, k, db_get(d, k, 0)); }
    if (!dbw_d) { dbw_swap(0); for (int i = 0; i < dbw_n; i++) free((void *)dbw_k[i]); dbw_n = 0; }
    return s;
}
static i64 dbw_seen(i64 d, i64 x) { (void)x; return dbw_seen_(d, 0); }
static i64 dbwt_watch(i64 d) { DB_MARK(DB_WATCH); return dbw_watch(d); }
static i64 dbwt_seen(i64 d, i64 x) { (void)x; DB_MARK(DB_SEEN); return dbw_seen_(d, 1); }

/* (blake3 s): the 32-byte BLAKE3 hash of s, for password hashes and keyed tokens.  A primitive in C because
 * a hash in Pure costs a loop per round; outside the SMT fragment (a proof that reaches it answers unknown). */
/* (bytes-same a b): 1 if a and b hold the same bytes.  In SMT it is equality of the two values, which is observable
 * equality because block values are canonical; a loop (bytes.eq's old body) made every claim about it need induction */
static i64 same_prim(i64 a, i64 b) { i64 n = *(i64 *)a; return n == *(i64 *)b && !memcmp((u8 *)a + 8, (u8 *)b + 8, n); }
static i64 samet_prim(i64 a, i64 b) { DB_MARK(DB_SAME); return same_prim(a, b); }
/* (order-ints keys), (order-bytes keys): the stable permutation that sorts the keys (ints signed; bytes unsigned bytewise,
 * then shorter first, as bytes.compare).  The same answer as lib/sort.pure's merge sort, in O(n) passes of a radix sort
 * (ints) or an O(n log n) merge sort in C (bytes), because a fold in Pure cannot update in place.  For proofs it is an
 * uninterpreted function of the keys. */
static i64 ord_out(i64 n) { u64 *c = arena_ctl; i64 p = c[0]; c[0] += 8 + 8 * n; if (c[0] > c[1] || n > (1LL << 32)) __builtin_trap(); *(i64 *)p = n; return p; }
static i64 ordi_prim(i64 k) {
    i64 n = *(i64 *)k, *key = (i64 *)k + 1, r = ord_out(n); if (!n) return r;
    u32 *a = xmalloc(n * 4), *b = xmalloc(n * 4); u64 *kk = xmalloc(n * 8); for (i64 i = 0; i < n; i++) { a[i] = i; kk[i] = (u64)key[i] ^ (1ULL << 63); }
    for (int sh = 0; sh < 64; sh += 16) { /* LSD radix, 16 bits a pass, skipped when every key has the same digit */
        static i64 cnt[65537]; memset(cnt, 0, sizeof cnt); for (i64 i = 0; i < n; i++) cnt[1 + ((kk[i] >> sh) & 0xffff)]++;
        int same = 0; for (int d = 1; d <= 65536; d++) if (cnt[d] == n) same = 1; if (same) continue;
        for (int d = 1; d <= 65536; d++) cnt[d] += cnt[d - 1];
        for (i64 i = 0; i < n; i++) { u32 x = a[i]; b[cnt[(kk[x] >> sh) & 0xffff]++] = x; } u32 *t = a; a = b; b = t; }
    for (i64 i = 0; i < n; i++) ((i64 *)r)[1 + i] = a[i]; free(a); free(b); free(kk); return r;
}
static int ordb_le(i64 x, i64 y) { i64 m = *(i64 *)x, n = *(i64 *)y; int c = memcmp((u8 *)x + 8, (u8 *)y + 8, m < n ? m : n); return c ? c < 0 : m <= n; }
/* Bytes: an LSD radix sort of 64-bit keys (the first 7 bytes, zero-padded, then min(len, 8) as 255 for 8 or more), which
 * is stable and orders exactly as bytes.compare except inside runs of equal keys whose strings are 8 bytes or longer:
 * shorter keys are equal only when the strings are (zero padding equal to real zeros means the shorter is a prefix,
 * and the length byte puts it first).  Those runs are finished by the stable merge sort on the whole strings. */
static i64 ordb_prim(i64 k) {
    i64 n = *(i64 *)k, *key = (i64 *)k + 1, r = ord_out(n); if (!n) return r;
    u32 *a = xmalloc(n * 4), *b = xmalloc(n * 4); u64 *kk = xmalloc(n * 8);
    for (i64 i = 0; i < n; i++) { u8 *p = (u8 *)key[i] + 8; i64 l = *(i64 *)key[i]; u64 x = 0;
        for (int j = 0; j < 7; j++) x = x << 8 | (j < l ? p[j] : 0);
        kk[i] = x << 8 | (l >= 8 ? 255 : (u64)l); a[i] = i; }
    for (int sh = 0; sh < 64; sh += 16) {
        static i64 cnt[65537]; memset(cnt, 0, sizeof cnt); for (i64 i = 0; i < n; i++) cnt[1 + ((kk[i] >> sh) & 0xffff)]++;
        int same = 0; for (int d = 1; d <= 65536; d++) if (cnt[d] == n) same = 1; if (same) continue;
        for (int d = 1; d <= 65536; d++) cnt[d] += cnt[d - 1];
        for (i64 i = 0; i < n; i++) { u32 x = a[i]; b[cnt[(kk[x] >> sh) & 0xffff]++] = x; } u32 *t = a; a = b; b = t; }
    for (i64 s = 0, e; s < n; s = e) { /* runs of equal long keys: the merge sort, on a copy so the result lands in a */
        for (e = s + 1; e < n && kk[a[e]] == kk[a[s]]; e++) ;
        if (e - s > 1 && (kk[a[s]] & 255) == 255) { i64 g = e - s; u32 *x = b, *y = b + g; if (2 * g > n) { x = xmalloc(g * 4); y = xmalloc(g * 4); }
            memcpy(x, a + s, g * 4); u32 *p = x, *q = y;
            for (i64 w = 1; w < g; w *= 2) { for (i64 t = 0; t < g; t += 2 * w) { i64 m = t + w < g ? t + w : g, f = t + 2 * w < g ? t + 2 * w : g, i = t, j = m, o = t;
                    while (i < m && j < f) q[o++] = ordb_le(key[p[i]], key[p[j]]) ? p[i++] : p[j++];
                    while (i < m) q[o++] = p[i++]; while (j < f) q[o++] = p[j++]; }
                u32 *t2 = p; p = q; q = t2; }
            memcpy(a + s, p, g * 4); if (x != b) { free(x); free(y); } } }
    for (i64 i = 0; i < n; i++) ((i64 *)r)[1 + i] = a[i]; free(a); free(b); free(kk); return r;
}
/* (group-ints keys), (group-bytes keys): for each key, the number of distinct keys whose first occurrence comes
 * before its own first occurrence: equal keys get equal ids, ids count up from 0 in order of first appearance.  So
 * counting, removing duplicates in order and grouping are one pass over the ids.  An open-addressing hash table in C
 * (the answer does not depend on the hash); lib/sort.pure's sort.group-*-ref is the specification in Pure, and for
 * proofs it is an uninterpreted function of the keys like order-ints. */
static u64 grp_hash(const u8 *p, i64 l) {
    u64 h = 0x9E3779B97F4A7C15ULL ^ (u64)l; i64 i = 0;
    for (; i + 8 <= l; i += 8) { u64 x; memcpy(&x, p + i, 8); h = (h ^ x) * 0xFF51AFD7ED558CCDULL; h ^= h >> 32; }
    if (i < l) { u64 x = 0; memcpy(&x, p + i, l - i); h = (h ^ x) * 0xC4CEB9FE1A85EC53ULL; }
    h ^= h >> 29; h *= 0xBF58476D1CE4E5B9ULL; return h ^ (h >> 32);
}
static i64 grp_prim(i64 k, int isb) { /* the table grows with the distinct keys (not with n), so few distinct keys stay in cache */
    i64 n = *(i64 *)k, *key = (i64 *)k + 1, r = ord_out(n), *id = (i64 *)r + 1; if (!n) return r;
    u64 cap = 1024, *slot = xmalloc(cap * 8); memset(slot, 0xff, cap * 8); i64 next = 0; /* slot: hash's top 32 bits, then the key's index */
    for (i64 i = 0; i < n; i++) {
        i64 x = key[i]; u64 h = isb ? grp_hash((u8 *)x + 8, *(i64 *)x) : ((u64)x * 0x9E3779B97F4A7C15ULL) ^ ((u64)x >> 29) * 0xBF58476D1CE4E5B9ULL;
        h ^= h >> 31; u32 hi = (u32)(h >> 32);
        for (u64 j = h & (cap - 1);; j = (j + 1) & (cap - 1)) {
            u64 e = slot[j];
            if (e == ~0ULL) { slot[j] = (u64)hi << 32 | (u64)i; id[i] = next++; break; }
            if ((u32)(e >> 32) == hi) { u32 f = (u32)e; if (isb ? same_prim(key[f], x) : key[f] == x) { id[i] = id[f]; break; } } }
        if ((u64)next * 2 > cap) { /* rehash by the stored index: hashes are recomputed, only for distinct keys */
            u64 nc = cap * 2, *ns = xmalloc(nc * 8); memset(ns, 0xff, nc * 8);
            for (u64 j = 0; j < cap; j++) if (slot[j] != ~0ULL) { u32 f = (u32)slot[j]; i64 y = key[f];
                u64 g = isb ? grp_hash((u8 *)y + 8, *(i64 *)y) : ((u64)y * 0x9E3779B97F4A7C15ULL) ^ ((u64)y >> 29) * 0xBF58476D1CE4E5B9ULL; g ^= g >> 31;
                u64 q = g & (nc - 1); while (ns[q] != ~0ULL) q = (q + 1) & (nc - 1); ns[q] = slot[j]; }
            free(slot); slot = ns; cap = nc; } }
    free(slot); return r;
}
static i64 grpi_prim(i64 k) { return grp_prim(k, 0); }
static i64 grpb_prim(i64 k) { return grp_prim(k, 1); }
static i64 grpit_prim(i64 k) { DB_MARK(DB_GRPI); return grp_prim(k, 0); }
static i64 grpbt_prim(i64 k) { DB_MARK(DB_GRPB); return grp_prim(k, 1); }
static i64 ordit_prim(i64 k) { DB_MARK(DB_ORDI); return ordi_prim(k); }
static i64 ordbt_prim(i64 k) { DB_MARK(DB_ORDB); return ordb_prim(k); }
static i64 b3_prim(i64 s) { u64 *c = arena_ctl; i64 p = c[0]; c[0] += 48; if (c[0] > c[1]) die("arena exhausted"); *(i64 *)p = 32; blake3((u8 *)s + 8, *(i64 *)s, (u8 *)p + 8, 32); return p; }
static i64 b3t_prim(i64 s) { DB_MARK(DB_B3); return b3_prim(s); }
/* (flat n i piece): the pieces for i in [0, n) concatenated, built in one pass.  Conversion (ast.c) makes it
 * (flat-join (for i 0 n L (flat-nil) (flat-link L piece))) over three primitives users cannot name: link conses
 * a piece onto a list in the arena with the running length (O(1)), join copies every piece into one block, once.
 * The accumulator is that list at run time and bytes to the type check, which is also what it means: the SMT
 * encoding reads nil as "", link as concatenation and join as the identity, so the loop is an ordinary fold. */
static i64 fl_nil(void) { return 0; }
static i64 fl_link(i64 l, i64 p) { i64 *x = db_alloc(24); x[0] = l; x[1] = p; x[2] = (l ? ((i64 *)l)[2] : 0) + *(i64 *)p; return (i64)x; }
static i64 fl_join(i64 l) {
    i64 n = l ? ((i64 *)l)[2] : 0; u8 *o = db_alloc(8 + n); *(i64 *)o = n; if (n & 7) memset(o + 8 + (n & ~7), 0, 8); /* the block's last word stays zero-padded */
    for (i64 x = l; x; x = ((i64 *)x)[0]) { i64 p = ((i64 *)x)[1], m = *(i64 *)p; n -= m; memcpy(o + 8 + n, (u8 *)p + 8, m); }
    return (i64)o;
}
static i64 flt_nil(void) { DB_MARK(DB_FNIL); return 0; }
static i64 flt_link(i64 l, i64 p) { DB_MARK(DB_FLINK); return fl_link(l, p); }
static i64 flt_join(i64 l) { DB_MARK(DB_FJOIN); return fl_join(l); }
/* (mac name msg): HMAC-SHA256 of msg under the key the runtime holds for name.  The key never becomes a
 * value: no primitive returns it, so no response, log or database can carry it (docs/architecture.md).
 * pure serve loads keys with --key NAME=FILE and traps on a name it has no key for; every other command
 * (test, run, prove's confirmations) uses a fixed public key derived from the name, so tests stay pure
 * functions of the code and a production key is never needed, or usable, outside the server. */
static struct { char name[64]; u8 key[64]; int n; u8 raw[64]; int rawn; } mac_keys[64]; static int mac_nkeys, mac_serving; /* raw: the file's bytes without trailing whitespace, when at most 64 */
/* (sign name msg) and (public-key name): ES256 (P-256, RFC 6979, r || s) under a private key the runtime holds, and its
 * public key (65 bytes, 04 X Y), for VAPID and Sign in with Apple.  A --key file in PEM (PKCS#8 or SEC1 EC P-256) is a
 * signing key; any other is an HMAC key.  Outside pure serve the key is a fixed public one derived from the name, as for mac. */
static struct { char name[64]; u8 d[32]; } sig_keys[64]; static int sig_nkeys;
static void mac_add_key(const char *spec) {
    const char *eq = strchr(spec, '='); if (!eq || eq == spec || eq - spec >= 64 || mac_nkeys >= 64 || sig_nkeys >= 64) die("--key NAME=FILE (at most 64 keys, names under 64 bytes)");
    FILE *f = fopen(eq + 1, "rb"); if (!f) die("--key: cannot open %s", eq + 1);
    u8 b[4096]; size_t n = fread(b, 1, sizeof b, f); fclose(f);
    if (memmem(b, n, "-----BEGIN ", 11)) { PKey k; if (!pkey_parse(b, n, &k) || k.kind != 2) die("--key %.*s: a PEM key must be an EC P-256 private key (PKCS#8 or SEC1)", (int)(eq - spec), spec);
        memcpy(sig_keys[sig_nkeys].name, spec, eq - spec); memcpy(sig_keys[sig_nkeys++].d, k.ec, 32); memset(&k, 0, sizeof k); memset(b, 0, sizeof b); return; }
    if (n < 32) die("--key %.*s: the key file must hold at least 32 bytes (head -c 64 /dev/urandom > FILE)", (int)(eq - spec), spec);
    { size_t t = n; while (t && (b[t - 1] == '\n' || b[t - 1] == '\r' || b[t - 1] == ' ' || b[t - 1] == '\t')) t--; if (t <= 64) { memcpy(mac_keys[mac_nkeys].raw, b, t); mac_keys[mac_nkeys].rawn = (int)t; } }
    memcpy(mac_keys[mac_nkeys].name, spec, eq - spec); if (n > 64) sha256(b, n, mac_keys[mac_nkeys].key), n = 32; else memcpy(mac_keys[mac_nkeys].key, b, n);
    mac_keys[mac_nkeys++].n = (int)n; memset(b, 0, sizeof b);
}
static const u8 *mac_key(i64 nm, int *kn, u8 *tk) { /* the key held for name nm; outside pure serve a public one derived from the name */
    i64 nn = *(i64 *)nm; const char *ns = (const char *)nm + 8; const u8 *k = 0;
    for (int i = 0; i < mac_nkeys; i++) if ((i64)strlen(mac_keys[i].name) == nn && !memcmp(mac_keys[i].name, ns, nn)) { k = mac_keys[i].key; *kn = mac_keys[i].n; }
    if (!k) { if (mac_serving) { fprintf(stderr, "pure serve: (mac \"%.*s\" ...) has no key: pass --key %.*s=FILE\n", (int)nn, ns, (int)nn, ns); __builtin_trap(); } Sha256 s; sha256_init(&s); sha256_up(&s, "pure test key ", 14); sha256_up(&s, ns, nn); sha256_fin(&s, tk); k = tk; *kn = 32; }
    return k;
}
static i64 mac_prim(i64 nm, i64 m) {
    u64 *c = arena_ctl; i64 p = c[0]; c[0] += 48; if (c[0] > c[1]) die("arena exhausted"); *(i64 *)p = 32;
    u8 tk[32]; int kn = 0; const u8 *k = mac_key(nm, &kn, tk);
    hmac256(k, kn, (u8 *)m + 8, *(i64 *)m, (u8 *)p + 8); return p;
}
static i64 mact_prim(i64 nm, i64 m) { DB_MARK(DB_MAC); return mac_prim(nm, m); }
/* (sig-verify key msg sig): 1 if sig is a valid signature of msg under the public key, else 0, for every input.
 * key: "R" be16(len n) n e, RSASSA-PKCS1-v1_5 with SHA-256 (JWS RS256), n of 2048 to 4096 bits; or "E" 04 X Y,
 * ECDSA on P-256 with SHA-256 (ES256), sig the 64 bytes r || s; or "D" and the 32 bytes of an Ed25519 key.  Verification only: a public key is data, so it is
 * a value (lib/jwt.pure builds it from a JWK).  In SMT an uninterpreted function: proofs reason about what a program
 * does with the answer, never about the answer. */
static i64 sigv_prim(i64 k, i64 m, i64 sg) {
    size_t kn = *(i64 *)k, sn = *(i64 *)sg; const u8 *kp = (u8 *)k + 8, *sp = (u8 *)sg + 8; u8 h[32]; sha256((u8 *)m + 8, *(i64 *)m, h);
    if (kn == 66 && kp[0] == 'E') return sn == 64 && ecdsa_verify(0, kp + 1, 65, h, 32, sp, 32, sp + 32, 32);
    if (kn == 33 && kp[0] == 'D') return sn == 64 && ed25519_verify(kp + 1, (u8 *)m + 8, *(i64 *)m, sp);
    if (kn > 3 && kp[0] == 'R') { size_t nn = (size_t)kp[1] << 8 | kp[2]; if (nn < 256 || nn > 512 || 3 + nn >= kn || kn - 3 - nn > 8 || kp[3] == 0) return 0;
        return rsa_pkcs1_verify(kp + 3, nn, kp + 3 + nn, kn - 3 - nn, 32, h, sp, sn); }
    return 0;
}
static i64 sigvt_prim(i64 k, i64 m, i64 sg) { DB_MARK(DB_SIGV); return sigv_prim(k, m, sg); }
static const u8 *sig_key(i64 nm, const char *who, u8 *tk) {
    i64 nn = *(i64 *)nm; const char *ns = (const char *)nm + 8;
    for (int i = 0; i < sig_nkeys; i++) if ((i64)strlen(sig_keys[i].name) == nn && !memcmp(sig_keys[i].name, ns, nn)) return sig_keys[i].d;
    if (mac_serving) { fprintf(stderr, "pure serve: (%s \"%.*s\" ...) has no signing key: pass --key %.*s=FILE with an EC P-256 private key in PEM\n", who, (int)nn, ns, (int)nn, ns); __builtin_trap(); }
    for (u8 c = 0;; c++) { Sha256 s; sha256_init(&s); sha256_up(&s, "pure test signing key ", 22); sha256_up(&s, ns, nn); sha256_up(&s, &c, 1); sha256_fin(&s, tk); if (p256_scalar_ok(tk)) return tk; }
}
static i64 bytes_new(const u8 *p, i64 n) { u64 *c = arena_ctl; i64 r = c[0]; c[0] += 8 + ((n + 7) & ~7); if (c[0] > c[1]) die("arena exhausted"); *(i64 *)r = n; memcpy((u8 *)r + 8, p, n); if (n & 7) memset((u8 *)r + 8 + n, 0, 8 - (n & 7)); return r; }
/* float (docs/float.md): IEEE 754 doubles in a word.  Every operation here is exact or correctly rounded (+ - * /
 * sqrt, the roundings, conversions, strtod), so its result is the same bits on every machine; the C is compiled
 * without contraction (an fma would round once instead of twice).  In proofs they are functions of their inputs'
 * bits (uninterpreted), which is sound because they are deterministic. */
#if defined(__clang__)
#pragma clang fp contract(off)
#else
#pragma GCC optimize("fp-contract=off")
#endif
static double fd(i64 v) { double d; memcpy(&d, &v, 8); return d; }
static i64 df(double d) { i64 v; memcpy(&v, &d, 8); return d != d ? 0x7FF8000000000000LL : v; } /* one NaN: x86-64 makes 0xFFF8..., ARM64 0x7FF8... (src/wasm.c, w_float) */
static double flt_min(double a, double b) { return a != a ? b : b != b ? a : a < b ? a : b; }
static double flt_max(double a, double b) { return a != a ? b : b != b ? a : a > b ? a : b; }
static i64 flt_toi(double a) { return a != a ? 0 : a >= 9223372036854775807.0 ? INT64_MAX : a <= -9223372036854775808.0 ? INT64_MIN : (i64)a; } /* toward zero, saturating, NaN 0 */
/* Ruby's Float#to_s: the shortest digits that read back to the same double; fixed notation for 1e-4 <= |x| < 1e16
 * with at least one digit after the point, else d.ddde+XX */
static void flt_fmt_slow(i64 v, char *o) {
    double x = fd(v); if (x != x) { strcpy(o, "NaN"); return; } if (x == 1.0 / 0.0) { strcpy(o, "Infinity"); return; } if (x == -1.0 / 0.0) { strcpy(o, "-Infinity"); return; }
    char t[40]; int p = 1; for (; p < 17; p++) { snprintf(t, sizeof t, "%.*e", p - 1, x); if (strtod(t, 0) == x) break; } snprintf(t, sizeof t, "%.*e", p - 1, x);
    char dg[24]; int nd = 0, neg = t[0] == '-'; const char *q = t + neg; for (; *q && *q != 'e'; q++) if (*q != '.') dg[nd++] = *q; int e = atoi(q + 1);
    while (nd > 1 && dg[nd - 1] == '0') nd--; char *w = o; if (neg) *w++ = '-';
    if (x == 0) { strcpy(w, "0.0"); return; }
    if (e >= -4 && e < 16) { if (e < 0) { *w++ = '0'; *w++ = '.'; for (int i = 0; i < -e - 1; i++) *w++ = '0'; for (int i = 0; i < nd; i++) *w++ = dg[i]; }
        else { for (int i = 0; i <= e; i++) *w++ = i < nd ? dg[i] : '0'; *w++ = '.'; if (nd > e + 1) for (int i = e + 1; i < nd; i++) *w++ = dg[i]; else *w++ = '0'; }
        *w = 0; return; }
    *w++ = dg[0]; *w++ = '.'; if (nd > 1) for (int i = 1; i < nd; i++) *w++ = dg[i]; else *w++ = '0'; sprintf(w, "e%c%02d", e < 0 ? '-' : '+', e < 0 ? -e : e);
}
static void flt_fmt(i64 v, char *o) { /* the same text, from ry_short (src/float.c) where it gives the same digits */
    double x = fd(v); u64 bits = (u64)v; u64 m = bits & ((1ULL << 52) - 1); int ex = (int)((bits >> 52) & 2047);
    if (ex == 2047 || x == 0 || (m == 0 && ex > 1)) { flt_fmt_slow(v, o); return; }
    u64 d; int p; ry_short(bits, &d, &p);
    char dg[24], r[24]; int nd = 0; while (d) { r[nd++] = (char)('0' + d % 10); d /= 10; } for (int i = 0; i < nd; i++) dg[i] = r[nd - 1 - i];
    int e = p + nd - 1; while (nd > 1 && dg[nd - 1] == '0') nd--;
    char *w = o; if (bits >> 63) *w++ = '-';
    if (e >= -4 && e < 16) { if (e < 0) { *w++ = '0'; *w++ = '.'; for (int i = 0; i < -e - 1; i++) *w++ = '0'; for (int i = 0; i < nd; i++) *w++ = dg[i]; }
        else { for (int i = 0; i <= e; i++) *w++ = i < nd ? dg[i] : '0'; *w++ = '.'; if (nd > e + 1) for (int i = e + 1; i < nd; i++) *w++ = dg[i]; else *w++ = '0'; }
        *w = 0; return; }
    *w++ = dg[0]; *w++ = '.'; if (nd > 1) for (int i = 1; i < nd; i++) *w++ = dg[i]; else *w++ = '0'; sprintf(w, "e%c%02d", e < 0 ? '-' : '+', e < 0 ? -e : e);
}
static i64 ftos_prim(i64 a) { char t[40]; flt_fmt(a, t); return bytes_new((u8 *)t, strlen(t)); }
static i64 stof_prim(i64 s, i64 d) { /* the decimal number in s (float_lit's grammar, or an integer), else d */
    i64 n = *(i64 *)s; if (n < 1 || n > 400 || memchr((u8 *)s + 8, 0, n)) return d; char t[401]; memcpy(t, (u8 *)s + 8, n); t[n] = 0; double x; /* a NUL is not the end of the text: the whole of s must be the number */
    if (float_lit(t, &x)) return df(x); const char *p = t + (t[0] == '-'); if (!*p) return d; for (; *p; p++) if (*p < '0' || *p > '9') return d; return df(strtod(t, 0));
}
static i64 fnan_prim(i64 a) { double x = fd(a); return x != x; }
static i64 itof_prim(i64 a) { return df((double)a); }
static i64 ftoi_prim(i64 a) { return flt_toi(fd(a)); }
static i64 fbits_prim(i64 a) { return a; }
static i64 fadd_prim(i64 x, i64 y) { double a = fd(x), b = fd(y); return df(a + b); }
static i64 fsub_prim(i64 x, i64 y) { double a = fd(x), b = fd(y); return df(a - b); }
static i64 fmul_prim(i64 x, i64 y) { double a = fd(x), b = fd(y); return df(a * b); }
static i64 fdiv_prim(i64 x, i64 y) { double a = fd(x), b = fd(y); return df(a / b); }
static i64 fmin_prim(i64 x, i64 y) { double a = fd(x), b = fd(y); return df(flt_min(a, b)); }
static i64 fmax_prim(i64 x, i64 y) { double a = fd(x), b = fd(y); return df(flt_max(a, b)); }
static i64 fneg_prim(i64 x) { double a = fd(x); return df(-a); }
static i64 fabs_prim(i64 x) { double a = fd(x); return df(fabs(a)); }
static i64 fsqrt_prim(i64 x) { double a = fd(x); return df(sqrt(a)); }
static i64 ffloor_prim(i64 x) { double a = fd(x); return df(floor(a)); }
static i64 fceil_prim(i64 x) { double a = fd(x); return df(ceil(a)); }
static i64 ftrunc_prim(i64 x) { double a = fd(x); return df(trunc(a)); }
static i64 fround_prim(i64 x) { double a = fd(x); return df(round(a)); }
static i64 flt_prim(i64 x, i64 y) { double a = fd(x), b = fd(y); return a < b; }
static i64 fle_prim(i64 x, i64 y) { double a = fd(x), b = fd(y); return a <= b; }
static i64 feq_prim(i64 x, i64 y) { double a = fd(x), b = fd(y); return a == b; }
static i64 faddt_prim(i64 x, i64 y) { DB_MARK(DB_FADD); return fadd_prim(x, y); }
static i64 fsubt_prim(i64 x, i64 y) { DB_MARK(DB_FSUB); return fsub_prim(x, y); }
static i64 fmult_prim(i64 x, i64 y) { DB_MARK(DB_FMUL); return fmul_prim(x, y); }
static i64 fdivt_prim(i64 x, i64 y) { DB_MARK(DB_FDIV); return fdiv_prim(x, y); }
static i64 fmint_prim(i64 x, i64 y) { DB_MARK(DB_FMIN); return fmin_prim(x, y); }
static i64 fmaxt_prim(i64 x, i64 y) { DB_MARK(DB_FMAX); return fmax_prim(x, y); }
static i64 fltt_prim(i64 x, i64 y) { DB_MARK(DB_FLT); return flt_prim(x, y); }
static i64 flet_prim(i64 x, i64 y) { DB_MARK(DB_FLE); return fle_prim(x, y); }
static i64 feqt_prim(i64 x, i64 y) { DB_MARK(DB_FEQ); return feq_prim(x, y); }
static i64 fnegt_prim(i64 x) { DB_MARK(DB_FNEG); return fneg_prim(x); }
static i64 fabst_prim(i64 x) { DB_MARK(DB_FABS); return fabs_prim(x); }
static i64 fsqrtt_prim(i64 x) { DB_MARK(DB_FSQRT); return fsqrt_prim(x); }
static i64 ffloort_prim(i64 x) { DB_MARK(DB_FFLOOR); return ffloor_prim(x); }
static i64 fceilt_prim(i64 x) { DB_MARK(DB_FCEIL); return fceil_prim(x); }
static i64 ftrunct_prim(i64 x) { DB_MARK(DB_FTRUNC); return ftrunc_prim(x); }
static i64 froundt_prim(i64 x) { DB_MARK(DB_FROUND); return fround_prim(x); }
static i64 fnant_prim(i64 a) { DB_MARK(DB_FNAN); return fnan_prim(a); }
static i64 itoft_prim(i64 a) { DB_MARK(DB_ITOF); return itof_prim(a); }
static i64 ftoit_prim(i64 a) { DB_MARK(DB_FTOI); return ftoi_prim(a); }
static i64 fbitst_prim(i64 a) { DB_MARK(DB_FBITS); return a; }
static i64 bitsft_prim(i64 a) { DB_MARK(DB_BITSF); return a; }
static i64 ftost_prim(i64 a) { DB_MARK(DB_FTOS); return ftos_prim(a); }
static i64 stoft_prim(i64 s, i64 d) { DB_MARK(DB_STOF); return stof_prim(s, d); }
static i64 fsin_prim(i64 x) { return df(fm_sin(fd(x))); }
static i64 fsint_prim(i64 x) { DB_MARK(DB_FSIN); return df(fm_sin(fd(x))); }
static i64 fcos_prim(i64 x) { return df(fm_cos(fd(x))); }
static i64 fcost_prim(i64 x) { DB_MARK(DB_FCOS); return df(fm_cos(fd(x))); }
static i64 ftan_prim(i64 x) { return df(fm_tan(fd(x))); }
static i64 ftant_prim(i64 x) { DB_MARK(DB_FTAN); return df(fm_tan(fd(x))); }
static i64 fatan_prim(i64 x) { return df(fm_atan(fd(x))); }
static i64 fatant_prim(i64 x) { DB_MARK(DB_FATAN); return df(fm_atan(fd(x))); }
static i64 fexp_prim(i64 x) { return df(fm_exp(fd(x))); }
static i64 fexpt_prim(i64 x) { DB_MARK(DB_FEXP); return df(fm_exp(fd(x))); }
static i64 flog_prim(i64 x) { return df(fm_log(fd(x))); }
static i64 flogt_prim(i64 x) { DB_MARK(DB_FLOG); return df(fm_log(fd(x))); }
static i64 fatan2_prim(i64 x, i64 y) { return df(fm_atan2(fd(x), fd(y))); }
static i64 fatan2t_prim(i64 x, i64 y) { DB_MARK(DB_FATAN2); return df(fm_atan2(fd(x), fd(y))); }
static i64 fpow_prim(i64 x, i64 y) { return df(fm_pow(fd(x), fd(y))); }
static i64 fpowt_prim(i64 x, i64 y) { DB_MARK(DB_FPOW); return df(fm_pow(fd(x), fd(y))); }
/* (set a i v), (bset s i v): a copy with element i (byte i: v's low byte) replaced, or an unchanged copy when i is
 * out of range.  The in-place forms and the copies are what a loop owning its accumulator compiles to (ast.c, own_loop):
 * same meaning, O(1) a write.  In proofs both are a store under the range guard. */
static i64 acopy_prim(i64 a) { i64 n = *(i64 *)a, r = ord_out(n); memcpy((i64 *)r + 1, (i64 *)a + 1, 8 * n); return r; }
static i64 bcopy_prim(i64 s) { return bytes_new((u8 *)s + 8, *(i64 *)s); }
static i64 seti_prim(i64 a, i64 i, i64 v) { if ((u64)i < (u64)*(i64 *)a) ((i64 *)a)[1 + i] = v; return a; }
static i64 bseti_prim(i64 s, i64 i, i64 v) { if ((u64)i < (u64)*(i64 *)s) ((u8 *)s)[8 + i] = (u8)v; return s; }
static i64 set_prim(i64 a, i64 i, i64 v) { return seti_prim(acopy_prim(a), i, v); }
/* bytes with room: [capacity][len][data], for a loop that owns a bytes accumulator it appends to (production code,
 * codegen.c own_post): the start value is copied into one ("copy bytes room") and each append writes in place,
 * moving to a block of twice the size when full, so n appends cost O(total) instead of O(n * total) */
static i64 broom_new(const u8 *p, i64 n, i64 cap) { i64 *q = db_alloc(16 + ((cap + 7) & ~7)); q[0] = cap; i64 r = (i64)(q + 1); *(i64 *)r = n; memcpy((u8 *)r + 8, p, n); if (n & 7) memset((u8 *)r + 8 + n, 0, 8 - (n & 7)); return r; }
static i64 broom_prim(i64 s) { i64 n = *(i64 *)s; return broom_new((u8 *)s + 8, n, n < 32 ? 64 : 2 * n); }
static i64 bappi_prim(i64 a, i64 b) {
    i64 la = *(i64 *)a, lb = *(i64 *)b, n = la + lb; if (!lb) return a;
    if (n > ((i64 *)a)[-1]) a = broom_new((u8 *)a + 8, la, 2 * n);
    u8 *d = (u8 *)a + 8; memcpy(d + la, (u8 *)b + 8, lb); if (n & 7) memset(d + n, 0, 8 - (n & 7)); *(i64 *)a = n; return a;
}
/* the same for arrays (words): [capacity][len][elements] */
static i64 aroom_new(const i64 *p, i64 n, i64 cap) { i64 *q = db_alloc(16 + 8 * cap); q[0] = cap; q[1] = n; memcpy(q + 2, p, 8 * n); return (i64)(q + 1); }
static i64 aroom_prim(i64 a) { i64 n = *(i64 *)a; return aroom_new((i64 *)a + 1, n, n < 8 ? 16 : 2 * n); }
static i64 aappi_prim(i64 a, i64 b) {
    i64 la = *(i64 *)a, lb = *(i64 *)b, n = la + lb; if (!lb) return a;
    if (n > ((i64 *)a)[-1]) a = aroom_new((i64 *)a + 1, la, 2 * n);
    memcpy((i64 *)a + 1 + la, (i64 *)b + 1, 8 * lb); *(i64 *)a = n; return a;
}
static i64 apushi_prim(i64 a, i64 x) { i64 la = *(i64 *)a; if (la + 1 > ((i64 *)a)[-1]) a = aroom_new((i64 *)a + 1, la, 2 * la + 2); ((i64 *)a)[1 + la] = x; *(i64 *)a = la + 1; return a; }
/* keep in place (src/codegen.c rc_keep): the blocks of values made since m, moved down to m, and the arena given back
 * after them.  Copied as a tree: a value that shares blocks so much that it would take more than half of what is there,
 * or nests too deep, stays as it is. */
static u8 *kp_b; static size_t kp_n, kp_cap, kp_max; static u64 kp_m, kp_top; static int kp_bad;
static i64 kp_put(const void *b, size_t sz) { /* its offset, or -1 */
    size_t at = kp_n; if (kp_bad || sz > kp_max - at) { kp_bad = 1; return -1; }
    if (at + sz > kp_cap) { size_t c = 2 * (at + sz) + 65536; u8 *q = realloc(kp_b, c); if (!q) { kp_bad = 1; return -1; } kp_b = q; kp_cap = c; }
    memcpy(kp_b + at, b, sz); kp_n += sz; return (i64)at; }
static i64 kp_walk(i64 v, int t, int dep) {
    if (!tkind[t] || (u64)v < kp_m || (u64)v >= kp_top || kp_bad) return v;
    i64 n = *(i64 *)v, at = dep > 500 ? (kp_bad = 1, -1) : kp_put((void *)v, 8 + (t == T_BYTES ? ((size_t)n + 7) & ~(size_t)7 : 8 * (size_t)n)); if (at < 0) return v;
    if (t == T_BYTES) return (i64)kp_m + at;
    const i64 *w = (i64 *)v + 1; Def *r = tkind[t] == 3 ? defs[telem[t]] : 0; const int *ft = r ? r->fty : 0; i64 i0 = 0;
    if (r && r->nv) { ft = r->vfty[w[0]] - 1; i0 = 1; } else if (!r && !tkind[telem[t]]) return (i64)kp_m + at;
    for (i64 i = i0; i < n; i++) { int ct = r ? ft[i] : telem[t]; if (!tkind[ct]) continue; i64 x = kp_walk(w[i], ct, dep + 1); ((i64 *)(kp_b + at))[1 + i] = x; }
    return (i64)kp_m + at;
}
static i64 *kp_st; static size_t kp_scap;
static void kp_room(size_t n) { if (n > kp_scap) { kp_scap = 2 * n + 64; kp_st = realloc(kp_st, kp_scap * 8); if (!kp_st) die("oom"); } }
static void kp_done(void) { memcpy((void *)kp_m, kp_b, kp_n); arena_ctl[0] = kp_m + kp_n; if (kp_cap > 16 << 20) { free(kp_b); kp_b = 0; kp_cap = 0; } }
static i64 keep_prim(i64 v, i64 m, i64 t, i64 p, i64 i) { /* v, a flat's chain v (t -2), or, with p, the elements [v, i] of the array p (answers i + 1) */
    kp_m = m; kp_top = arena_ctl[0]; kp_max = (kp_top - kp_m) / 2; kp_n = 0; kp_bad = 0;
    if (p) { size_t n = (size_t)(i - v + 1); i64 *e = (i64 *)p + 1 + v; kp_room(n); for (size_t k = 0; k < n; k++) kp_st[k] = kp_walk(e[k], (int)t, 0);
        if (!kp_bad) { kp_done(); memcpy(e, kp_st, 8 * n); } return i + 1; }
    i64 r = v;
    if (t == -2) { size_t n = 0; for (; (u64)r >= kp_m && (u64)r < kp_top; r = *(i64 *)r) { kp_room(n + 1); kp_st[n++] = r; }
        while (n && !kp_bad) { i64 *x = (i64 *)kp_st[--n], b[3] = { r, kp_walk(x[1], T_BYTES, 0), x[2] }; r = (i64)kp_m + kp_put(b, 24); } }
    else r = kp_walk(v, (int)t, 0);
    if (kp_bad) return v; kp_done(); return r; }
static i64 bset_prim(i64 s, i64 i, i64 v) { return bseti_prim(bcopy_prim(s), i, v); }
static i64 sett_prim(i64 a, i64 i, i64 v) { DB_MARK(DB_SET); return set_prim(a, i, v); }
static i64 bsett_prim(i64 s, i64 i, i64 v) { DB_MARK(DB_BSET); return bset_prim(s, i, v); }
static i64 setit_prim(i64 a, i64 i, i64 v) { DB_MARK(DB_SETI); return seti_prim(a, i, v); }
static i64 bsetit_prim(i64 s, i64 i, i64 v) { DB_MARK(DB_BSETI); return bseti_prim(s, i, v); }
static i64 acopyt_prim(i64 a) { DB_MARK(DB_ACOPY); return acopy_prim(a); }
static i64 bcopyt_prim(i64 s) { DB_MARK(DB_BCOPY); return bcopy_prim(s); }
static i64 sign_prim(i64 nm, i64 m) { u8 tk[32], sig[64]; p256_sign(sig_key(nm, "sign", tk), (u8 *)m + 8, *(i64 *)m, sig); return bytes_new(sig, 64); }
static i64 signt_prim(i64 nm, i64 m) { DB_MARK(DB_SIGN); return sign_prim(nm, m); }
static i64 pubkey_prim(i64 nm) { u8 tk[32], pub[65]; p256_pub(sig_key(nm, "public-key", tk), pub); return bytes_new(pub, 65); }
static i64 pubkeyt_prim(i64 nm) { DB_MARK(DB_PUBKEY); return pubkey_prim(nm); }
/* Crypto on keys that are values (keys the program may see: a webhook's signing secret, a Web Push subscription's
 * keys, an ephemeral key drawn from entropy).  Each is a pure function of its arguments, so tests and the RFC
 * vectors pin it exactly; malformed keys answer "" rather than trap. */
static i64 hmac_prim(i64 k, i64 m) { u8 o[32]; hmac256((u8 *)k + 8, *(i64 *)k, (u8 *)m + 8, *(i64 *)m, o); return bytes_new(o, 32); }
static i64 hmact_prim(i64 k, i64 m) { DB_MARK(DB_HMAC); return hmac_prim(k, m); }
static i64 sha256_prim(i64 m) { u8 o[32]; sha256((u8 *)m + 8, *(i64 *)m, o); return bytes_new(o, 32); }
static i64 sha256t_prim(i64 m) { DB_MARK(DB_SHA256); return sha256_prim(m); }
/* (sha256-more st m): st "" or a state as sha256_load reads it (any other value counts as ""), then m; (sha256-end st) */
static void sha256_of_st(i64 st, Sha256 *S) { const u8 *p = (const u8 *)st + 8; i64 n = *(i64 *)st; u64 cnt = 0; for (int i = 0; n >= 40 && i < 8; i++) cnt = cnt << 8 | p[32 + i];
    sha256_init(S); if (n < 40 || n != 40 + (i64)(cnt % 64)) return; u32 h[8]; for (int i = 0; i < 8; i++) h[i] = (u32)p[4 * i] << 24 | (u32)p[4 * i + 1] << 16 | (u32)p[4 * i + 2] << 8 | p[4 * i + 3];
    sha256_load(S, h, cnt, p + 40); }
static i64 sha256m_prim(i64 st, i64 m) { Sha256 S; sha256_of_st(st, &S); sha256_up(&S, (u8 *)m + 8, *(i64 *)m); u32 h[8]; u64 cnt; u8 o[104];
    sha256_save(&S, h, &cnt, o + 40); for (int i = 0; i < 8; i++) { o[4 * i] = h[i] >> 24; o[4 * i + 1] = h[i] >> 16; o[4 * i + 2] = h[i] >> 8; o[4 * i + 3] = h[i]; } for (int i = 0; i < 8; i++) o[32 + i] = cnt >> (56 - 8 * i);
    return bytes_new(o, 40 + cnt % 64); }
static i64 sha256mt_prim(i64 st, i64 m) { DB_MARK(DB_SHA256M); return sha256m_prim(st, m); }
static i64 sha256e_prim(i64 st) { Sha256 S; sha256_of_st(st, &S); u8 o[32]; sha256_fin(&S, o); return bytes_new(o, 32); }
static i64 sha256et_prim(i64 st) { DB_MARK(DB_SHA256E); return sha256e_prim(st); }
static i64 md_prim(int alg, i64 m) { u8 o[20]; md_hash(alg, (u8 *)m + 8, *(i64 *)m, o); return bytes_new(o, alg); }
static i64 hmd_prim(int alg, i64 k, i64 m) { u8 o[20]; hmac_md(alg, (u8 *)k + 8, *(i64 *)k, (u8 *)m + 8, *(i64 *)m, o); return bytes_new(o, alg); }
static i64 md5_prim(i64 m) { return md_prim(16, m); }
static i64 md5t_prim(i64 m) { DB_MARK(DB_MD5); return md_prim(16, m); }
static i64 sha1_prim(i64 m) { return md_prim(20, m); }
static i64 sha1t_prim(i64 m) { DB_MARK(DB_SHA1); return md_prim(20, m); }
static i64 hmd5_prim(i64 k, i64 m) { return hmd_prim(16, k, m); }
static i64 hmd5t_prim(i64 k, i64 m) { DB_MARK(DB_HMD5); return hmd_prim(16, k, m); }
static i64 hsha1_prim(i64 k, i64 m) { return hmd_prim(20, k, m); }
static i64 hsha1t_prim(i64 k, i64 m) { DB_MARK(DB_HSHA1); return hmd_prim(20, k, m); }
/* (mac-sha1 name msg): HMAC-SHA1 under the same held key, for verifiers that peers fixed on SHA-1 (Rails' message_verifier, whose
   tokens a port must keep accepting); the key stays unreadable as with mac. */
static i64 mac1_prim(i64 nm, i64 m) { u8 tk[32], o[20]; int kn = 0; const u8 *k = mac_key(nm, &kn, tk); hmac_md(20, k, kn, (u8 *)m + 8, *(i64 *)m, o); return bytes_new(o, 20); }
static i64 mac1t_prim(i64 nm, i64 m) { DB_MARK(DB_MAC1); return mac1_prim(nm, m); }
/* (scrypt password salt cost): 32 bytes of scrypt (RFC 7914) for password hashes, cost = ln | r << 8 | p << 16 (N = 2^ln).
 * Memory-hard: argon2id is not in AWS-LC, and scrypt is the memory-hard function it carries (OWASP lists both).
 * Parameters outside 1 <= ln <= 20, 1 <= r <= 32, 1 <= p <= 16, r 2^ln <= 2^21 (256 MiB) and p r 2^ln <= 2^23 answer "",
 * so the primitive is total and its cost bounded; the same test is the contract's length (fx_uf). */
static int scrypt_ok(i64 c) { i64 ln = c & 255, r = (c >> 8) & 255, p = (c >> 16) & 255; return !(c >> 24) && ln >= 1 && ln <= 20 && r >= 1 && r <= 32 && p >= 1 && p <= 16 && (r << ln) <= (1 << 21) && p * (r << ln) <= (1 << 23); }
static i64 scrypt_prim(i64 pw, i64 sa, i64 c) { u8 o[32]; if (!scrypt_ok(c)) return bytes_new(o, 0); scrypt_kdf((u8 *)pw + 8, *(i64 *)pw, (u8 *)sa + 8, *(i64 *)sa, c & 255, (c >> 8) & 255, (c >> 16) & 255, o, 32); i64 r = bytes_new(o, 32); memset(o, 0, 32); return r; }
static i64 scryptt_prim(i64 pw, i64 sa, i64 c) { DB_MARK(DB_SCRYPT); return scrypt_prim(pw, sa, c); }
static i64 inflt_prim(i64 s, i64 o, i64 m) { DB_MARK(DB_INFL); return inflate_prim(s, o, m); }
static i64 deflt_prim(i64 s, i64 l) { DB_MARK(DB_DEFL); return deflate_prim(s, l); }
static i64 crc32t_prim(i64 c, i64 s) { DB_MARK(DB_CRC32); return crc32_prim(c, s); }
static i64 brott_prim(i64 s, i64 q) { DB_MARK(DB_BROT); return brotli_prim(s, q); }
static i64 ecdh_prim(i64 d, i64 q) { u8 z[32]; if (*(i64 *)d != 32 || !p256_ecdh((u8 *)d + 8, (u8 *)q + 8, *(i64 *)q, z)) return bytes_new(z, 0); return bytes_new(z, 32); }
static i64 ecdht_prim(i64 d, i64 q) { DB_MARK(DB_ECDH); return ecdh_prim(d, q); }
static i64 ecpub_prim(i64 d) { u8 q[65]; if (*(i64 *)d != 32 || !p256_pub((u8 *)d + 8, q)) return bytes_new(q, 0); return bytes_new(q, 65); }
static i64 ecpubt_prim(i64 d) { DB_MARK(DB_ECPUB); return ecpub_prim(d); }
static i64 gcm_prim(i64 k, i64 iv, i64 m) { /* AES-128-GCM, no associated data: ciphertext ++ 16-byte tag; "" unless a 16-byte key and 12-byte nonce */
    if (*(i64 *)k != 16 || *(i64 *)iv != 12) return bytes_new((u8 *)"", 0); i64 n = *(i64 *)m; u64 *c = arena_ctl; i64 r = c[0]; c[0] += 8 + ((n + 16 + 7) & ~7); if (c[0] > c[1]) __builtin_trap();
    *(i64 *)r = n + 16; Gcm g; gcm_init(&g, (u8 *)k + 8); gcm_seal(&g, (u8 *)iv + 8, 0, 0, (u8 *)m + 8, n, (u8 *)r + 8); if ((n + 16) & 7) memset((u8 *)r + 8 + n + 16, 0, 8 - ((n + 16) & 7)); return r;
}
static i64 gcmt_prim(i64 k, i64 iv, i64 m) { DB_MARK(DB_GCM); return gcm_prim(k, iv, m); }
/* ---- encrypted fields (docs/encryption.md).  (encrypt name ctx plain): AES-256-GCM under a key the runtime holds,
 * like mac's, so the key never becomes a value.  Output: 01 kid(4) nonce(12) ciphertext tag(16), 33 bytes over the
 * plaintext; the associated data is 01 kid ctx, so a value only decrypts under the ctx it was made for (a table
 * binds each field to its table, field and row: a ciphertext copied to another row or column does not open).
 * The nonce is HMAC(nonce key, ctx, plain), a synthetic IV: the function is deterministic, so tests stay pure
 * functions of the code and no entropy is threaded through, and nonces repeat only where (ctx, plain) does, which
 * gives the same ciphertext and reveals only that equality (with a constant ctx that is deterministic encryption,
 * usable as a lookup key).  (decrypt name ctx c): "" if c does not open under any key held for name, else 01 plain
 * when it opened under the current key (the last --key given for the name) and 02 plain under an older one, so a
 * sweep can re-encrypt stale values: key rotation is --key N=NEW after --key N=OLD, then a re-save of each row. */
static i64 bytes_alloc(i64 n) { u64 *c = arena_ctl; i64 r = c[0]; c[0] += 8 + ((n + 7) & ~7); if (c[0] > c[1]) die("arena exhausted"); *(i64 *)r = n; if (n & 7) memset((u8 *)r + 8 + (n & ~7), 0, 8); return r; }
static void fk_derive(const u8 *k, int kn, u8 *ek, u8 *nk, u8 *kid) { u8 t[32]; hmac256(k, kn, "pure encrypt key", 16, ek); hmac256(k, kn, "pure encrypt nonce", 18, nk); hmac256(k, kn, "pure encrypt id", 15, t); memcpy(kid, t, 4); }
/* what fk_derive and the cipher's setup make of a key, kept for the last few: a row with two encrypted columns read in a
 * loop spent more on this than on opening them.  It sits beside the keys themselves (mac_keys), in the same process. */
typedef struct { int kn; u8 k[64], ek[32], nk[32], kid[4]; Gcm g; } Fk;
static Fk *fk_of(const u8 *k, int kn, Fk *own) {
    static Fk c[8]; static int at; for (int i = 0; i < 8; i++) if (c[i].kn == kn && kn <= 64 && !memcmp(c[i].k, k, kn)) return &c[i];
    Fk *f = kn && kn <= 64 ? &c[at++ & 7] : own; f->kn = 0; fk_derive(k, kn, f->ek, f->nk, f->kid); gcm_init256(&f->g, f->ek); if (f != own) { memcpy(f->k, k, kn); f->kn = kn; } return f; }
/* the keys held for name, oldest first; outside pure serve the one fixed public key derived from the name (as mac's) */
static int keys_for(i64 nm, const char *who, const u8 **k, int *kn, u8 *tk) {
    i64 nn = *(i64 *)nm; const char *ns = (const char *)nm + 8; int c = 0;
    for (int i = 0; i < mac_nkeys; i++) if ((i64)strlen(mac_keys[i].name) == nn && !memcmp(mac_keys[i].name, ns, nn)) { if (c == 16) { memmove(k, k + 1, 15 * sizeof *k); memmove(kn, kn + 1, 15 * sizeof *kn); c--; } k[c] = mac_keys[i].key; kn[c++] = mac_keys[i].n; }
    if (c) return c;
    if (mac_serving) { fprintf(stderr, "pure: (%s \"%.*s\" ...) has no key: pass --key %.*s=FILE\n", who, (int)nn, ns, (int)nn, ns); __builtin_trap(); }
    Sha256 s; sha256_init(&s); sha256_up(&s, "pure test key ", 14); sha256_up(&s, ns, nn); sha256_fin(&s, tk); k[0] = tk; kn[0] = 32; return 1;
}
static i64 enc_prim(i64 nm, i64 cx, i64 m) {
    const u8 *k[16]; int kn[16]; u8 tk[32], iv[32]; int c = keys_for(nm, "encrypt", k, kn, tk); Fk own, *f = fk_of(k[c - 1], kn[c - 1], &own);
    i64 n = *(i64 *)m, cn = *(i64 *)cx; u8 *t = xmalloc(16 + cn + n); wbe64(t, (u64)cn); memcpy(t + 8, (u8 *)cx + 8, cn); memcpy(t + 8 + cn, (u8 *)m + 8, n); hmac256(f->nk, 32, t, 8 + cn + n, iv);
    i64 r = bytes_alloc(33 + n); u8 *o = (u8 *)r + 8; o[0] = 1; memcpy(o + 1, f->kid, 4); memcpy(o + 5, iv, 12);
    memcpy(t, o, 5); memcpy(t + 5, (u8 *)cx + 8, cn); gcm_seal(&f->g, iv, t, 5 + cn, (u8 *)m + 8, n, o + 17);
    u8 *back = xmalloc(n + 1); if (!gcm_open(&f->g, iv, t, 5 + cn, o + 17, n + 16, back) || memcmp(back, (u8 *)m + 8, n)) fx_broke("encrypt", "what it sealed does not open"); /* the decrypt law (fx_smt_call) */
    memset(back, 0, n); free(back); free(t); if (f == &own) memset(&own, 0, sizeof own); return r;
}
static i64 dec_prim(i64 nm, i64 cx, i64 cv) {
    const u8 *k[16]; int kn[16]; u8 tk[32]; Fk own, *f; int c = keys_for(nm, "decrypt", k, kn, tk); i64 n = *(i64 *)cv, cn = *(i64 *)cx; const u8 *p = (u8 *)cv + 8;
    if (n < 33 || p[0] != 1) return bytes_alloc(0);
    u8 *t = xmalloc(8 + cn + n); memcpy(t, p, 5); memcpy(t + 5, (u8 *)cx + 8, cn); i64 r = 0;
    for (int i = c - 1; i >= 0 && !r; i--) { f = fk_of(k[i], kn[i], &own); if (memcmp(f->kid, p + 1, 4)) continue;
        u8 *o = t + 5 + cn; if (gcm_open(&f->g, p + 5, t, 5 + cn, p + 17, n - 17, o + 1)) { o[0] = i == c - 1 ? 1 : 2; r = bytes_new(o, n - 32); } }
    memset(&own, 0, sizeof own); free(t); return r ? r : bytes_alloc(0);
}
/* (decrypt-hkdf384 name salt info c): c = nonce(12) ciphertext tag(16), AES-256-GCM without associated data, under
 * the key HKDF-SHA384(the key held for name, salt, info, 32 bytes): 01 plain, or "".  That is Lockbox's column
 * encryption (key per table and column from one master key), so data encrypted by a Rails app can be read once at
 * import and encrypted again with encrypt (lib/lockbox.pure).  A key file of 64 hex digits is decoded, as Lockbox
 * reads its master key. */
static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
/* the master key held for name: how many of its bytes are in ikm (64) */
static int hkd_master(i64 nm, const char *who, u8 *ikm) {
    i64 nn = *(i64 *)nm; const char *ns = (const char *)nm + 8; u8 tk[32]; int ikn = 0;
    for (int i = 0; i < mac_nkeys; i++) if ((i64)strlen(mac_keys[i].name) == nn && !memcmp(mac_keys[i].name, ns, nn)) { int ok = mac_keys[i].rawn == 64; for (int j = 0; ok && j < 64; j++) ok = hexv(mac_keys[i].raw[j]) >= 0;
        if (ok) { for (int j = 0; j < 32; j++) ikm[j] = hexv(mac_keys[i].raw[2 * j]) << 4 | hexv(mac_keys[i].raw[2 * j + 1]); ikn = 32; } else { memcpy(ikm, mac_keys[i].raw, mac_keys[i].rawn); ikn = mac_keys[i].rawn; } }
    if (!ikn) { const u8 *k[16]; int kn[16]; keys_for(nm, who, k, kn, tk); memcpy(ikm, k[0], 32); ikn = 32; }
    return ikn;
}
static i64 dech_prim(i64 nm, i64 sa, i64 in, i64 cv) {
    u8 ikm[64]; int ikn = hkd_master(nm, "decrypt-hkdf384", ikm); i64 n = *(i64 *)cv, inn = *(i64 *)in;
    if (n < 28 || inn > 256) { memset(ikm, 0, sizeof ikm); return bytes_alloc(0); }
    u8 key[32]; hkdf_n(48, ikm, ikn, (u8 *)sa + 8, *(i64 *)sa, (u8 *)in + 8, inn, key, 32); memset(ikm, 0, sizeof ikm);
    u8 *o = xmalloc(n); Gcm g; gcm_init256(&g, key); i64 r = gcm_open(&g, (u8 *)cv + 8, 0, 0, (u8 *)cv + 8 + 12, n - 12, o + 1) ? (o[0] = 1, bytes_new(o, n - 27)) : bytes_alloc(0);
    memset(key, 0, 32); memset(&g, 0, sizeof g); free(o); return r;
}
/* (encrypt-hkdf384 name salt info m): what decrypt-hkdf384 opens, nonce(12) ciphertext tag(16), for handing data back to
 * the system it came from; "" when info is over 256 bytes.  The nonce is synthetic as encrypt's is: HMAC of the plaintext
 * under a nonce key derived beside the cipher's, so it repeats only where the key and the plaintext do. */
static i64 ench_prim(i64 nm, i64 sa, i64 in, i64 m) {
    u8 ikm[64], key[32], nk[32], iv[32]; int ikn = hkd_master(nm, "encrypt-hkdf384", ikm); i64 n = *(i64 *)m, inn = *(i64 *)in;
    if (inn > 256) { memset(ikm, 0, sizeof ikm); return bytes_alloc(0); }
    hkdf_n(48, ikm, ikn, (u8 *)sa + 8, *(i64 *)sa, (u8 *)in + 8, inn, key, 32); memset(ikm, 0, sizeof ikm);
    hmac256(key, 32, "pure hkdf384 nonce", 18, nk); hmac256(nk, 32, (u8 *)m + 8, n, iv);
    i64 r = bytes_alloc(28 + n); u8 *o = (u8 *)r + 8; memcpy(o, iv, 12); Gcm g; gcm_init256(&g, key); gcm_seal(&g, iv, 0, 0, (u8 *)m + 8, n, o + 12);
    memset(key, 0, 32); memset(nk, 0, 32); memset(&g, 0, sizeof g); return r;
}
/* (gcm-seal name nonce msg), (gcm-open name nonce c): AES-256-GCM as another system defined it, no associated data:
 * the key is the first 32 bytes held for name as they are (encrypt derives its own), the nonce the caller's 12 bytes,
 * c = ciphertext tag(16).  For formats a port must share with the system it replaces while both run (Rails' encrypted
 * cookies).  A nonce must never repeat under a key: draw it from entropy.  seal: "" unless the nonce is 12 bytes;
 * open: 01 plain under any key held for name (rotation, as decrypt), or "". */
static i64 gcms_prim(i64 nm, i64 iv, i64 m) {
    const u8 *k[16]; int kn[16]; u8 tk[32]; int c = keys_for(nm, "gcm-seal", k, kn, tk); i64 n = *(i64 *)m; if (*(i64 *)iv != 12) return bytes_alloc(0);
    i64 r = bytes_alloc(n + 16); Gcm g; gcm_init256(&g, k[c - 1]); gcm_seal(&g, (u8 *)iv + 8, 0, 0, (u8 *)m + 8, n, (u8 *)r + 8); memset(&g, 0, sizeof g); return r;
}
static i64 gcmo_prim(i64 nm, i64 iv, i64 cv) {
    const u8 *k[16]; int kn[16]; u8 tk[32]; int c = keys_for(nm, "gcm-open", k, kn, tk); i64 n = *(i64 *)cv, r = 0; if (*(i64 *)iv != 12 || n < 16) return bytes_alloc(0);
    u8 *o = xmalloc(n); for (int i = c - 1; i >= 0 && !r; i--) { Gcm g; gcm_init256(&g, k[i]); if (gcm_open(&g, (u8 *)iv + 8, 0, 0, (u8 *)cv + 8, n, o + 1)) { o[0] = 1; r = bytes_new(o, n - 15); } memset(&g, 0, sizeof g); }
    free(o); return r ? r : bytes_alloc(0);
}
static i64 encht_prim(i64 nm, i64 sa, i64 in, i64 m) { DB_MARK(DB_ENCH); return ench_prim(nm, sa, in, m); }
static i64 gcmst_prim(i64 nm, i64 iv, i64 m) { DB_MARK(DB_GCMS); return gcms_prim(nm, iv, m); }
static i64 gcmot_prim(i64 nm, i64 iv, i64 cv) { DB_MARK(DB_GCMO); return gcmo_prim(nm, iv, cv); }
static i64 enct_prim(i64 nm, i64 cx, i64 m) { DB_MARK(DB_ENC); return enc_prim(nm, cx, m); }
static i64 dect_prim(i64 nm, i64 cx, i64 cv) { DB_MARK(DB_DEC); return dec_prim(nm, cx, cv); }
static i64 decht_prim(i64 nm, i64 sa, i64 in, i64 cv) { DB_MARK(DB_DECH); return dech_prim(nm, sa, in, cv); }
/* ---- the write log of `pure serve`: what a handler observed of its snapshot, as closed intervals (0: unbounded),
 * so that a handler raced by other commits can keep its result when none of them touched what it read or wrote
 * (src/host.c, src/dbstore.c dbs_conflict).  Production code calls these instead of the plain primitives.  The
 * keys are the handler's own blocks or keys inside pinned nodes, alive until the request's arena is reset
 * (or copied, db_lk).  Puts and deletes are logged too: a blind write to a key another commit changed is a
 * conflict, which keeps the replayed write set equal to what a rerun would write. */
#define DB_WLOG (1 << 20) /* pages are touched only as a log grows, and given back by the next one */
static i64 db_wlog[2 * DB_WLOG]; static int db_wlog_n; static int db_wlog_full; static int db_wlog_sorted; /* db_wl_sort's n */
/* the keys it put or deleted, in order: the candidates for its write set (src/host.c); full also after db-empty,
 * whose result can drop keys nobody wrote */
#define DB_WKEYS 64
static i64 db_wkeys[DB_WKEYS]; static int db_wkn, db_wk_full;
/* a loop's step may give back the memory a key it read lies in (ARENA[2], src/codegen.c rc_scalar), so a key in the arena
 * is logged as a copy; one inside a pinned node or a literal stays put.  Out of room counts as a full log. */
#define DB_LKB (64 << 20)
static u8 db_lkb[DB_LKB] __attribute__((aligned(8))); static size_t db_lkn;
static i64 db_lk(i64 k) {
    if (!arena_ctl[2] || (u64)k - (u64)arena_base >= arena_size) return k;
    size_t l = 8 + (size_t)*(i64 *)k, r = (l + 7) & ~(size_t)7; if (r > DB_LKB - db_lkn) { db_wlog_full = db_wk_full = 1; return 0; }
    u8 *p = db_lkb + db_lkn; memcpy(p, (void *)k, l); db_lkn += r; return (i64)p; }
static inline void db_wk(i64 k) { if (db_wkn == DB_WKEYS) db_wk_full = 1; else { k = db_lk(k); if (!db_wk_full) db_wkeys[db_wkn++] = k; } }
static inline void db_wl(i64 lo, i64 hi) { if (db_wlog_n == DB_WLOG) { db_wlog_full = 1; return; } if (db_wlog_full) return;
    if (!db_wlog_n && !db_wkn) db_lkn = 0; /* a new log */ int one = lo == hi; lo = db_lk(lo); hi = one ? lo : db_lk(hi); if (db_wlog_full) return; db_wlog[2 * db_wlog_n] = lo; db_wlog[2 * db_wlog_n + 1] = hi; db_wlog_n++; }
static i64 dbl_empty(void) { db_wl(0, 0); db_wk_full = 1; return 0; } /* a result built from scratch can ignore the snapshot entirely: never rebased */
static i64 dbl_put(i64 d, i64 k, i64 v) { db_wl(k, k); db_wk(k); return db_put(d, k, v); }
static i64 dbl_del(i64 d, i64 k) { db_wl(k, k); db_wk(k); return db_del(d, k); }
/* the key a position was just answered with (dbn_key), still in its leaf: T.nth and the index walks get its row next */
static struct { int ep, n, ix; DN *leaf; u8 k[48]; } dbn_l; static i64 dbn_root; static int dbn_ep = 1;
static i64 dbl_get(i64 d, i64 k, i64 x) {
    if (d == dbn_root && dbn_l.ep == dbn_ep && *(i64 *)k == dbn_l.n && !memcmp((u8 *)k + 8, dbn_l.k, dbn_l.n)) return dv(dbn_l.leaf, dbn_l.ix); /* in the interval its position logged */
    db_wl(k, k); return db_get(d, k, x); }
static i64 dbl_has(i64 d, i64 k) { db_wl(k, k); return db_has(d, k); }
static i64 dbl_seek(i64 d, i64 k, i64 x) { i64 r = db_seek(d, k, 0); db_wl(k, r); return r ? r : x; }
static i64 dbl_count(i64 d) { db_wl(0, 0); return db_count(d); }
static i64 dbl_next(i64 d, i64 k, i64 x) { i64 r = db_next(d, k, 0); db_wl(k, r); return r ? r : x; }
static i64 dbl_prev(i64 d, i64 k, i64 x) { i64 r = db_prev(d, k, 0); db_wl(r, k); return r ? r : x; }
static i64 dbl_rank(i64 d, i64 k) { db_wl(0, k); return db_rank(d, k); }
static i64 dbl_nth(i64 d, i64 i, i64 x) { i64 r = db_nth(d, i, 0); db_wl(0, r); return r ? r : x; }
static void db_wl_new(void) { if (db_wlog_n > 1 << 16) madvise((void *)(((u64)db_wlog + 4095) & ~4095ULL), sizeof db_wlog - 4096, MADV_DONTNEED);
    if (db_lkn > 4 << 20) { madvise((void *)(((u64)db_lkb + 4095) & ~4095ULL), sizeof db_lkb - 4096, MADV_DONTNEED); db_lkn = 0; }
    db_wlog_n = db_wlog_full = db_wlog_sorted = db_wkn = db_wk_full = 0; }
/* closed intervals in order of low end, overlaps joined, so that meeting them is a binary search */
static int db_iv_cmp(const void *a, const void *b) { i64 x = *(i64 *)a, y = *(i64 *)b; return x == y ? 0 : !x ? -1 : !y ? 1 : kcmp(x, y); }
static int db_iv_join(i64 *v, int n) {
    if (!n) return 0; int m = 0; qsort(v, n, 16, db_iv_cmp);
    for (int i = 1; i < n; i++) { i64 *e = &v[2 * m], lo = v[2 * i], hi = v[2 * i + 1];
        if (!e[1] || !lo || kcmp(lo, e[1]) <= 0) { if (e[1] && (!hi || kcmp(hi, e[1]) > 0)) e[1] = hi; } else { m++; v[2 * m] = lo; v[2 * m + 1] = hi; } }
    return m + 1; }
static int db_iv_meets(const i64 *v, int n, i64 k) { int a = 0, b = n; while (a < b) { int c = (a + b) / 2; i64 lo = v[2 * c]; if (!lo || kcmp(lo, k) <= 0) a = c + 1; else b = c; }
    return a && (!v[2 * a - 1] || kcmp(k, v[2 * a - 1]) <= 0); }
static int db_wl_why, db_wl_wn; static i64 *db_wl_w; /* PURE_RERUNS: the log in the order of reading, to name the read that a commit met */
static void db_wl_sort(void) { /* a long log, before the commit lock is taken */
    if (db_wlog_full) return;
    if (db_wl_why) { free(db_wl_w); db_wl_w = xmalloc(16 * (size_t)db_wlog_n + 16); memcpy(db_wl_w, db_wlog, 16 * (size_t)db_wlog_n); db_wl_wn = db_wlog_n; }
    db_wlog_sorted = db_wlog_n = db_iv_join(db_wlog, db_wlog_n); }
static int db_wl_in(i64 *e, i64 k) { return (!e[0] || kcmp(e[0], k) <= 0) && (!e[1] || kcmp(k, e[1]) <= 0); }
static int db_wlog_meets(i64 k) {
    if (db_wlog_full) return 1;
    if (db_wlog_sorted && db_wlog_sorted == db_wlog_n) return db_iv_meets(db_wlog, db_wlog_n, k);
    for (int i = 0; i < db_wlog_n; i++) { i64 lo = db_wlog[2 * i], hi = db_wlog[2 * i + 1]; if ((!lo || kcmp(lo, k) <= 0) && (!hi || kcmp(k, hi) <= 0)) return 1; }
    return 0;
}
/* blobs and presigned URLs (src/blob.c, after the outgoing transport it signs with) */
static i64 blob_of_prim(i64 b); static i64 blob_oft_prim(i64 b); static i64 blob_read_prim(i64 r, i64 o, i64 n); static i64 blob_readt_prim(i64 r, i64 o, i64 n);
static i64 blob_find_prim(i64 r, i64 p, i64 f); static i64 file_ref_prim(i64 n, i64 p); static i64 file_reft_prim(i64 n, i64 p); static i64 blob_findt_prim(i64 r, i64 p, i64 f); static i64 presign_prim(i64 n, i64 t, i64 a); static i64 presignt_prim(i64 n, i64 t, i64 a);
static const char *dbn_name[3] = { "table.count-in", "table.nth-from", "table.nth-before" };
static void db_init(void) {
    static const struct { const char *name; void *p, *t; int np, pty[4], rty; } P[DB_NPRIM] = {
        [DB_EMPTY] = { "db-empty", db_empty, dbt_empty, 0, { 0 }, T_DB },
        [DB_PUT] = { "db-put", db_put, dbt_put, 3, { T_DB, T_BYTES, T_BYTES }, T_DB },
        [DB_DEL] = { "db-del", db_del, dbt_del, 2, { T_DB, T_BYTES }, T_DB },
        [DB_GET] = { "db-get", db_get, dbt_get, 3, { T_DB, T_BYTES, T_BYTES }, T_BYTES },
        [DB_HAS] = { "db-has", db_has, dbt_has, 2, { T_DB, T_BYTES }, T_INT },
        [DB_SEEK] = { "db-seek", db_seek, dbt_seek, 3, { T_DB, T_BYTES, T_BYTES }, T_BYTES },
        [DB_COUNT] = { "db-count", db_count, dbt_count, 1, { T_DB }, T_INT },
        [DB_NEXT] = { "db-next", db_next, dbt_next, 3, { T_DB, T_BYTES, T_BYTES }, T_BYTES },
        [DB_PREV] = { "db-prev", db_prev, dbt_prev, 3, { T_DB, T_BYTES, T_BYTES }, T_BYTES },
        [DB_RANK] = { "db-rank", db_rank, dbt_rank, 2, { T_DB, T_BYTES }, T_INT },
        [DB_NTH] = { "db-nth", db_nth, dbt_nth, 3, { T_DB, T_INT, T_BYTES }, T_BYTES },
        [DB_B3] = { "blake3", b3_prim, b3t_prim, 1, { T_BYTES }, T_BYTES },
        [DB_FNIL] = { "flat nil", fl_nil, flt_nil, 0, { 0 }, T_BYTES },
        [DB_FLINK] = { "flat link", fl_link, flt_link, 2, { T_BYTES, T_BYTES }, T_BYTES },
        [DB_FJOIN] = { "flat join", fl_join, flt_join, 1, { T_BYTES }, T_BYTES },
        [DB_MAC] = { "mac", mac_prim, mact_prim, 2, { T_BYTES, T_BYTES }, T_BYTES },
        [DB_BLOB_OF] = { "blob-of", blob_of_prim, blob_oft_prim, 1, { T_BYTES }, T_BYTES },
        [DB_BLOB_READ] = { "blob-read", blob_read_prim, blob_readt_prim, 3, { T_BYTES, T_INT, T_INT }, T_BYTES },
        [DB_BLOB_FIND] = { "blob-find", blob_find_prim, blob_findt_prim, 3, { T_BYTES, T_BYTES, T_INT }, T_INT },
        [DB_PRESIGN] = { "presign", presign_prim, presignt_prim, 3, { T_BYTES, T_BYTES, T_INT }, T_BYTES },
        [DB_SAME] = { "bytes-same", same_prim, samet_prim, 2, { T_BYTES, T_BYTES }, T_INT },
        [DB_FILE_REF] = { "file-ref", file_ref_prim, file_reft_prim, 2, { T_BYTES, T_BYTES }, T_BYTES },
        [DB_SIGV] = { "sig-verify", sigv_prim, sigvt_prim, 3, { T_BYTES, T_BYTES, T_BYTES }, T_INT },
        [DB_SIGN] = { "sign", sign_prim, signt_prim, 2, { T_BYTES, T_BYTES }, T_BYTES },
        [DB_PUBKEY] = { "public-key", pubkey_prim, pubkeyt_prim, 1, { T_BYTES }, T_BYTES },
        [DB_HMAC] = { "hmac-sha256", hmac_prim, hmact_prim, 2, { T_BYTES, T_BYTES }, T_BYTES },
        [DB_SHA256] = { "sha256", sha256_prim, sha256t_prim, 1, { T_BYTES }, T_BYTES },
        [DB_SHA256M] = { "sha256-more", sha256m_prim, sha256mt_prim, 2, { T_BYTES, T_BYTES }, T_BYTES },
        [DB_SHA256E] = { "sha256-end", sha256e_prim, sha256et_prim, 1, { T_BYTES }, T_BYTES },
        [DB_MD5] = { "md5", md5_prim, md5t_prim, 1, { T_BYTES }, T_BYTES },
        [DB_HMD5] = { "hmac-md5", hmd5_prim, hmd5t_prim, 2, { T_BYTES, T_BYTES }, T_BYTES },
        [DB_SHA1] = { "sha1", sha1_prim, sha1t_prim, 1, { T_BYTES }, T_BYTES },
        [DB_HSHA1] = { "hmac-sha1", hsha1_prim, hsha1t_prim, 2, { T_BYTES, T_BYTES }, T_BYTES },
        [DB_MAC1] = { "mac-sha1", mac1_prim, mac1t_prim, 2, { T_BYTES, T_BYTES }, T_BYTES },
        [DB_SCRYPT] = { "scrypt", scrypt_prim, scryptt_prim, 3, { T_BYTES, T_BYTES, T_INT }, T_BYTES },
        [DB_ECDH] = { "p256-ecdh", ecdh_prim, ecdht_prim, 2, { T_BYTES, T_BYTES }, T_BYTES },
        [DB_ECPUB] = { "p256-public", ecpub_prim, ecpubt_prim, 1, { T_BYTES }, T_BYTES },
        [DB_GCM] = { "aes128gcm", gcm_prim, gcmt_prim, 3, { T_BYTES, T_BYTES, T_BYTES }, T_BYTES },
        [DB_ENC] = { "encrypt", enc_prim, enct_prim, 3, { T_BYTES, T_BYTES, T_BYTES }, T_BYTES },
        [DB_DEC] = { "decrypt", dec_prim, dect_prim, 3, { T_BYTES, T_BYTES, T_BYTES }, T_BYTES },
        [DB_DECH] = { "decrypt-hkdf384", dech_prim, decht_prim, 4, { T_BYTES, T_BYTES, T_BYTES, T_BYTES }, T_BYTES },
        [DB_ENCH] = { "encrypt-hkdf384", ench_prim, encht_prim, 4, { T_BYTES, T_BYTES, T_BYTES, T_BYTES }, T_BYTES },
        [DB_GCMS] = { "gcm-seal", gcms_prim, gcmst_prim, 3, { T_BYTES, T_BYTES, T_BYTES }, T_BYTES },
        [DB_GCMO] = { "gcm-open", gcmo_prim, gcmot_prim, 3, { T_BYTES, T_BYTES, T_BYTES }, T_BYTES },
        [DB_ORDI] = { "order-ints", ordi_prim, ordit_prim, 1, { T_INT }, T_INT }, /* (arr int) -> (arr int): types set below */
        [DB_ORDB] = { "order-bytes", ordb_prim, ordbt_prim, 1, { T_INT }, T_INT },
        [DB_FADD] = { "f+", fadd_prim, faddt_prim, 2, { T_F64, T_F64 }, T_F64 },
        [DB_FSUB] = { "f-", fsub_prim, fsubt_prim, 2, { T_F64, T_F64 }, T_F64 },
        [DB_FMUL] = { "f*", fmul_prim, fmult_prim, 2, { T_F64, T_F64 }, T_F64 },
        [DB_FDIV] = { "f/", fdiv_prim, fdivt_prim, 2, { T_F64, T_F64 }, T_F64 },
        [DB_FMIN] = { "fmin", fmin_prim, fmint_prim, 2, { T_F64, T_F64 }, T_F64 },
        [DB_FMAX] = { "fmax", fmax_prim, fmaxt_prim, 2, { T_F64, T_F64 }, T_F64 },
        [DB_FNEG] = { "fneg", fneg_prim, fnegt_prim, 1, { T_F64 }, T_F64 },
        [DB_FABS] = { "fabs", fabs_prim, fabst_prim, 1, { T_F64 }, T_F64 },
        [DB_FSQRT] = { "fsqrt", fsqrt_prim, fsqrtt_prim, 1, { T_F64 }, T_F64 },
        [DB_FFLOOR] = { "ffloor", ffloor_prim, ffloort_prim, 1, { T_F64 }, T_F64 },
        [DB_FCEIL] = { "fceil", fceil_prim, fceilt_prim, 1, { T_F64 }, T_F64 },
        [DB_FTRUNC] = { "ftrunc", ftrunc_prim, ftrunct_prim, 1, { T_F64 }, T_F64 },
        [DB_FROUND] = { "fround", fround_prim, froundt_prim, 1, { T_F64 }, T_F64 },
        [DB_FLT] = { "f<", flt_prim, fltt_prim, 2, { T_F64, T_F64 }, T_INT },
        [DB_FLE] = { "f<=", fle_prim, flet_prim, 2, { T_F64, T_F64 }, T_INT },
        [DB_FEQ] = { "f==", feq_prim, feqt_prim, 2, { T_F64, T_F64 }, T_INT },
        [DB_FNAN] = { "fnan", fnan_prim, fnant_prim, 1, { T_F64 }, T_INT },
        [DB_ITOF] = { "int->f", itof_prim, itoft_prim, 1, { T_INT }, T_F64 },
        [DB_FTOI] = { "f->int", ftoi_prim, ftoit_prim, 1, { T_F64 }, T_INT },
        [DB_FBITS] = { "f->bits", fbits_prim, fbitst_prim, 1, { T_F64 }, T_INT },
        [DB_BITSF] = { "bits->f", fbits_prim, bitsft_prim, 1, { T_INT }, T_F64 },
        [DB_FTOS] = { "f->bytes", ftos_prim, ftost_prim, 1, { T_F64 }, T_BYTES },
        [DB_STOF] = { "bytes->f", stof_prim, stoft_prim, 2, { T_BYTES, T_F64 }, T_F64 },
        [DB_FSIN] = { "fsin", fsin_prim, fsint_prim, 1, { T_F64 }, T_F64 },
        [DB_FCOS] = { "fcos", fcos_prim, fcost_prim, 1, { T_F64 }, T_F64 },
        [DB_FTAN] = { "ftan", ftan_prim, ftant_prim, 1, { T_F64 }, T_F64 },
        [DB_FATAN] = { "fatan", fatan_prim, fatant_prim, 1, { T_F64 }, T_F64 },
        [DB_FEXP] = { "fexp", fexp_prim, fexpt_prim, 1, { T_F64 }, T_F64 },
        [DB_FLOG] = { "flog", flog_prim, flogt_prim, 1, { T_F64 }, T_F64 },
        [DB_FATAN2] = { "fatan2", fatan2_prim, fatan2t_prim, 2, { T_F64, T_F64 }, T_F64 },
        [DB_FPOW] = { "fpow", fpow_prim, fpowt_prim, 2, { T_F64, T_F64 }, T_F64 },
        [DB_INFL] = { "inflate", inflate_prim, inflt_prim, 3, { T_BYTES, T_INT, T_INT }, T_BYTES },
        [DB_DEFL] = { "deflate", deflate_prim, deflt_prim, 2, { T_BYTES, T_INT }, T_BYTES },
        [DB_CRC32] = { "crc32", crc32_prim, crc32t_prim, 2, { T_INT, T_BYTES }, T_INT },
        [DB_BROT] = { "brotli", brotli_prim, brott_prim, 2, { T_BYTES, T_INT }, T_BYTES },
        [DB_WATCH] = { "db-watch", dbw_watch, dbwt_watch, 1, { T_DB }, T_DB },
        [DB_SEEN] = { "db-seen", dbw_seen, dbwt_seen, 2, { T_DB, T_BYTES }, T_DB },
        [DB_SET] = { "set", set_prim, sett_prim, 3, { T_INT, T_INT, T_INT }, T_INT }, /* (arr T) int T -> (arr T): types.c */
        [DB_BSET] = { "bset", bset_prim, bsett_prim, 3, { T_BYTES, T_INT, T_INT }, T_BYTES },
        [DB_SETI] = { "set in place", seti_prim, setit_prim, 3, { T_INT, T_INT, T_INT }, T_INT },
        [DB_BSETI] = { "bset in place", bseti_prim, bsetit_prim, 3, { T_BYTES, T_INT, T_INT }, T_BYTES },
        [DB_ACOPY] = { "copy arr", acopy_prim, acopyt_prim, 1, { T_INT }, T_INT },
        [DB_BCOPY] = { "copy bytes", bcopy_prim, bcopyt_prim, 1, { T_BYTES }, T_BYTES },
        [DB_PUTI] = { "db-put in place", dbi_put, dbit_put, 3, { T_DB, T_BYTES, T_BYTES }, T_DB },
        [DB_DELI] = { "db-del in place", dbi_del, dbit_del, 2, { T_DB, T_BYTES }, T_DB },
        [DB_DCOPY] = { "copy db", dbi_copy, dbit_copy, 1, { T_DB }, T_DB },
        [DB_BROOM] = { "copy bytes room", broom_prim, broom_prim, 1, { T_BYTES }, T_BYTES }, /* production code only: never traced or proved */
        [DB_BAPPI] = { "append in place", bappi_prim, bappi_prim, 2, { T_BYTES, T_BYTES }, T_BYTES },
        [DB_AROOM] = { "copy arr room", aroom_prim, aroom_prim, 1, { T_INT }, T_INT },
        [DB_AAPPI] = { "arr append in place", aappi_prim, aappi_prim, 2, { T_INT, T_INT }, T_INT },
        [DB_APUSHI] = { "push in place", apushi_prim, apushi_prim, 2, { T_INT, T_INT }, T_INT },
        [DB_KEEP] = { "keep in place", keep_prim, keep_prim, 5, { T_INT, T_INT, T_INT, T_INT, T_INT }, T_INT }, /* production code only */
        [DB_GRPI] = { "group-ints", grpi_prim, grpit_prim, 1, { T_INT }, T_INT }, /* (arr int) -> (arr int): types set below */
        [DB_GRPB] = { "group-bytes", grpb_prim, grpbt_prim, 1, { T_INT }, T_INT }, /* (arr bytes) -> (arr int) */
    };
    for (int p = 0; p < DB_NPRIM; p++) {
        Def *d = xcalloc(1, sizeof *d); d->sym = db_sym[p] = intern(P[p].name, strlen(P[p].name)); d->kind = D_FN; d->native = 1 + p;
        d->np = P[p].np; memcpy(d->pty, P[p].pty, sizeof P[p].pty); d->rty = P[p].rty; d->callees = xmalloc(1);
        d->nint = p == DB_HAS || p == DB_COUNT || p == DB_RANK || p == DB_CRC32 || p == DB_FLT || p == DB_FLE || p == DB_FEQ || p == DB_FNAN || p == DB_FTOI || p == DB_FBITS;
        if (p == DB_ORDI || p == DB_ORDB || p == DB_GRPI || p == DB_GRPB) { d->pty[0] = arr_of(p == DB_ORDI || p == DB_GRPI ? T_INT : T_BYTES); d->rty = arr_of(T_INT); }
        Buf b = { 0 }; bprintf(&b, "native %s %d", P[p].name, (int)PURE_BUILD_ID); d->sh = d->mk = hbytes(b.p, b.n); free(b.p); d->mk_state = 2;
        d->code[0] = P[p].p; d->code[1] = P[p].t; slots[0][d->sym] = (u64)P[p].p; slots[1][d->sym] = (u64)P[p].t; defs[d->sym] = d;
    }
    for (int i = 0; i < 3; i++) memo_mark[intern(dbn_name[i], strlen(dbn_name[i]))] = 1; /* their production slots may hold the native copies (db_serve_logged) */
}
/* lib/table.pure's positions relative to a key (table.count-in, table.nth-from, table.nth-before): the same values as
 * their Pure definitions, by the same db_rank and db_nth, but logged as the range they depend on instead of every key
 * below a rank's argument.  count-in is a difference of two ranks, so a key outside [lo, hi) moves both or neither; the
 * i-th key from p is a function of the keys in [p, that key] (or of every key >= p when there is none), and going down
 * of [that key, p).  A sum past the ends is "" on both sides of any edit (rank + i cannot wrap into [0, count)).
 * Production code only (pure serve): db_init marks them never inlined, so every call reaches the slot. */
static i64 dbn_empty(void) { i64 *b = db_alloc(8); b[0] = 0; return (i64)b; }
/* A loop over an index asks for (table.count-in d p q) and (table.nth-from d p i) again for every i, five walks from the
 * root per row.  On the handler's own snapshot (dbn_root: pinned, so its nodes stay put; set by memo_at at the start of a
 * run) each bound's rank, the leaf of the last key found from it, and what of it is in the read log are kept, so the next
 * i reads the same leaf and widens the logged interval instead of adding one.  A view's miss starts afresh (memo_call):
 * its intervals are the ones logged during its call. */
#define DBN_C 16
typedef struct { int ep, n, li, dir; i64 rank, start, cnt; DN *leaf; u8 hn, k[48], h[48]; } DbnC; /* li: its interval's log index (-1: none); h, cnt: count-in's upper bound and answer */
static DbnC dbn_c[DBN_C];
static inline void dbn_at(i64 root) { dbn_root = root; dbn_ep++; }
static DbnC *dbn_ent(i64 d, i64 k, int dir) { /* k's entry, its rank known; 0: not a cached db or a long key */
    i64 n = *(i64 *)k; if (d != dbn_root || !d || n < 1 || n > 48) return 0; const u8 *b = (u8 *)k + 8; u64 h = 0; memcpy(&h, b + (n > 8 ? n - 8 : 0), n > 8 ? 8 : n);
    DbnC *c = &dbn_c[(((h ^ (u64)n << 7 ^ (u64)b[0] << 3 ^ (u64)dir) * 0x9E3779B97F4A7C15ULL) >> 60) % DBN_C];
    if (c->ep == dbn_ep && c->n == n && c->dir == dir && !memcmp(c->k, b, n)) return c;
    c->ep = dbn_ep; c->n = (int)n; c->dir = dir; memcpy(c->k, b, n); c->rank = db_rank(d, k); c->leaf = 0; c->li = -1; c->hn = 0; return c; }
static i64 dbn_got(DN *x, int ix) { i64 k = dk(x, ix), n = *(i64 *)k; dbn_l.ep = n && n <= 48 ? dbn_ep : 0; if (dbn_l.ep) { dbn_l.n = (int)n; memcpy(dbn_l.k, (u8 *)k + 8, n); dbn_l.leaf = x; dbn_l.ix = ix; } return k; }
static i64 dbn_key(i64 d, DbnC *c, i64 i) { /* db_nth, from the leaf the last one was in */
    if (c->leaf && (u64)(i - c->start) < c->leaf->n) return dbn_got(c->leaf, (int)(i - c->start));
    DN *x = (DN *)d; if (i < 0 || i >= x->cnt) return 0; i64 r = i;
    while (!x->leaf) { int j = 0; for (; j < x->n - 1; j++) { i64 m = ((DN *)DV(x, j))->cnt; if (r < m) break; r -= m; } x = (DN *)DV(x, j); }
    c->leaf = x; c->start = i - r; return dbn_got(x, (int)r); }
static void dbn_wide(DbnC *c, i64 far, int up, i64 lo, i64 hi) { /* log [lo, hi], whose end away from the entry's key is far (0: unbounded) */
    if (c->li < 0 || c->li >= db_wlog_n) { c->li = db_wlog_full ? -1 : db_wlog_n; db_wl(lo, hi); return; }
    i64 *e = &db_wlog[2 * c->li + up]; if (!*e || (far && (up ? kcmp(far, *e) <= 0 : kcmp(far, *e) >= 0))) return;
    if (far && (u64)*e - (u64)db_lkb < DB_LKB && (*(i64 *)far + 7) / 8 == (*(i64 *)*e + 7) / 8) { memcpy((void *)*e, (void *)far, 8 + *(i64 *)far); return; } /* the log's own copy */
    far = db_lk(far); if (!db_wlog_full) *e = far; }
static i64 dbn_count_in(i64 d, i64 lo, i64 hi) {
    DbnC *c = *(i64 *)hi <= 48 ? dbn_ent(d, lo, 2) : 0; size_t hn = *(i64 *)hi;
    if (c && c->hn == hn && hn && !memcmp(c->h, (u8 *)hi + 8, hn)) return c->cnt; /* logged when it was counted */
    i64 r = (i64)((u64)db_rank(d, hi) - (u64)(c ? c->rank : db_rank(d, lo))); if (kcmp(lo, hi) <= 0) db_wl(lo, hi); else db_wl(hi, lo);
    if (c) { c->hn = (u8)hn; memcpy(c->h, (u8 *)hi + 8, hn); c->cnt = r; } return r; }
static i64 dbn_nth_from(i64 d, i64 p, i64 i) {
    DbnC *c = i >= 0 ? dbn_ent(d, p, 1) : 0; i64 r = c ? dbn_key(d, c, (i64)((u64)c->rank + (u64)i)) : db_nth(d, (i64)((u64)db_rank(d, p) + (u64)i), 0);
    if (c) dbn_wide(c, r, 1, p, r); else if (i >= 0) db_wl(p, r); else db_wl(r, p); /* none: every key above p, or below it (0: unbounded) */ if (dbw_d) dbw_add(r); /* db-watch sees the key it answered, as through db-nth */
    return r ? r : dbn_empty();
}
static i64 dbn_nth_before(i64 d, i64 q, i64 i) {
    DbnC *c = i >= 0 ? dbn_ent(d, q, 0) : 0; i64 r = c ? dbn_key(d, c, (i64)((u64)c->rank - 1 - (u64)i)) : db_nth(d, (i64)((u64)db_rank(d, q) - 1 - (u64)i), 0);
    if (c) dbn_wide(c, r, 0, r, q); else if (i >= 0) db_wl(r, q); else db_wl(q, r); if (dbw_d) dbw_add(r); /* db-watch sees the key it answered, as through db-nth */
    return r ? r : dbn_empty();
}
static void *dbn_fn[3] = { dbn_count_in, dbn_nth_from, dbn_nth_before };
static int dbn_ok(Def *d, int i) { return d && d->kind == D_FN && !d->native && d->np == 3 && d->pty[0] == T_DB && d->pty[1] == T_BYTES && d->pty[2] == (i ? T_INT : T_BYTES) && d->rty == (i ? T_BYTES : T_INT); }
static void db_serve_logged(void) { /* pure serve: production code logs what each handler reads and writes */
    for (int i = 0; i < 3; i++) { int y = intern(dbn_name[i], strlen(dbn_name[i])); if (dbn_ok(defs[y], i)) slots[0][y] = (u64)dbn_fn[i]; }
    void *w[DB_NPRIM] = { [DB_EMPTY] = dbl_empty, [DB_PUT] = dbl_put, [DB_DEL] = dbl_del, [DB_PUTI] = dbl_put, [DB_DELI] = dbl_del, [DB_GET] = dbl_get, [DB_HAS] = dbl_has, [DB_SEEK] = dbl_seek, [DB_COUNT] = dbl_count,
                          [DB_NEXT] = dbl_next, [DB_PREV] = dbl_prev, [DB_RANK] = dbl_rank, [DB_NTH] = dbl_nth };
    for (int p = 0; p < DB_NPRIM; p++) if (w[p]) slots[0][db_sym[p]] = (u64)w[p];
}
static void db_print(FILE *f, i64 d) { fprintf(f, "(db %lld keys)", (long long)db_count(d)); }
static void db_print_key(FILE *f, i64 k) {
    if (!k) { fputs("..", f); return; } i64 n = *(i64 *)k; fputc('"', f);
    for (i64 i = 0; i < n; i++) { u8 c = ((u8 *)k)[8 + i]; if (c == '"' || c == '\\') fprintf(f, "\\%c", c); else if (c >= 32 && c < 127) fputc(c, f); else fprintf(f, "\\x%02x", c); }
    fputc('"', f);
}
static void db_print_set(FILE *f, DbRead *r, int n) {
    for (int i = 0; i < n; i++) { fputs(i ? " " : "  reads ", f);
        if (r[i].lo && r[i].lo == r[i].hi) db_print_key(f, r[i].lo);
        else { fputc('[', f); db_print_key(f, r[i].lo); fputc(' ', f); db_print_key(f, r[i].hi); fputc(']', f); } }
    if (n) fputc('\n', f);
}

/* ---- the SMT encoding: a database is (Array bytes DbE), DbE = dbnone | (dbsome value).  Stored
 * values are canonical blocks, so select/store are exactly get/put/del.  Ordered queries (seek,
 * count) need quantifiers over the key order and stay outside the fragment for now. */
static void db_smt_sort(Buf *b) {
    if (!sort_declared[T_DB]) { Buf t = { 0 }; smt_sort(&t, T_BYTES); free(t.p); sort_declared[T_DB] = 1;
        fprintf(z3in, "(declare-datatypes ((DbE 0)) ((dbnone (dbsome (dbsv T%d)))))\n", T_BYTES); }
    bprintf(b, "(Array T%d DbE)", T_BYTES);
}
static void db_smt_dflt(Buf *b) { Buf t = { 0 }; db_smt_sort(&t); bprintf(b, "((as const %.*s) dbnone)", (int)t.n, t.p); free(t.p); }
/* ---- contracts of the foreign primitives (src/foreign.c, docs/foreign.md).  Each is an uninterpreted function of its
 * arguments, and its value is made canonical to exactly what the contract allows (a length, a first byte, 0 or 1),
 * so a proof holds for every output the library could give within the contract.  Two laws relate primitives:
 *   (sig-verify K M S) = 1 when S is (sign N M2), M = M2 and K = "E" ++ (public-key N)
 *   (decrypt N X C) = 01 ++ P when C is (encrypt N2 X2 P), N = N2 and X = X2
 * S and C are matched by form (through lets), K, M, N and X by value.  The runtime checks each law on every call
 * (p256_sign verifies its signature; enc_prim opens what it sealed), so a library that broke one would stop the
 * program rather than make a proof wrong. */
static Node *fx_see(Node *e) { for (int i = 0; i < 16 && e->k == K_LOC && e->a >= 0 && e->a < 4096 && fx_lv[e->a] && fx_lg[e->a] == fx_gen; i++) e = fx_lv[e->a]; return e; }
static int fx_is(Node *e, int p) { return e->k == K_CALL && defs[e->a] && defs[e->a]->native == 1 + p; }
static int fx_uf(Buf *b, int p, const char *args) { /* the canonical value of primitive p over the argument names args */
    Def *c = defs[db_sym[p]]; char N[96]; smt_uf_fn(c, N, sizeof N); smt_abs_cur = 1; int t = smt_tmp++, T = T_BYTES;
    bprintf(b, "(let ((cv%d ", t); smt_uf_open(b, N, c->np); bprintf(b, " %s", args); smt_uf_close(b, c->np); bput(b, ")) ", 3);
    if (p == DB_SIGV) { bprintf(b, "(ite (= cv%d %s) %s %s))", t, ZERO, ZERO, ONE); return 1; }
    char L[8][48], LC[48]; const char *a = args; for (int i = 0; i < c->np && i < 8; i++) { while (*a == ' ') a++; int k = 0; while (a[k] && a[k] != ' ') k++; snprintf(L[i], sizeof L[i], "(lenT%d %.*s)", T, k, a); a += k; }
    snprintf(LC, sizeof LC, "(lenT%d cv%d)", T, t);
    char c12[24], c15[24], c16[24], c20[24], c27[24], c28[24], c32[24], c33[24], c64[24], c65[24];
#define X(o, v) snprintf(o, sizeof o, "#x%016llx", (unsigned long long)(v))
    X(c12, 12); X(c15, 15); X(c16, 16); X(c20, 20); X(c27, 27); X(c28, 28); X(c32, 32); X(c33, 33); X(c64, 64); X(c65, 65);
#undef X
    Buf n = { 0 }; const char *first = 0;
    switch (p) {
    case DB_B3: case DB_MAC: case DB_HMAC: case DB_SHA256: case DB_SHA256E: bprintf(&n, "%s", c32); break;
    case DB_SHA256M: bprintf(&n, "(ite (and (bvuge %s #x0000000000000028) (bvult %s #x0000000000000068)) %s #x0000000000000028)", LC, LC, LC); break; /* 40 + count mod 64 */
    case DB_MD5: case DB_HMD5: bprintf(&n, "%s", c16); break;
    case DB_SHA1: case DB_HSHA1: case DB_MAC1: bprintf(&n, "%s", c20); break;
    case DB_SCRYPT: { const char *c = args; while (*c == ' ') c++; for (int i = 0; i < 2; i++) { while (*c && *c != ' ') c++; while (*c == ' ') c++; } /* the cost: scrypt_ok in bit-vectors */
        char C[48], ln[96], r[96], p[96]; snprintf(C, sizeof C, "%s", c);
        snprintf(ln, sizeof ln, "(bvand %s #x00000000000000ff)", C); snprintf(r, sizeof r, "(bvand (bvlshr %s #x0000000000000008) #x00000000000000ff)", C); snprintf(p, sizeof p, "(bvand (bvlshr %s #x0000000000000010) #x00000000000000ff)", C);
        bprintf(&n, "(ite (and (= (bvlshr %s #x0000000000000018) %s) (bvuge %s %s) (bvule %s #x0000000000000014) (bvuge %s %s) (bvule %s #x0000000000000020) (bvuge %s %s) (bvule %s #x0000000000000010)"
            " (bvule (bvshl %s %s) #x0000000000200000) (bvule (bvmul %s (bvshl %s %s)) #x0000000000800000)) %s %s)",
            C, ZERO, ln, ONE, ln, r, ONE, r, p, ONE, p, r, ln, p, r, ln, c32, ZERO); break; }
    case DB_SIGN: bprintf(&n, "%s", c64); break;
    case DB_PUBKEY: bprintf(&n, "%s", c65); first = "#x04"; break;
    case DB_ECDH: bprintf(&n, "(ite (and (= %s %s) (= %s %s)) %s %s)", L[0], c32, LC, c32, c32, ZERO); break;
    case DB_ECPUB: bprintf(&n, "(ite (and (= %s %s) (= %s %s)) %s %s)", L[0], c32, LC, c65, c65, ZERO); first = "#x04"; break;
    case DB_GCM: bprintf(&n, "(ite (and (= %s %s) (= %s %s)) (bvadd %s %s) %s)", L[0], c16, L[1], c12, L[2], c16, ZERO); break;
    case DB_GCMS: bprintf(&n, "(ite (= %s %s) (bvadd %s %s) %s)", L[1], c12, L[2], c16, ZERO); break;
    case DB_GCMO: bprintf(&n, "(ite (and (= %s %s) (bvuge %s %s) (= %s (bvsub %s %s))) (bvsub %s %s) %s)", L[1], c12, L[2], c16, LC, L[2], c15, L[2], c15, ZERO); first = "#x01"; break;
    case DB_ENC: bprintf(&n, "(bvadd %s %s)", L[2], c33); first = "#x01"; break;
    case DB_DEC: bprintf(&n, "(ite (and (bvuge %s %s) (= %s (bvsub %s %s))) (bvsub %s %s) %s)", L[2], c33, LC, L[2], c32, L[2], c32, ZERO); break;
    case DB_DECH: bprintf(&n, "(ite (and (bvuge %s %s) (= %s (bvsub %s %s))) (bvsub %s %s) %s)", L[3], c28, LC, L[3], c27, L[3], c27, ZERO); first = "#x01"; break;
    case DB_ENCH: bprintf(&n, "(ite (bvule %s #x0000000000000100) (bvadd %s %s) %s)", L[2], L[3], c28, ZERO); break;
    default: free(n.p); return 0; }
    Buf d = { 0 }; char F[96]; snprintf(F, sizeof F, "(ite (= (select (datT%d cv%d) %s) #x02) #x02 #x01)", T, t, ZERO); if (p == DB_DEC) first = F; /* 01 current key, 02 an older one */
    if (first) bprintf(&d, "(ite (= cj%d %s) %s (select (datT%d cv%d) cj%d))", t, ZERO, first, T, t, t); else bprintf(&d, "(select (datT%d cv%d) cj%d)", T, t, t);
    bprintf(b, "(let ((cn%d %.*s)) (mkT%d cn%d (lambda ((cj%d (_ BitVec 64))) (ite (bvult cj%d cn%d) %.*s #x00)))))", t, (int)n.n, n.p, T, t, t, t, t, (int)d.n, d.p);
    free(n.p); free(d.p); return 1;
}
static int fx_smt_call(Buf *b, Node *e) {
    Def *c = defs[e->a]; int p = c->native - 1, t = smt_tmp++, T = T_BYTES; Buf args = { 0 };
    bput(b, "(let (", 6); for (int i = 0; i < e->n; i++) { bprintf(b, "(fa%d_%d ", t, i); if (!smt(b, e->kid[i])) return 0; bput(b, ")", 1); bprintf(&args, " fa%d_%d", t, i); } bput(b, ") ", 2);
    Node *y; int law = 0;
    if (p == DB_SIGV && fx_is(y = fx_see(e->kid[2]), DB_SIGN)) { /* K = "E" ++ (public-key N), M = M2 */
        bprintf(b, "(let ((fn%d ", t); if (!smt(b, y->kid[0])) return 0; bprintf(b, ") (fm%d ", t); if (!smt(b, y->kid[1])) return 0; bprintf(b, ")) (let ((fk%d ", t);
        char a1[32]; snprintf(a1, sizeof a1, " fn%d", t); if (!fx_uf(b, DB_PUBKEY, a1)) return 0;
        bprintf(b, ")) (ite (and (= fa%d_1 fm%d) (= fa%d_0 (mkT%d (bvadd (lenT%d fk%d) %s) (lambda ((fj%d (_ BitVec 64))) (ite (= fj%d %s) #x45 (select (datT%d fk%d) (bvsub fj%d %s))))))) %s ",
            t, t, t, T, T, t, ONE, t, t, ZERO, T, t, t, ONE, ONE); law = 2; }
    if (p == DB_DEC && fx_is(y = fx_see(e->kid[2]), DB_ENC)) { /* N = N2, X = X2: 01 ++ P */
        bprintf(b, "(ite (and (= fa%d_0 ", t); if (!smt(b, y->kid[0])) return 0; bprintf(b, ") (= fa%d_1 ", t); if (!smt(b, y->kid[1])) return 0;
        bprintf(b, ")) (let ((fp%d ", t); if (!smt(b, y->kid[2])) return 0;
        bprintf(b, ")) (mkT%d (bvadd (lenT%d fp%d) %s) (lambda ((fj%d (_ BitVec 64))) (ite (= fj%d %s) #x01 (select (datT%d fp%d) (bvsub fj%d %s)))))) ", T, T, t, ONE, t, t, ZERO, T, t, t, ONE); law = 1; }
    int ok = fx_uf(b, p, args.p); free(args.p); if (!ok) return 0;
    if (law) bput(b, law == 2 ? ")))" : ")", law == 2 ? 3 : 1); bput(b, ")", 1); return 1;
}
static int db_smt_call(Buf *b, Node *e) {
    int p = defs[e->a]->native - 1, t = smt_tmp++; Buf s0 = { 0 }; db_smt_sort(&s0); free(s0.p);
#define K(i) do { if (!smt(b, e->kid[i])) return 0; } while (0)
    switch (p) {
    case DB_EMPTY: db_smt_dflt(b); return 1;
    case DB_PUT: case DB_PUTI: bput(b, "(store ", 7); K(0); bput(b, " ", 1); K(1); bput(b, " (dbsome ", 9); K(2); bput(b, "))", 2); return 1;
    case DB_DEL: case DB_DELI: bput(b, "(store ", 7); K(0); bput(b, " ", 1); K(1); bput(b, " dbnone)", 8); return 1;
    case DB_GET: bprintf(b, "(let ((dq%d (select ", t); K(0); bput(b, " ", 1); K(1); bprintf(b, "))) (ite ((_ is dbsome) dq%d) (dbsv dq%d) ", t, t); K(2); bput(b, "))", 2); return 1;
    case DB_HAS: bput(b, "(ite ((_ is dbsome) (select ", 28); K(0); bput(b, " ", 1); K(1); bprintf(b, ")) %s %s)", ONE, ZERO); return 1;
    case DB_SAME: bput(b, "(ite (= ", 8); K(0); bput(b, " ", 1); K(1); bprintf(b, ") %s %s)", ONE, ZERO); return 1;
    case DB_B3: case DB_MAC: case DB_SIGN: case DB_PUBKEY: case DB_SIGV: case DB_HMAC: case DB_ECDH: case DB_ECPUB: case DB_GCM: case DB_GCMS: case DB_GCMO: case DB_ENC: case DB_DEC: case DB_DECH: case DB_ENCH: case DB_SHA256: case DB_SHA256M: case DB_SHA256E: case DB_MD5: case DB_HMD5: case DB_SHA1: case DB_HSHA1: case DB_MAC1: case DB_SCRYPT: return fx_smt_call(b, e);
    case DB_FILE_REF: return smt_ufcall(b, defs[e->a], e); /* functions of their inputs */
    case DB_FNIL: smt_dflt(b, T_BYTES); return 1;
    case DB_FJOIN: K(0); return 1;
    case DB_FLINK: { int T = T_BYTES; /* concatenation; both data arrays are canonical, so the result's is too */
        bprintf(b, "(let ((ca%d ", t); K(0); bprintf(b, ") (cb%d ", t); K(1);
        bprintf(b, ")) (mkT%d (bvadd (lenT%d ca%d) (lenT%d cb%d)) (lambda ((cj%d (_ BitVec 64))) (ite (bvult cj%d (lenT%d ca%d)) (select (datT%d ca%d) cj%d) (select (datT%d cb%d) (bvsub cj%d (lenT%d ca%d)))))))",
            T, T, t, T, t, t, t, T, t, T, t, t, T, t, t, T, t);
        return 1; }
    case DB_COUNT: case DB_RANK: case DB_NEXT: case DB_PREV: case DB_SEEK: case DB_NTH: {
        /* ordered queries are functions of the key set and their other arguments: uninterpreted functions of exactly
         * that, so values stored under keys never matter to them, and a put that keeps the key set keeps their answers */
        static const char *nm[DB_NPRIM] = { [DB_COUNT] = "qcount", [DB_RANK] = "qrank", [DB_NEXT] = "qnext", [DB_PREV] = "qprev", [DB_SEEK] = "qseek", [DB_NTH] = "qnth" };
        char ks[64], key[16]; snprintf(ks, sizeof ks, "(Array T%d (_ BitVec 1))", T_BYTES); snprintf(key, sizeof key, "T%d", T_BYTES);
        char *ss[2] = { ks, p == DB_NTH ? "(_ BitVec 64)" : key }; int na = p == DB_COUNT ? 1 : 2, opt = p != DB_COUNT && p != DB_RANK;
        smt_uf_need(nm[p], na, ss, opt ? "DbE" : "(_ BitVec 64)"); smt_abs_cur = 1;
        /* what every database satisfies: 0 <= count <= 2^48 (each key takes at least a byte of a 48-bit address space),
         * and 0 <= rank <= count of the same key set, instantiated at each application: a fold's iterations are then at
         * most the count, within the 2^55 steps under which loop invariants hold (fold-count-at-most-all) */
        if (p == DB_RANK || p == DB_COUNT) { smt_uf_need("qcount", 1, ss, "(_ BitVec 64)"); Buf ax = { 0 };
            if (!smt_declared("qcount.ax")) bprintf(&ax, "(assert (forall ((sx Uqcount)) (! (and (bvsle #x0000000000000000 (select qcount sx)) (bvsle (select qcount sx) #x0001000000000000)) :pattern ((select qcount sx)))))\n");
            if (p == DB_RANK && !smt_declared("qrank.ax")) bprintf(&ax, "(assert (forall ((sx Uqrank)) (! (and (bvsle #x0000000000000000 (select qrank sx)) (bvsle (select qrank sx) (select qcount (mkUqcount (Uqrank_0 sx))))) :pattern ((select qrank sx)))))\n");
            if (ax.n) { bput(&ax, "", 1); fputs(ax.p, z3in); } free(ax.p); }
        if (opt) bprintf(b, "(let ((dq%d ", t);
        /* the key set through one function: the same database gives the same term, so a rank and a count of one database
         * read the same key set without an array equality between two lambdas */
        if (!smt_declared("qkeys")) fprintf(z3in, "(define-fun qkeys ((m (Array T%d DbE))) %s (lambda ((kq T%d)) (ite ((_ is dbsome) (select m kq)) #b1 #b0)))\n", T_BYTES, ks, T_BYTES);
        smt_uf_open(b, nm[p], na); bput(b, " (qkeys ", 8); K(0); bput(b, ")", 1);
        if (na == 2) { bput(b, " ", 1); K(1); } smt_uf_close(b, na);
        if (opt) { bprintf(b, ")) (ite ((_ is dbsome) dq%d) (dbsv dq%d) ", t, t); K(2); bput(b, "))", 2); }
        return 1; }
    case DB_ORDI: case DB_ORDB: case DB_GRPI: case DB_GRPB: case DB_INFL: case DB_DEFL: case DB_CRC32: case DB_BROT: return smt_ufcall(b, defs[e->a], e);
    case DB_ACOPY: case DB_BCOPY: case DB_DCOPY: case DB_WATCH: K(0); return 1;
    case DB_SEEN: return smt_ufcall(b, defs[e->a], e); /* the rows read: an uninterpreted function of d and the value */
    case DB_FBITS: case DB_BITSF: K(0); return 1;
    default: if (p >= DB_FADD && p <= DB_FPOW) return smt_ufcall(b, defs[e->a], e); /* deterministic functions of the bits */
        return 0; /* blob-of, blob-read, blob-find, presign: outside the fragment (never the set encoding below) */
    case DB_SET: case DB_BSET: case DB_SETI: case DB_BSETI: { int T = e->kid[0]->ty, by = p == DB_BSET || p == DB_BSETI;
        bprintf(b, "(let ((sa%d ", t); K(0); bprintf(b, ") (si%d ", t); K(1); bprintf(b, ") (sv%d ", t); K(2);
        bprintf(b, ")) (ite (bvult si%d (lenT%d sa%d)) (mkT%d (lenT%d sa%d) (store (datT%d sa%d) si%d %ssv%d%s)) sa%d))",
            t, T, t, T, T, t, T, t, t, by ? "((_ extract 7 0) " : "", t, by ? ")" : "", t);
        return 1; }
    }
#undef K
    return 0;
}
/* a database parameter: a free array whose present values are made canonical (length at most the
 * block limit, data zero outside it), so every value a get returns is one a program could build */
static int db_smt_canon(Buf *decl, Buf *val, const char *path) {
    Buf s0 = { 0 }; db_smt_sort(&s0); bprintf(decl, "(declare-const %s_m %.*s)\n", path, (int)s0.n, s0.p); free(s0.p);
    int T = T_BYTES;
    bprintf(val, "(lambda ((%s_k T%d)) (let ((%s_q (select %s_m %s_k))) (ite ((_ is dbsome) %s_q) (let ((%s_x (dbsv %s_q))) (let ((%s_n (ite (bvule (lenT%d %s_x) #x%016llx) (lenT%d %s_x) %s))) "
                "(dbsome (mkT%d %s_n (lambda ((%s_j (_ BitVec 64))) (ite (bvult %s_j %s_n) (select (datT%d %s_x) %s_j) #x00)))))) dbnone)))",
            path, T, path, path, path, path, path, path, path, T, path, (unsigned long long)smt_maxlen, T, path, ZERO, T, path, path, path, path, T, path, path);
    bprintf(&cex_vars, " %s_m", path); return 1;
}
