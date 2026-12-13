/* OPEN: does not finish (docs/verify.md, "Why the tree does not go through").  Run with -DLENS=1,2,1 -DOP=2 -DNN=2
 * and --replace-calls db_alloc:harness_alloc to reproduce.
 * CBMC harness: one B+tree operation (src/db.c) on every leaf root of n <= DB_B sorted keys, each up to
 * KL bytes, with a symbolic probe key.  The leaf is built by dn_new, the code that builds every node, so
 * it is well formed by construction; the operations are the shipped ones, unchanged.  DB_B = 4 makes
 * the full-leaf (split) path reachable with five keys. */
#define DB_B 4
#define main pure_main
#include "../../src/pure.c"
#ifndef KL
#define KL 3
#endif
#ifndef ARENA_BYTES
#define ARENA_BYTES 768
#endif
int nondet_int(void); i64 nondet_i64(void);
/* LENS fixes each key's length (the node keys', then the probe's): contents stay symbolic.  Symbolic
 * lengths make node sizes symbolic, and CBMC's pointer encoding then runs out of memory (docs/verify.md). */
#ifdef LENS
static const int lens[] = { LENS }; static int nlen;
static i64 key(void) { i64 l = lens[nlen++];
#else
static i64 key(void) { i64 l = nondet_i64(); __CPROVER_assume(l >= 0 && l <= KL);
#endif
    i64 *k = malloc(8 + KL); k[0] = l; return (i64)k; }
void harness(void) {
    static u64 ctl[2]; arena_ctl = ctl; arena_base = malloc(ARENA_BYTES); arena_size = ARENA_BYTES;
    ctl[0] = (u64)arena_base; ctl[1] = (u64)arena_base + ARENA_BYTES;
#ifdef NN
    int n = NN;
#else
    int n = nondet_int(); __CPROVER_assume(n >= 1 && n <= DB_B);
#endif
    i64 e[2 * DB_B], val = (i64)calloc(1, 8);
    for (int i = 0; i < n; i++) { e[2 * i] = key(); e[2 * i + 1] = val; if (i) __CPROVER_assume(kcmp(e[2 * i - 2], e[2 * i]) < 0); }
    i64 d = (i64)dn_new(1, n, e, n), k = key();
#ifndef OP
    int op = nondet_int();
#else
    int op = OP;
#endif
    switch (op) {
    case 0: { i64 r = db_put(d, k, val); __CPROVER_assert(db_count(r) == n || db_count(r) == n + 1, "put adds at most one key"); break; }
    case 1: { i64 r = db_del(d, k); __CPROVER_assert(db_count(r) == n || db_count(r) == n - 1, "del removes at most one key"); break; }
    case 2: db_find(d, k); break;
    case 3: db_seek(d, k, 0); break;
    case 4: db_next(d, k, 0); break;
    case 5: db_prev(d, k, 0); break;
    case 6: db_rank(d, k); break;
    case 7: db_nth(d, nondet_i64(), 0); break;
    default: break;
    }
}
/* db_alloc, the arena bump allocator, is replaced by this (goto-instrument --replace-calls): a fresh
 * object per node, so the checker sees each node as its own object at offset 0 instead of a symbolic
 * offset into one big array.  db_alloc's own contract (disjoint, in-bounds, 8-aligned blocks or a trap)
 * is proved separately by arena.c. */
void *harness_alloc(size_t n) { return malloc(n); }
