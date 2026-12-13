/* CBMC harness: the key primitives every database operation is built on (src/db.c): kcmp (order),
 * slice (the 8-byte search word past a shared prefix), succ_of (read-set merging) and key_copy, on two
 * key blocks [len][data] of every length up to KL and every content, and every prefix length cp. */
#define main pure_main
#include "../../src/pure.c"
#ifndef KL
#define KL 12
#endif
i64 nondet_i64(void);
static i64 key(void) { i64 l = nondet_i64(); __CPROVER_assume(l >= 0 && l <= KL); i64 *k = malloc(8 + l); k[0] = l; return (i64)k; }
void harness(void) {
    i64 a = key(), b = key(), cp = nondet_i64(); __CPROVER_assume(cp >= 0 && cp <= *(i64 *)a);
    int c = kcmp(a, b), d = kcmp(b, a); __CPROVER_assert((c < 0) == (d > 0) && (c == 0) == (d == 0), "kcmp antisymmetric");
    slice((u8 *)a + 8, *(i64 *)a, cp);
    succ_of(a, b);
    i64 k = key_copy(a); __CPROVER_assert(!kcmp(k, a), "copy equals"); free((void *)k);
}
