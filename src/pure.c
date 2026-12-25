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
 *     a slot table), so an edit recompiles exactly one definition; production
 *     code also copies in small callees, whose bodies its code key names.
 *   - definitions have a Merkle hash; proofs are cached under it.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <sys/un.h>
#include <termios.h>
#include <sys/mman.h>
#include <sys/statvfs.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <ctype.h>
#include <signal.h>
#include <setjmp.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <strings.h>
#ifndef PURE_OWN_CRYPTO /* the vetted library behind src/foreign.c (docs/foreign.md); its headers before any of ours */
#include <openssl/aead.h>
#include <openssl/bn.h>
#include <openssl/curve25519.h>
#include <openssl/ec.h>
#include <openssl/ec_key.h>
#include <openssl/ecdh.h>
#include <openssl/ecdsa.h>
#include <openssl/err.h>
#include <openssl/hkdf.h>
#include <openssl/hmac.h>
#include <openssl/md5.h>
#include <openssl/nid.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#endif

/* Unity build: each section is its own file so parallel work rarely collides; order matters. */
#include "base.c"
#include "os.c"
#include "blake3.c"
#include "crypto.c"
#include "foreign.c"
#include "hints.c"
#include "ast.c"
#include "types.c"
#include "generic.c"
#include "table.c"
#include "codegen.c"
#include "runtime.c"
#include "pack.c"
#include "store.c"
#include "tests.c"
#include "solver.c"
#include "smt.c"
#include "float.c"
#include "deflate.c"
#include "brotli.c"
#include "db.c"
#include "dbfile.c"
#include "dbstore.c"
#include "backup.c"
#include "elf.c"
#include "macho.c"
/* ------------------------------------------------------------ drivers */
static int compile_all(int trc, double *secs) {
    double t0 = now(); int bytes = 0;
    for (int i = 0; i < nall; i++) { Def *d = defs[all_syms[i]]; if (d->kind == D_FN || d->kind == D_TEST) bytes += compile_def(d, trc); }
    if (secs) *secs = now() - t0; return bytes;
}
static void register_tests(void) {
    for (int i = 0; i < nall; i++) if (defs[all_syms[i]]->kind == D_TEST && !(test_of_sym && test_of_sym[all_syms[i]])) add_test(all_syms[i]);
}
static i64 call_fn(Def *d, i64 *a, int trc) {
    void *f = d->code[trc]; /* the caller resets the arena, then builds any block arguments in it */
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
/* blocks built and printed by the drivers, in the same layout the generated code uses */
static i64 arena_block(i64 len, int byte) { u64 *c = arena_ctl; i64 p = c[0]; c[0] += byte ? (len + 15) & ~7 : 8 + 8 * len; if (c[0] > c[1]) die("arena exhausted"); *(i64 *)p = len; return p; }
static i64 parse_arg(const char *s, int ty) {
    if (ty == T_F64) { double d = strtod(s, 0); i64 v; memcpy(&v, &d, 8); return v; }
    if (tkind[ty] == 0) return strtoll(s, 0, 10);
    if (ty == T_BYTES) { i64 n = strlen(s), p = arena_block(n, 1); memcpy((u8 *)p + 8, s, n); return p; }
    if (tkind[ty] >= 3 || tkind[telem[ty]] != 0) die("only int, bytes and (arr int) arguments can be given on the command line");
    i64 n = *s ? 1 : 0; for (const char *q = s; *q; q++) n += *q == ','; i64 p = arena_block(n, 0); char *e = (char *)s;
    for (i64 i = 0; i < n; i++) { ((i64 *)p)[1 + i] = strtoll(e, &e, 10); if (*e == ',') e++; } return p;
}
static void print_val(FILE *f, i64 v, int ty) {
    if (ty == T_F64) { char t[40]; flt_fmt(v, t); fputs(t, f); return; }
    if (tkind[ty] == 0) { fprintf(f, "%lld", (long long)v); return; }
    if (tkind[ty] == 4) { db_print(f, v); return; }
    i64 n = *(i64 *)v; i64 v0 = v;
    if (tkind[ty] == 3 && defs[telem[ty]]->nv) { Def *r = defs[telem[ty]]; i64 v = ((i64 *)v0)[1]; fprintf(f, "(%s.%s", sym_name[r->sym], sym_name[r->vname[v]]);
        for (int i = 0; i < r->vnf[v]; i++) { fprintf(f, " %s=", sym_name[r->vfname[v][i]]); print_val(f, ((i64 *)v0)[2 + i], r->vfty[v][i]); } fputc(')', f); return; }
    if (tkind[ty] == 3) { Def *r = defs[telem[ty]]; fprintf(f, "(%s", sym_name[r->sym]);
        for (int i = 0; i < r->nf; i++) { fprintf(f, " %s=", sym_name[r->fname[i]]); print_val(f, ((i64 *)v)[1 + i], r->fty[i]); } fputc(')', f); return; }
    if (ty == T_BYTES) { fputc('"', f); for (i64 i = 0; i < n; i++) { u8 c = ((u8 *)v)[8 + i]; if (c == '"' || c == '\\') fprintf(f, "\\%c", c); else if (c >= 32 && c < 127) fputc(c, f); else fprintf(f, "\\x%02x", c); } fputc('"', f); return; }
    fputc('[', f); for (i64 i = 0; i < n; i++) { if (i) fputc(' ', f); print_val(f, ((i64 *)v)[1 + i], telem[ty]); } fputc(']', f);
}
static const char *dbg_rec; static void dbg_record(Def *e, int ix, i64 v, u64 seq); /* src/debug.c: PURE_RECORD=DIR */
#include "session.c"
#include "tls.c"
#include "foreign_tls.c"
#include "sign.c"
#include "migrate.c"
#include "memo.c"
#include "host.c"
#include "watch.c"
#include "blob.c"
#include "cli.c"
static void usage(void); static int dbg_main(int argc, char **argv); static int dap_main(void);
#include "query.c"
#include "sqlval.c"
#include "sqlfn.c"
#include "sql.c"
#include "changes.c"
#include "calls.c"
#include "wasm.c"
#include "fmt.c"
static int is_pure(const char *s);
static void test_why(int sym);
#include "lsp.c"
#include "map.c"
#include "drivers.c"
#include "debug.c"
#include "dap.c"
