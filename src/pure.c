/* pure: the native prototype of a language built for exact test selection,
 * per-definition incremental compilation and machine-checked proofs.
 *
 * Language (the surface syntax is an interchange format for agents; the
 * canonical program is the hash-consed definition store):
 *   (def f (a b) expr)        function, i64 -> i64, total (no recursion)
 *   (test name expr)          closed expression; passes iff nonzero
 *   (prove name (x y) expr)   claim: expr != 0 for ALL 64-bit x, y
 *   expr: int | var | (if c t e) | (let x v body) | (and a b) | (or a b)
 *         (for i lo hi acc init body)             acc folded over [lo,hi)
 *         (while i lo hi acc init cond body)      ... stops when cond = 0
 *         (prim args) | (f args)
 *   prims: + - * / % band bor bxor shl shr min max == != < <= > >= neg not
 *   Semantics are those of the ARM64 hardware: wrapping 64-bit arithmetic,
 *   x/0 = 0, x%0 = x, MIN/-1 = MIN, shift amounts mod 64.
 *
 * Guarantees the design buys:
 *   - every call target is resolved statically by name, there is no load-time
 *     code, no globals, no I/O: a test's result is a function of the code of
 *     the definitions it executed.  Recording that set (one byte store per
 *     call) gives a sound, cheap selection rule.
 *   - codegen of a definition depends only on its own body (calls go through
 *     a slot table), so an edit recompiles exactly one definition.
 *   - definitions have a Merkle hash; proofs are cached under it.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <ctype.h>


/* Unity build: each section is its own file so parallel work rarely collides; order matters. */
#include "base.c"
#include "blake3.c"
#include "ast.c"
#include "codegen.c"
#include "runtime.c"
#include "store.c"
#include "tests.c"
#include "smt.c"
#include "elf.c"
/* ------------------------------------------------------------ drivers */
static int compile_all(int trc, double *secs) {
    double t0 = now(); int bytes = 0;
    for (int i = 0; i < nall; i++) { Def *d = defs[all_syms[i]]; if (d->kind != D_PROVE) bytes += compile_def(d, trc); }
    if (secs) *secs = now() - t0; return bytes;
}
static void register_tests(void) {
    for (int i = 0; i < nall; i++) if (defs[all_syms[i]]->kind == D_TEST && !(test_of_sym && test_of_sym[all_syms[i]])) add_test(all_syms[i]);
}
static i64 call_fn(Def *d, i64 *a, int trc) {
    void *f = d->code[trc];
    switch (d->np) {
    case 0: return ((i64(*)(void))f)();
    case 1: return ((i64(*)(i64))f)(a[0]);
    case 2: return ((i64(*)(i64, i64))f)(a[0], a[1]);
    case 3: return ((i64(*)(i64, i64, i64))f)(a[0], a[1], a[2]);
    case 4: return ((i64(*)(i64, i64, i64, i64))f)(a[0], a[1], a[2], a[3]);
    case 5: return ((i64(*)(i64, i64, i64, i64, i64))f)(a[0], a[1], a[2], a[3], a[4]);
    default: return ((i64(*)(i64, i64, i64, i64, i64, i64))f)(a[0], a[1], a[2], a[3], a[4], a[5]);
    }
}
#include "drivers.c"
