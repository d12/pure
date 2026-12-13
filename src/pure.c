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
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <ctype.h>

typedef int64_t i64; typedef uint64_t u64; typedef uint32_t u32; typedef uint16_t u16; typedef uint8_t u8;

static void die(const char *f, ...) { va_list a; va_start(a, f); vfprintf(stderr, f, a); va_end(a); fputc('\n', stderr); exit(1); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void *xmalloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) die("oom"); return p; }
static void *xcalloc(size_t n, size_t s) { void *p = calloc(n ? n : 1, s); if (!p) die("oom"); return p; }

/* ------------------------------------------------------------ buffers */
typedef struct { char *p; size_t n, cap; } Buf;
static void bput(Buf *b, const void *s, size_t n) {
    if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2; b->p = realloc(b->p, b->cap); }
    memcpy(b->p + b->n, s, n); b->n += n; b->p[b->n] = 0;
}
static void bprintf(Buf *b, const char *f, ...) {
    char tmp[256]; va_list a; va_start(a, f); int n = vsnprintf(tmp, sizeof tmp, f, a); va_end(a);
    if (n < (int)sizeof tmp) { bput(b, tmp, n); return; }
    char *big = xmalloc(n + 1); va_start(a, f); vsnprintf(big, n + 1, f, a); va_end(a); bput(b, big, n); free(big);
}

/* ------------------------------------------------------------ hashing (128-bit, non-cryptographic) */
typedef struct { u64 a, b; } H;
static u64 fmix(u64 k) { k ^= k >> 33; k *= 0xff51afd7ed558ccdULL; k ^= k >> 33; k *= 0xc4ceb9fe1a85ec53ULL; k ^= k >> 33; return k; }
static u64 rotl(u64 x, int r) { return (x << r) | (x >> (64 - r)); }
static H hbytes(const void *pv, size_t n) {
    const u8 *p = pv; u64 a = 0x243F6A8885A308D3ULL ^ n, b = 0x13198A2E03707344ULL; size_t i = 0;
    for (; i + 8 <= n; i += 8) { u64 w; memcpy(&w, p + i, 8); a = fmix(a ^ w) + rotl(b, 23); b = fmix(b ^ (w * 0x9E3779B97F4A7C15ULL)) + rotl(a, 41); }
    u64 w = 0; memcpy(&w, p + i, n - i); w ^= (u64)(n - i) << 56;
    a = fmix(a ^ w) + rotl(b, 23); b = fmix(b ^ (w * 0x9E3779B97F4A7C15ULL)) + rotl(a, 41);
    return (H){ fmix(a ^ rotl(b, 13)), fmix(b ^ rotl(a, 29)) };
}
static int heq(H x, H y) { return x.a == y.a && x.b == y.b; }

/* ------------------------------------------------------------ symbols */
#define MAXSYM (1 << 20)
static char *sym_name[MAXSYM]; static int nsym;
static int *sym_ht; static int sym_htcap;
static int intern(const char *s, int n) {
    if (!sym_ht) { sym_htcap = 1 << 21; sym_ht = xcalloc(sym_htcap, sizeof(int)); }
    u64 h = hbytes(s, n).a;
    for (u64 i = h & (sym_htcap - 1);; i = (i + 1) & (sym_htcap - 1)) {
        int id = sym_ht[i];
        if (!id) {
            if (nsym >= MAXSYM - 1) die("too many symbols");
            char *c = xmalloc(n + 1); memcpy(c, s, n); c[n] = 0; sym_name[nsym] = c; sym_ht[i] = nsym + 1; return nsym++;
        }
        if (!strncmp(sym_name[id - 1], s, n) && !sym_name[id - 1][n]) return id - 1;
    }
}

/* ------------------------------------------------------------ reader */
typedef struct SX { u8 k; int n; i64 v; int sym; struct SX **kid; const char *src; int srclen; } SX; /* k: 0 int, 1 sym, 2 list */
static const char *rp, *rend;
static void skipws(void) { for (;;) { while (rp < rend && (*rp == ' ' || *rp == '\n' || *rp == '\t' || *rp == '\r')) rp++; if (rp < rend && *rp == ';') { while (rp < rend && *rp != '\n') rp++; continue; } return; } }
static SX *readx(void) {
    skipws(); if (rp >= rend) die("unexpected end of input");
    SX *x = xcalloc(1, sizeof *x); x->src = rp;
    if (*rp == '(') {
        rp++; int cap = 4; x->k = 2; x->kid = xmalloc(cap * sizeof(SX *));
        for (;;) { skipws(); if (rp >= rend) die("unclosed ("); if (*rp == ')') { rp++; break; }
            if (x->n == cap) { cap *= 2; x->kid = realloc(x->kid, cap * sizeof(SX *)); } x->kid[x->n++] = readx(); }
    } else if (*rp == ')') die("unexpected )");
    else {
        const char *s = rp; while (rp < rend && !strchr(" \n\t\r();", *rp)) rp++;
        int n = rp - s; char *end;
        char tmp[64]; if (n < 64) { memcpy(tmp, s, n); tmp[n] = 0; }
        long long v = n < 64 ? strtoll(tmp, &end, 10) : 0;
        if (n < 64 && n && *end == 0 && (isdigit((u8)tmp[0]) || (tmp[0] == '-' && n > 1))) { x->k = 0; x->v = v; }
        else { x->k = 1; x->sym = intern(s, n); }
    }
    x->srclen = rp - x->src; return x;
}

/* ------------------------------------------------------------ AST */
enum { K_INT, K_LOC, K_CALL, K_PRIM, K_IF, K_LET, K_FOR, K_AND, K_OR };
enum { P_ADD, P_SUB, P_MUL, P_DIV, P_MOD, P_BAND, P_BOR, P_BXOR, P_SHL, P_SHR, P_MIN, P_MAX,
       P_EQ, P_NE, P_LT, P_LE, P_GT, P_GE, P_NEG, P_NOT, NPRIM };
static const char *prim_names[NPRIM] = { "+", "-", "*", "/", "%", "band", "bor", "bxor", "shl", "shr", "min", "max",
                                         "==", "!=", "<", "<=", ">", ">=", "neg", "not" };
static int prim_sym[NPRIM];
static int S_def, S_test, S_prove, S_if, S_let, S_for, S_while, S_and, S_or;
typedef struct Node { u8 k, op; u16 n; int a; i64 v; struct Node **kid; } Node;
static Node *mk(u8 k, int n) { Node *e = xcalloc(1, sizeof *e); e->k = k; e->n = n; if (n) e->kid = xcalloc(n, sizeof(Node *)); return e; }

enum { D_FN, D_TEST, D_PROVE };
typedef struct Def {
    int sym; u8 kind; int np, nloc; Node *body;
    H sh;                 /* shallow hash: body with callees by name */
    H mk; u8 mk_state;    /* Merkle hash: callees by Merkle hash; 0 stale 1 busy 2 ok */
    int *callees; int ncallees;
    void *code[2]; int codelen[2]; /* [0] production, [1] traced */
    int smt_state;        /* solver-side: 0 undefined, 1 defined, -1 outside the fragment */
    struct Def *prev;     /* version this one replaced */
    char *src;
} Def;
static Def *defs[MAXSYM];
static int *rdeps[MAXSYM]; static int nrdeps[MAXSYM], caprdeps[MAXSYM]; /* static callers */

static int env_sym[4096], env_idx[4096], env_n, cur_nloc;
static int *cl_buf; static int cl_n, cl_cap;
static Node *conv(SX *x);
static Node *conv_bind(SX *name, SX *rest, int *idx) {
    if (name->k != 1) die("binder must be a name");
    *idx = cur_nloc++; env_sym[env_n] = name->sym; env_idx[env_n] = *idx; env_n++; (void)rest; return NULL;
}
static Node *conv(SX *x) {
    if (x->k == 0) { Node *e = mk(K_INT, 0); e->v = x->v; return e; }
    if (x->k == 1) {
        for (int i = env_n - 1; i >= 0; i--) if (env_sym[i] == x->sym) { Node *e = mk(K_LOC, 0); e->a = env_idx[i]; return e; }
        if (!strcmp(sym_name[x->sym], "true")) { Node *e = mk(K_INT, 0); e->v = 1; return e; }
        if (!strcmp(sym_name[x->sym], "false")) { Node *e = mk(K_INT, 0); e->v = 0; return e; }
        die("unknown variable %s", sym_name[x->sym]);
    }
    if (!x->n || x->kid[0]->k != 1) die("bad form");
    int h = x->kid[0]->sym;
    if (h == S_if) { if (x->n != 4) die("if takes 3"); Node *e = mk(K_IF, 3); for (int i = 0; i < 3; i++) e->kid[i] = conv(x->kid[i + 1]); return e; }
    if (h == S_and || h == S_or) { if (x->n != 3) die("and/or take 2"); Node *e = mk(h == S_and ? K_AND : K_OR, 2); e->kid[0] = conv(x->kid[1]); e->kid[1] = conv(x->kid[2]); return e; }
    if (h == S_let) {
        if (x->n != 4) die("let takes 3"); Node *e = mk(K_LET, 2); e->kid[0] = conv(x->kid[2]);
        int save = env_n; conv_bind(x->kid[1], 0, &e->a); e->kid[1] = conv(x->kid[3]); env_n = save; return e;
    }
    if (h == S_for || h == S_while) {
        int w = h == S_while; if (x->n != 7 + w) die("for/while arity");
        Node *e = mk(K_FOR, 5);
        e->kid[0] = conv(x->kid[2]); e->kid[1] = conv(x->kid[3]); e->kid[2] = conv(x->kid[5]);
        int save = env_n; conv_bind(x->kid[1], 0, &e->a); int acc; conv_bind(x->kid[4], 0, &acc); e->v = acc;
        e->kid[3] = w ? conv(x->kid[6]) : NULL; e->kid[4] = conv(x->kid[6 + w]); env_n = save; return e;
    }
    for (int p = 0; p < NPRIM; p++) if (prim_sym[p] == h) {
        int ar = (p == P_NEG || p == P_NOT) ? 1 : 2; if (x->n - 1 != ar) die("%s takes %d", prim_names[p], ar);
        Node *e = mk(K_PRIM, ar); e->op = p; for (int i = 0; i < ar; i++) e->kid[i] = conv(x->kid[i + 1]); return e;
    }
    Node *e = mk(K_CALL, x->n - 1); e->a = h;
    for (int i = 1; i < x->n; i++) e->kid[i - 1] = conv(x->kid[i]);
    int seen = 0; for (int i = 0; i < cl_n; i++) if (cl_buf[i] == h) seen = 1;
    if (!seen) { if (cl_n == cl_cap) { cl_cap = cl_cap ? cl_cap * 2 : 16; cl_buf = realloc(cl_buf, cl_cap * sizeof(int)); } cl_buf[cl_n++] = h; }
    return e;
}

/* serialisation for hashing */
static void ser(Buf *b, Node *e, int merkle) {
    u8 hd[4] = { e->k, e->op, (u8)e->n, (u8)(e->n >> 8) }; bput(b, hd, 4);
    if (e->k == K_INT) bput(b, &e->v, 8);
    if (e->k == K_LOC || e->k == K_LET || e->k == K_FOR) bput(b, &e->a, 4);
    if (e->k == K_FOR) bput(b, &e->v, 8);
    if (e->k == K_CALL) {
        if (merkle) { Def *c = defs[e->a]; bput(b, &c->mk, 16); }
        else { int n = strlen(sym_name[e->a]); bput(b, &n, 4); bput(b, sym_name[e->a], n); }
    }
    for (int i = 0; i < e->n; i++) { if (e->kid[i]) ser(b, e->kid[i], merkle); else bput(b, "\xff\xff\xff\xff", 4); }
}
static H def_hash(Def *d, int merkle) {
    Buf b = { 0 }; u8 hd[2] = { d->kind, (u8)d->np }; bput(&b, hd, 2); ser(&b, d->body, merkle);
    H h = hbytes(b.p, b.n); free(b.p); return h;
}
static void merkle(Def *d) {
    if (d->mk_state == 2) return; if (d->mk_state == 1) die("recursion through %s", sym_name[d->sym]);
    d->mk_state = 1; for (int i = 0; i < d->ncallees; i++) merkle(defs[d->callees[i]]);
    d->mk = def_hash(d, 1); d->mk_state = 2;
}
static Def *parse_def(SX *f) {
    if (f->k != 2 || f->n < 3 || f->kid[0]->k != 1) die("top-level form expected");
    int h = f->kid[0]->sym; Def *d = xcalloc(1, sizeof *d);
    if (f->kid[1]->k != 1) die("name expected"); d->sym = f->kid[1]->sym;
    env_n = 0; cur_nloc = 0; cl_n = 0; SX *body;
    if (h == S_def || h == S_prove) {
        if (f->n != 4 || f->kid[2]->k != 2) die("(def name (params) body)");
        d->kind = h == S_def ? D_FN : D_PROVE; d->np = f->kid[2]->n; if (d->np > 6) die("max 6 params");
        for (int i = 0; i < d->np; i++) { int ix; conv_bind(f->kid[2]->kid[i], 0, &ix); }
        body = f->kid[3];
    } else if (h == S_test) { if (f->n != 3) die("(test name expr)"); d->kind = D_TEST; body = f->kid[2]; }
    else die("unknown top-level form %s", sym_name[h]);
    d->body = conv(body); d->nloc = cur_nloc;
    d->ncallees = cl_n; d->callees = xmalloc(cl_n * sizeof(int) + 1); memcpy(d->callees, cl_buf, cl_n * sizeof(int));
    d->sh = def_hash(d, 0);
    d->src = xmalloc(f->srclen + 1); memcpy(d->src, f->src, f->srclen); d->src[f->srclen] = 0;
    return d;
}

/* ============================================================ code generation */
enum { X64, A64 };
#if defined(__aarch64__)
static const int HOST = A64;
#else
static const int HOST = X64;
#endif
static int ARCH;
#define SLOTS_P 0x10000000UL
#define SLOTS_T 0x14000000UL
#define TRACE   0x20000000UL
static u8 cb[1 << 22]; static int cpos;
static void e8(u8 b) { cb[cpos++] = b; }
static void e32(u32 w) { memcpy(cb + cpos, &w, 4); cpos += 4; }
static void ei(u32 w) { e32(w); } /* one ARM64 instruction */

#define MAXVS 4096
static int vreg[MAXVS], vmem[MAXVS], nvs, nsaved, nmem, tt, tmax, counting, loopdepth, traced, cur_sym;
static double weight[MAXVS];
static const int X_SAVED[] = { 3, 12, 13, 14, 15 }, X_ARGS[] = { 7, 6, 2, 1, 8, 9 };
static const int A_SAVED[] = { 19, 20, 21, 22, 23, 24, 25, 26, 27, 28 };
#define XA 0
#define XB 1
#define AA 9
#define AB 10
#define AC 11
static int RA(void) { return ARCH == X64 ? XA : AA; }
static int RB(void) { return ARCH == X64 ? XB : AB; }

static int lab_pos[1 << 16], nlab; static struct { int pos, lab, kind; } fix[1 << 16]; static int nfix;
static int newlab(void) { lab_pos[nlab] = -1; return nlab++; }
static void place(int l) { lab_pos[l] = cpos; }

static void use(int vs) { if (counting) weight[vs] += loopdepth > 6 ? 1e6 : (double[]){ 1, 8, 64, 512, 4096, 32768, 262144 }[loopdepth]; }
static int alloc_tmp(void) { int r = tt++; if (tt > tmax) tmax = tt; if (tt >= MAXVS) die("too many temps"); return r; }

/* ---- x86-64 helpers */
static int xmem_disp(int vs) { return -8 * (nsaved + 1 + vmem[vs]); }
static void x_rex(int reg, int rm) { e8(0x48 | ((reg >> 3) << 2) | (rm >> 3)); }
static void x_rr(const u8 *op, int nop, int reg, int rm) { x_rex(reg, rm); for (int i = 0; i < nop; i++) e8(op[i]); e8(0xC0 | ((reg & 7) << 3) | (rm & 7)); }
static void x_rvs(const u8 *op, int nop, int reg, int vs) {
    use(vs);
    if (vreg[vs] >= 0) { x_rr(op, nop, reg, vreg[vs]); return; }
    x_rex(reg, 5); for (int i = 0; i < nop; i++) e8(op[i]);
    int d = xmem_disp(vs);
    if (d >= -128) { e8(0x45 | ((reg & 7) << 3)); e8((u8)d); } else { e8(0x85 | ((reg & 7) << 3)); e32(d); }
}
static void x_movimm(int r, i64 v) {
    if (v >= 0 && v <= 0xffffffffLL) { if (r >= 8) e8(0x41); e8(0xB8 + (r & 7)); e32((u32)v); }
    else if (v >= INT32_MIN && v <= INT32_MAX) { x_rex(0, r); e8(0xC7); e8(0xC0 | (r & 7)); e32((u32)v); }
    else { x_rex(0, r); e8(0xB8 + (r & 7)); memcpy(cb + cpos, &v, 8); cpos += 8; }
}
/* ---- ARM64 helpers */
static void a_movimm(int d, i64 v) {
    u64 u = (u64)v;
    if (u < 0x10000) { ei(0xD2800000 | (u32)u << 5 | d); return; }
    if (~u < 0x10000) { ei(0x92800000 | (u32)(~u) << 5 | d); return; }
    int first = 1;
    for (int hw = 0; hw < 4; hw++) { u32 c = (u >> (16 * hw)) & 0xffff; if (!c) continue;
        ei((first ? 0xD2800000 : 0xF2800000) | hw << 21 | c << 5 | d); first = 0; }
}
static void a_mov(int d, int m) { if (d != m) ei(0xAA0003E0 | m << 16 | d); }
static void a_ldst(int ld, int r, int vs) { use(vs); ei((ld ? 0xF9400000 : 0xF9000000) | (u32)vmem[vs] << 10 | 31 << 5 | r); }

typedef struct { int k; i64 v; } Op; enum { O_IMM, O_VS, O_A };

static void load(int r, Op o) {
    if (o.k == O_A) { if (r != RA()) { if (ARCH == X64) x_rr((u8[]){ 0x89 }, 1, XA, r); else a_mov(r, AA); } return; }
    if (o.k == O_IMM) { if (ARCH == X64) x_movimm(r, o.v); else a_movimm(r, o.v); return; }
    int vs = o.v;
    if (vreg[vs] >= 0) { use(vs); if (vreg[vs] != r) { if (ARCH == X64) x_rr((u8[]){ 0x89 }, 1, vreg[vs], r); else a_mov(r, vreg[vs]); } return; }
    if (ARCH == X64) x_rvs((u8[]){ 0x8B }, 1, r, vs); else a_ldst(1, r, vs);
}
static void store(int vs, int r) {
    if (vreg[vs] >= 0) { use(vs); if (vreg[vs] != r) { if (ARCH == X64) x_rr((u8[]){ 0x89 }, 1, r, vreg[vs]); else a_mov(vreg[vs], r); } return; }
    if (ARCH == X64) x_rvs((u8[]){ 0x89 }, 1, r, vs); else a_ldst(0, r, vs);
}
/* register holding operand o (ARM): its home register, or B after a load */
static int a_reg(Op o, int scratch) { if (o.k == O_VS && vreg[o.v] >= 0) { use(o.v); return vreg[o.v]; } load(scratch, o); return scratch; }

enum { C_EQ, C_NE, C_LT, C_LE, C_GT, C_GE };
static const u8 X_CC[] = { 4, 5, 0xC, 0xE, 0xF, 0xD }, A_CC[] = { 0, 1, 11, 13, 12, 10 };
static int inv(int c) { static const int I[] = { C_NE, C_EQ, C_GE, C_GT, C_LE, C_LT }; return I[c]; }

/* A = A op b, for + - * band bor bxor */
static void binop(int p, Op b) {
    if (ARCH == X64) {
        static const u8 ext[] = { [P_ADD] = 0, [P_SUB] = 5, [P_BAND] = 4, [P_BOR] = 1, [P_BXOR] = 6 };
        static const u8 opc[] = { [P_ADD] = 0x03, [P_SUB] = 0x2B, [P_BAND] = 0x23, [P_BOR] = 0x0B, [P_BXOR] = 0x33 };
        if (b.k == O_IMM && b.v >= INT32_MIN && b.v <= INT32_MAX) {
            if (p == P_MUL) { x_rr((u8[]){ 0x69 }, 1, XA, XA); e32((u32)b.v); }
            else { x_rex(0, XA); e8(0x81); e8(0xC0 | ext[p] << 3 | XA); e32((u32)b.v); }
            return;
        }
        if (b.k == O_IMM) { load(XB, b); b = (Op){ O_VS, -1 }; }
        if (b.v == -1) { if (p == P_MUL) x_rr((u8[]){ 0x0F, 0xAF }, 2, XA, XB); else x_rr(&opc[p], 1, XB, XA); return; }
        if (p == P_MUL) x_rvs((u8[]){ 0x0F, 0xAF }, 2, XA, b.v); else x_rvs(&opc[p], 1, XA, b.v);
        return;
    }
    if (b.k == O_IMM && (p == P_ADD || p == P_SUB) && b.v > -4096 && b.v < 4096) {
        int sub = (p == P_SUB) ^ (b.v < 0); u64 im = b.v < 0 ? -b.v : b.v;
        ei((sub ? 0xD1000000 : 0x91000000) | (u32)im << 10 | AA << 5 | AA); return;
    }
    int m = a_reg(b, AB);
    static const u32 base[] = { [P_ADD] = 0x8B000000, [P_SUB] = 0xCB000000, [P_BAND] = 0x8A000000, [P_BOR] = 0xAA000000, [P_BXOR] = 0xCA000000 };
    if (p == P_MUL) ei(0x9B007C00 | m << 16 | AA << 5 | AA); else ei(base[p] | m << 16 | AA << 5 | AA);
}
static void cmp(Op b) {
    if (ARCH == X64) {
        if (b.k == O_IMM && b.v >= INT32_MIN && b.v <= INT32_MAX) { x_rex(0, XA); e8(0x81); e8(0xF8 | XA); e32((u32)b.v); return; }
        if (b.k == O_IMM) { load(XB, b); x_rr((u8[]){ 0x3B }, 1, XA, XB); return; }
        x_rvs((u8[]){ 0x3B }, 1, XA, b.v); return;
    }
    if (b.k == O_IMM && b.v >= 0 && b.v < 4096) { ei(0xF100001F | (u32)b.v << 10 | AA << 5); return; }
    int m = a_reg(b, AB); ei(0xEB00001F | m << 16 | AA << 5);
}
static void setcc(int c) {
    if (ARCH == X64) { e8(0x0F); e8(0x90 + X_CC[c]); e8(0xC0); e8(0x0F); e8(0xB6); e8(0xC0); }
    else ei(0x9A9F07E0 | (u32)(A_CC[c] ^ 1) << 12 | AA);
}
static void jmp_fix(int lab, int kind) { fix[nfix].pos = cpos; fix[nfix].lab = lab; fix[nfix].kind = kind; nfix++; }
static void jcc(int c, int lab) {
    if (ARCH == X64) { e8(0x0F); e8(0x80 + X_CC[c]); jmp_fix(lab, 0); e32(0); }
    else { jmp_fix(lab, 1); ei(0x54000000 | A_CC[c]); }
}
static void jmp(int lab) { if (ARCH == X64) { e8(0xE9); jmp_fix(lab, 0); e32(0); } else { jmp_fix(lab, 2); ei(0x14000000); } }
static void jz(int lab, int nz) { /* jump if A == 0 (nz: if A != 0) */
    if (ARCH == X64) { x_rr((u8[]){ 0x85 }, 1, XA, XA); jcc(nz ? C_NE : C_EQ, lab); }
    else { jmp_fix(lab, 1); ei((nz ? 0xB5000000 : 0xB4000000) | AA); }
}
static void resolve_fixups(void) {
    for (int i = 0; i < nfix; i++) {
        int t = lab_pos[fix[i].lab], p = fix[i].pos; if (t < 0) die("unplaced label");
        if (fix[i].kind == 0) { int32_t rel = t - (p + 4); memcpy(cb + p, &rel, 4); }
        else { u32 w; memcpy(&w, cb + p, 4); int32_t off = (t - p) / 4;
            if (fix[i].kind == 1) w |= ((u32)off & 0x7ffff) << 5; else w |= (u32)off & 0x3ffffff; memcpy(cb + p, &w, 4); }
    }
}
static void divmod(int ismod) { /* A = A / B or A % B, ARM64 semantics */
    if (ARCH == A64) {
        if (!ismod) ei(0x9AC00C00 | AB << 16 | AA << 5 | AA);
        else { ei(0x9AC00C00 | AB << 16 | AA << 5 | AC); ei(0x9B008000 | AB << 16 | AA << 10 | AC << 5 | AA); }
        return;
    }
    int lz = newlab(), lm1 = newlab(), ld = newlab();
    x_rr((u8[]){ 0x85 }, 1, XB, XB); jcc(C_EQ, lz);
    x_rex(0, XB); e8(0x83); e8(0xF8 | XB); e8(0xFF); jcc(C_EQ, lm1);    /* cmp rcx, -1 */
    e8(0x48); e8(0x99); x_rex(0, XB); e8(0xF7); e8(0xF8 | XB);          /* cqo; idiv rcx */
    if (ismod) x_rr((u8[]){ 0x89 }, 1, 2, XA);                         /* mov rax, rdx */
    jmp(ld); place(lm1);
    if (ismod) { e8(0x31); e8(0xC0); } else { x_rex(0, XA); e8(0xF7); e8(0xD8); } /* xor eax,eax | neg rax */
    jmp(ld); place(lz); if (!ismod) { e8(0x31); e8(0xC0); } place(ld);
}

/* ---- expressions */
static Op gen(Node *e, int wantA);
static Op finish(int wantA) { if (wantA) return (Op){ O_A, 0 }; int r = alloc_tmp(); store(r, RA()); return (Op){ O_VS, r }; }
static int simple(Node *e) { return e->k == K_INT || e->k == K_LOC; }
static Op opnd_of(Node *e) { if (e->k == K_INT) return (Op){ O_IMM, e->v }; return (Op){ O_VS, e->a }; }
static int is_cmp(Node *e) { return e->k == K_PRIM && e->op >= P_EQ && e->op <= P_GE; }
static void jump_false(Node *c, int lab);
static void jump_true(Node *c, int lab) {
    if (is_cmp(c)) { int m = tt; Op a = gen(c->kid[0], simple(c->kid[1])), b = gen(c->kid[1], 0); load(RA(), a); cmp(b); tt = m; jcc(c->op - P_EQ, lab); return; }
    if (c->k == K_OR) { jump_true(c->kid[0], lab); jump_true(c->kid[1], lab); return; }
    if (c->k == K_PRIM && c->op == P_NOT) { jump_false(c->kid[0], lab); return; }
    int m = tt; load(RA(), gen(c, 1)); tt = m; jz(lab, 1);
}
static void jump_false(Node *c, int lab) {
    if (is_cmp(c)) { int m = tt; Op a = gen(c->kid[0], simple(c->kid[1])), b = gen(c->kid[1], 0); load(RA(), a); cmp(b); tt = m; jcc(inv(c->op - P_EQ), lab); return; }
    if (c->k == K_AND) { jump_false(c->kid[0], lab); jump_false(c->kid[1], lab); return; }
    if (c->k == K_PRIM && c->op == P_NOT) { jump_true(c->kid[0], lab); return; }
    int m = tt; load(RA(), gen(c, 1)); tt = m; jz(lab, 0);
}
static Op gen(Node *e, int wantA) {
    int m = tt;
    switch (e->k) {
    case K_INT: case K_LOC: return opnd_of(e);
    case K_PRIM: {
        int p = e->op;
        if (p == P_NEG || p == P_NOT) {
            load(RA(), gen(e->kid[0], 1)); tt = m;
            if (p == P_NEG) { if (ARCH == X64) { x_rex(0, XA); e8(0xF7); e8(0xD8); } else ei(0xCB0003E0 | AA << 16 | AA); }
            else { cmp((Op){ O_IMM, 0 }); setcc(C_EQ); }
            return finish(wantA);
        }
        Op a = gen(e->kid[0], simple(e->kid[1])), b = gen(e->kid[1], 0);
        load(RA(), a);
        if (p <= P_MUL || (p >= P_BAND && p <= P_BXOR)) binop(p, b);
        else if (p >= P_EQ) { cmp(b); setcc(p - P_EQ); }
        else {
            load(RB(), b);
            if (p == P_DIV || p == P_MOD) divmod(p == P_MOD);
            else if (p == P_SHL || p == P_SHR) {
                if (ARCH == X64) { x_rex(0, XA); e8(0xD3); e8(0xC0 | (p == P_SHL ? 4 : 7) << 3 | XA); }
                else ei((p == P_SHL ? 0x9AC02000 : 0x9AC02800) | AB << 16 | AA << 5 | AA);
            } else { /* min / max */
                if (ARCH == X64) { x_rr((u8[]){ 0x3B }, 1, XA, XB); x_rr((u8[]){ 0x0F, (u8)(p == P_MIN ? 0x4F : 0x4C) }, 2, XA, XB); }
                else { ei(0xEB00001F | AB << 16 | AA << 5); ei(0x9A800000 | AB << 16 | (u32)A_CC[p == P_MIN ? C_LT : C_GT] << 12 | AA << 5 | AA); }
            }
        }
        tt = m; return finish(wantA);
    }
    case K_IF: {
        int r = wantA ? -1 : alloc_tmp(), le = newlab(), lend = newlab(), base = tt;
        jump_false(e->kid[0], le);
        load(RA(), gen(e->kid[1], 1)); tt = base; jmp(lend);
        place(le); load(RA(), gen(e->kid[2], 1)); tt = base; place(lend);
        if (r < 0) return (Op){ O_A, 0 };
        store(r, RA()); return (Op){ O_VS, r };
    }
    case K_AND: case K_OR: {
        int lf = newlab(), lend = newlab();
        if (e->k == K_AND) jump_false(e, lf); else jump_true(e, lf);
        load(RA(), (Op){ O_IMM, e->k == K_AND }); jmp(lend); place(lf); load(RA(), (Op){ O_IMM, e->k != K_AND }); place(lend);
        tt = m; return finish(wantA);
    }
    case K_LET:
        load(RA(), gen(e->kid[0], 1)); tt = m; store(e->a, RA());
        return gen(e->kid[1], wantA);
    case K_FOR: {
        int iv = e->a, acc = (int)e->v;
        load(RA(), gen(e->kid[0], 1)); tt = m; store(iv, RA());
        Op hi = gen(e->kid[1], 1); int h;
        if (hi.k == O_IMM) h = -1; else { load(RA(), hi); tt = m; h = alloc_tmp(); store(h, RA()); }
        int base = tt; load(RA(), gen(e->kid[2], 1)); tt = base; store(acc, RA());
        Op hop = h < 0 ? hi : (Op){ O_VS, h };
        int ltop = newlab(), ldone = newlab(), lbody = newlab();
        loopdepth++;
        if (!e->kid[3]) jmp(ltop); else place(ltop);
        if (e->kid[3]) { load(RA(), (Op){ O_VS, iv }); cmp(hop); jcc(C_GE, ldone); jump_false(e->kid[3], ldone); }
        place(lbody);
        load(RA(), gen(e->kid[4], 1)); tt = base; store(acc, RA());
        load(RA(), (Op){ O_VS, iv }); binop(P_ADD, (Op){ O_IMM, 1 }); store(iv, RA());
        if (e->kid[3]) jmp(ltop);
        else { place(ltop); load(RA(), (Op){ O_VS, iv }); cmp(hop); jcc(C_LT, lbody); }
        loopdepth--; place(ldone);
        tt = m; return (Op){ O_VS, acc };
    }
    case K_CALL: {
        Op args[6]; for (int i = 0; i < e->n; i++) args[i] = gen(e->kid[i], i == e->n - 1);
        u64 slot = (traced ? SLOTS_T : SLOTS_P) + 8ULL * e->a;
        if (ARCH == X64) {
            for (int i = 0; i < e->n; i++) load(X_ARGS[i], args[i]);
            e8(0xFF); e8(0x14); e8(0x25); e32((u32)slot);
        } else {
            for (int i = 0; i < e->n; i++) load(i, args[i]);
            ei(0xD2800000 | (u32)(slot & 0xffff) << 5 | 16); ei(0xF2A00000 | (u32)(slot >> 16) << 5 | 16);
            ei(0xF9400000 | 16 << 5 | 16); ei(0xD63F0000 | 16 << 5); a_mov(AA, 0);
        }
        tt = m; return finish(wantA);
    }
    }
    die("bad node"); return (Op){ 0 };
}

static int vs_cmp(const void *x, const void *y) { double a = weight[*(int *)x], b = weight[*(int *)y]; return a < b ? 1 : a > b ? -1 : *(int *)x - *(int *)y; }
static void emit_body(Def *d) {
    cpos = 0; nlab = 0; nfix = 0; tt = d->nloc; tmax = tt; loopdepth = 0;
    int nr = ARCH == X64 ? 5 : 10, k = nsaved;
    if (ARCH == X64) {
        e8(0x55); e8(0x48); e8(0x89); e8(0xE5);
        for (int i = 0; i < k; i++) { int r = X_SAVED[i]; if (r >= 8) e8(0x41); e8(0x50 + (r & 7)); }
        int S = 8 * nmem + (((k + nmem) & 1) ? 8 : 0);
        if (S) { x_rex(0, 4); e8(0x81); e8(0xEC); e32(S); }
        if (traced) { e8(0xC6); e8(0x04); e8(0x25); e32((u32)(TRACE + d->sym)); e8(1); }
        for (int i = 0; i < d->np; i++) store(i, X_ARGS[i]);
    } else {
        int F = (8 * nmem + 8 * k + 16 + 15) & ~15; if (F > 4095) die("frame too large");
        ei(0xD10003FF | (u32)F << 10);
        ei(0xF9000000 | (u32)((F - 16) / 8) << 10 | 31 << 5 | 29); ei(0xF9000000 | (u32)((F - 8) / 8) << 10 | 31 << 5 | 30);
        ei(0x91000000 | (u32)(F - 16) << 10 | 31 << 5 | 29);
        for (int i = 0; i < k; i++) ei(0xF9000000 | (u32)(nmem + i) << 10 | 31 << 5 | A_SAVED[i]);
        if (traced) { u64 t = TRACE + d->sym; ei(0xD2800000 | (u32)(t & 0xffff) << 5 | 16); ei(0xF2A00000 | (u32)(t >> 16) << 5 | 16);
            ei(0x52800031); ei(0x39000000 | 16 << 5 | 17); }
        for (int i = 0; i < d->np; i++) store(i, i);
    }
    (void)nr;
    load(RA(), gen(d->body, 1));
    if (ARCH == X64) {
        if (k) { e8(0x48); e8(0x8D); e8(0x65); e8((u8)(-8 * k)); }
        for (int i = k - 1; i >= 0; i--) { int r = X_SAVED[i]; if (r >= 8) e8(0x41); e8(0x58 + (r & 7)); }
        e8(0x5D); e8(0xC3);
    } else {
        int F = (8 * nmem + 8 * k + 16 + 15) & ~15;
        a_mov(0, AA);
        for (int i = 0; i < k; i++) ei(0xF9400000 | (u32)(nmem + i) << 10 | 31 << 5 | A_SAVED[i]);
        ei(0xF9400000 | (u32)((F - 16) / 8) << 10 | 31 << 5 | 29); ei(0xF9400000 | (u32)((F - 8) / 8) << 10 | 31 << 5 | 30);
        ei(0x910003FF | (u32)F << 10); ei(0xD65F03C0);
    }
    resolve_fixups();
}
/* two passes: count weighted uses with everything in memory, then give the
 * heaviest slots registers and emit for real */
static int codegen(Def *d, int arch, int trc) {
    ARCH = arch; traced = trc; cur_sym = d->sym;
    counting = 1; nsaved = 0; nvs = MAXVS; for (int i = 0; i < MAXVS; i++) { vreg[i] = -1; vmem[i] = i; weight[i] = 0; }
    emit_body(d); int total = tmax;
    int order[MAXVS]; for (int i = 0; i < total; i++) order[i] = i; qsort(order, total, sizeof(int), vs_cmp);
    int nr = arch == X64 ? 5 : 10; nsaved = 0; nmem = 0;
    for (int i = 0; i < total; i++) { int vs = order[i];
        if (nsaved < nr && weight[vs] > 0) vreg[vs] = (arch == X64 ? X_SAVED : A_SAVED)[nsaved++]; else { vreg[vs] = -1; vmem[vs] = nmem++; } }
    counting = 0; emit_body(d); return cpos;
}

/* ------------------------------------------------------------ code store and cache */
static u8 *code_region; static size_t code_used, code_cap = 1UL << 30;
typedef struct { H key; void *p; int len; } CEnt;
static CEnt *cache; static int cache_cap = 1 << 22, cache_n;
static u64 cache_hits, cache_misses;
static H code_key(Def *d, int arch, int trc) {
    /* what the machine code depends on: the body with callees as slot ids, own slot id, target, mode */
    Buf b = { 0 }; bput(&b, &d->sh, 16); bput(&b, &d->sym, 4); u8 t[2] = { (u8)arch, (u8)trc }; bput(&b, t, 2);
    for (int i = 0; i < d->ncallees; i++) bput(&b, &d->callees[i], 4);
    H h = hbytes(b.p, b.n); free(b.p); return h;
}
static CEnt *cache_find(H k, int insert) {
    if (!cache) cache = xcalloc(cache_cap, sizeof(CEnt));
    for (u64 i = k.a & (cache_cap - 1);; i = (i + 1) & (cache_cap - 1)) {
        if (!cache[i].p) { if (!insert) return NULL; cache[i].key = k; cache_n++; return &cache[i]; }
        if (heq(cache[i].key, k)) return &cache[i];
    }
}
static void *install(const u8 *code, int len) {
    if (!code_region) { code_region = mmap(NULL, code_cap, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (code_region == MAP_FAILED) die("mmap code"); }
    code_used = (code_used + 15) & ~15UL; if (code_used + len > code_cap) die("code region full");
    u8 *p = code_region + code_used; memcpy(p, code, len); code_used += len;
    __builtin___clear_cache((char *)p, (char *)p + len); return p;
}
static u64 *slots[2];
static int compile_def(Def *d, int trc) {
    H k = code_key(d, HOST, trc); CEnt *c = cache_find(k, 0);
    if (c) { cache_hits++; d->code[trc] = c->p; d->codelen[trc] = c->len; }
    else { cache_misses++; int n = codegen(d, HOST, trc); c = cache_find(k, 1); c->p = install(cb, n); c->len = n; d->code[trc] = c->p; d->codelen[trc] = n; }
    slots[trc][d->sym] = (u64)d->code[trc]; return d->codelen[trc];
}
static void runtime_init(void) {
    for (int t = 0; t < 2; t++) {
        void *p = mmap((void *)(t ? SLOTS_T : SLOTS_P), 8UL * MAXSYM, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p == MAP_FAILED) die("mmap slots"); slots[t] = p;
    }
    if (mmap((void *)TRACE, MAXSYM, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED) die("mmap trace");
}
static void sym_init(void) {
    for (int p = 0; p < NPRIM; p++) prim_sym[p] = intern(prim_names[p], strlen(prim_names[p]));
#define I(v, s) v = intern(s, strlen(s))
    I(S_def, "def"); I(S_test, "test"); I(S_prove, "prove"); I(S_if, "if"); I(S_let, "let"); I(S_for, "for"); I(S_while, "while"); I(S_and, "and"); I(S_or, "or");
#undef I
}

/* ------------------------------------------------------------ program store */
static int *all_syms; static int nall, capall;
static void add_rdep(int callee, int caller) {
    for (int i = 0; i < nrdeps[callee]; i++) if (rdeps[callee][i] == caller) return;
    if (nrdeps[callee] == caprdeps[callee]) { caprdeps[callee] = caprdeps[callee] ? caprdeps[callee] * 2 : 4; rdeps[callee] = realloc(rdeps[callee], caprdeps[callee] * sizeof(int)); }
    rdeps[callee][nrdeps[callee]++] = caller;
}
static void del_rdep(int callee, int caller) {
    for (int i = 0; i < nrdeps[callee]; i++) if (rdeps[callee][i] == caller) { rdeps[callee][i] = rdeps[callee][--nrdeps[callee]]; return; }
}
static int reaches(int from, int target, u8 *seen) {
    if (from == target) return 1; if (seen[from]) return 0; seen[from] = 1; Def *d = defs[from]; if (!d) return 0;
    for (int i = 0; i < d->ncallees; i++) if (reaches(d->callees[i], target, seen)) return 1;
    return 0;
}
static const char *err;
static int check_calls(Node *e) {
    if (e->k == K_CALL) { Def *c = defs[e->a];
        if (!c) { err = "call to undefined function"; return 0; }
        if (c->kind != D_FN) { err = "call to a test or proof"; return 0; }
        if (c->np != e->n) { err = "arity mismatch"; return 0; } }
    for (int i = 0; i < e->n; i++) if (e->kid[i] && !check_calls(e->kid[i])) return 0;
    return 1;
}
static void invalidate_merkle(int s) { Def *d = defs[s]; if (!d || d->mk_state == 0) return; d->mk_state = 0; d->smt_state = 0; for (int i = 0; i < nrdeps[s]; i++) invalidate_merkle(rdeps[s][i]); }
/* install d (replacing any previous version), atomically: returns 0 and leaves the store unchanged on error */
static int put_def(Def *d, int check) {
    Def *old = defs[d->sym];
    if (check) {
        defs[d->sym] = d;
        int ok = check_calls(d->body);
        if (ok && old && d->kind == D_FN) for (int i = 0; ok && i < nrdeps[d->sym]; i++) ok = check_calls(defs[rdeps[d->sym][i]]->body);
        if (ok && d->kind == D_FN) { static u8 *seen; if (!seen) seen = xmalloc(MAXSYM);
            for (int i = 0; ok && i < d->ncallees; i++) { memset(seen, 0, nsym); if (reaches(d->callees[i], d->sym, seen)) { ok = 0; err = "recursion is not allowed"; } } }
        if (!ok) { defs[d->sym] = old; return 0; }
    }
    if (old) { for (int i = 0; i < old->ncallees; i++) del_rdep(old->callees[i], d->sym); invalidate_merkle(d->sym); d->prev = old; }
    else { if (nall == capall) { capall = capall ? capall * 2 : 1024; all_syms = realloc(all_syms, capall * sizeof(int)); } all_syms[nall++] = d->sym; }
    defs[d->sym] = d; d->mk_state = 0;
    for (int i = 0; i < d->ncallees; i++) add_rdep(d->callees[i], d->sym);
    return 1;
}
static void load_text(const char *text, size_t n) {
    rp = text; rend = text + n;
    for (;;) { skipws(); if (rp >= rend) break; put_def(parse_def(readx()), 0); }
    for (int i = 0; i < nall; i++) { Def *d = defs[all_syms[i]]; if (!check_calls(d->body)) die("%s: %s", sym_name[d->sym], err); }
    for (int i = 0; i < nall; i++) merkle(defs[all_syms[i]]);
}
static char *read_file(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb"); if (!f) die("cannot open %s", path); fseek(f, 0, SEEK_END); *n = ftell(f); fseek(f, 0, SEEK_SET);
    char *s = xmalloc(*n + 1); if (fread(s, 1, *n, f) != *n) die("read"); s[*n] = 0; fclose(f); return s;
}

/* ------------------------------------------------------------ tests with exact traces */
typedef struct { int sym; i64 result; int ok; int *trace; H *trace_sh; int ntrace; } Test;
static Test *tests; static int ntests, captests;
static int *test_of_sym; /* sym -> test index + 1 */
static int **rtest; static int *nrtest, *caprtest; /* sym -> tests whose trace contains it */
static u64 trace_bytes_scanned;
static void rtest_add(int s, int t) {
    if (!rtest) { rtest = xcalloc(MAXSYM, sizeof(int *)); nrtest = xcalloc(MAXSYM, sizeof(int)); caprtest = xcalloc(MAXSYM, sizeof(int)); test_of_sym = xcalloc(MAXSYM, sizeof(int)); }
    if (nrtest[s] == caprtest[s]) { caprtest[s] = caprtest[s] ? caprtest[s] * 2 : 4; rtest[s] = realloc(rtest[s], caprtest[s] * sizeof(int)); }
    rtest[s][nrtest[s]++] = t;
}
static int trace_has(Test *t, int s) { int lo = 0, hi = t->ntrace - 1; while (lo <= hi) { int m = (lo + hi) / 2; if (t->trace[m] == s) return m; if (t->trace[m] < s) lo = m + 1; else hi = m - 1; } return -1; }
typedef i64 (*fn0)(void);
static i64 run_test(int ti) {
    Test *t = &tests[ti]; Def *d = defs[t->sym];
    volatile u8 *tr = (u8 *)TRACE; memset((void *)tr, 0, nsym);
    i64 r = ((fn0)d->code[1])();
    free(t->trace); free(t->trace_sh); int n = 0;
    const u64 *w = (const u64 *)TRACE; int nw = (nsym + 7) / 8; trace_bytes_scanned += nw * 8;
    for (int i = 0; i < nw; i++) if (w[i]) for (int j = 0; j < 8; j++) if (tr[i * 8 + j]) n++;
    t->trace = xmalloc(n * sizeof(int) + 1); t->trace_sh = xmalloc(n * sizeof(H) + 1); t->ntrace = 0;
    for (int i = 0; i < nw; i++) if (w[i]) for (int j = 0; j < 8; j++) if (tr[i * 8 + j]) {
        int s = i * 8 + j; int k = t->ntrace++; t->trace[k] = s; t->trace_sh[k] = defs[s]->sh;
        int dup = 0; for (int q = 0; q < nrtest[s]; q++) if (rtest[s][q] == ti) { dup = 1; break; }
        if (!dup) rtest_add(s, ti); }
    t->result = r; t->ok = r != 0; return r;
}
static int add_test(int sym) {
    if (ntests == captests) { captests = captests ? captests * 2 : 256; tests = realloc(tests, captests * sizeof(Test)); }
    memset(&tests[ntests], 0, sizeof(Test)); tests[ntests].sym = sym;
    if (!rtest) rtest_add(0, 0), nrtest[0] = 0;
    test_of_sym[sym] = ntests + 1; return ntests++;
}
/* the selection rule: a test may change only if a definition it executed changed */
static int stale(Test *t) {
    for (int k = 0; k < t->ntrace; k++) { Def *d = defs[t->trace[k]]; if (!d || !heq(d->sh, t->trace_sh[k])) return 1; }
    return 0;
}

/* ------------------------------------------------------------ proofs (Z3 over 64-bit bit-vectors) */
static FILE *z3in, *z3out; static double z3_time; static int z3_queries;
static void z3_start(void) {
    int a[2], b[2]; if (pipe(a) || pipe(b)) die("pipe");
    pid_t pid = fork(); if (pid < 0) die("fork");
    if (!pid) { dup2(a[0], 0); dup2(b[1], 1); close(a[1]); close(b[0]); execlp("z3", "z3", "-in", "-smt2", NULL); _exit(127); }
    close(a[0]); close(b[1]); z3in = fdopen(a[1], "w"); z3out = fdopen(b[0], "r");
    fputs("(set-option :print-success false)\n(set-option :timeout 10000)\n", z3in); fflush(z3in);
}
#define ZERO "#x0000000000000000"
#define ONE "#x0000000000000001"
static int smt_tmp, smt_loop, smt_unroll = 64;
static int smt_define(Def *d);
static void fname(Buf *b, Def *d) { bprintf(b, "d%016llx%016llx", (unsigned long long)d->mk.a, (unsigned long long)d->mk.b); }
static int smt(Buf *b, Node *e) {
    switch (e->k) {
    case K_INT: bprintf(b, "#x%016llx", (unsigned long long)e->v); return 1;
    case K_LOC: bprintf(b, "l%d", e->a); return 1;
    case K_CALL: { Def *c = defs[e->a]; if (smt_define(c) < 0) return 0; bput(b, "(", 1); fname(b, c);
        for (int i = 0; i < e->n; i++) { bput(b, " ", 1); if (!smt(b, e->kid[i])) return 0; } bput(b, ")", 1); return 1; }
    case K_IF: bput(b, "(ite (= ", 7); if (!smt(b, e->kid[0])) return 0; bprintf(b, " %s) ", ZERO);
        if (!smt(b, e->kid[2])) return 0; bput(b, " ", 1); if (!smt(b, e->kid[1])) return 0; bput(b, ")", 1); return 1;
    case K_AND: case K_OR: bprintf(b, "(ite (%s (= ", e->k == K_AND ? "or" : "and"); if (!smt(b, e->kid[0])) return 0;
        bprintf(b, " %s) (= ", ZERO); if (!smt(b, e->kid[1])) return 0;
        bprintf(b, " %s)) %s %s)", ZERO, e->k == K_AND ? ZERO : ZERO, e->k == K_AND ? ONE : ONE);
        if (e->k == K_OR) { /* (ite (and a=0 b=0) 0 1) */ }
        return 1;
    case K_LET: bprintf(b, "(let ((l%d ", e->a); if (!smt(b, e->kid[0])) return 0; bput(b, ")) ", 3); if (!smt(b, e->kid[1])) return 0; bput(b, ")", 1); return 1;
    case K_FOR: {
        if (e->kid[0]->k != K_INT || e->kid[1]->k != K_INT) return 0;
        i64 lo = e->kid[0]->v, hi = e->kid[1]->v; if (hi - lo > smt_unroll) return 0;
        int acc = (int)e->v, iv = e->a, lp = smt_loop++, opened = 1;
        bprintf(b, "(let ((l%d ", acc); if (!smt(b, e->kid[2])) return 0; bprintf(b, ") (act%d true)) ", lp);
        for (i64 i = lo; i < hi; i++) {
            bprintf(b, "(let ((l%d #x%016llx)) ", iv, (unsigned long long)i);
            if (e->kid[3]) {
                bprintf(b, "(let ((go%d (and act%d (not (= ", lp, lp); if (!smt(b, e->kid[3])) return 0; bprintf(b, " %s))))) ", ZERO);
                bprintf(b, "(let ((l%d (ite go%d ", acc, lp); if (!smt(b, e->kid[4])) return 0; bprintf(b, " l%d)) (act%d go%d)) ", acc, lp, lp);
                opened += 3;
            } else { bprintf(b, "(let ((l%d ", acc); if (!smt(b, e->kid[4])) return 0; bput(b, ")) ", 3); opened += 2; }
        }
        bprintf(b, "l%d", acc); for (int i = 0; i < opened; i++) bput(b, ")", 1); return 1;
    }
    case K_PRIM: {
        int p = e->op; static const char *bv[] = { [P_ADD] = "bvadd", [P_SUB] = "bvsub", [P_MUL] = "bvmul", [P_BAND] = "bvand", [P_BOR] = "bvor", [P_BXOR] = "bvxor", [P_MOD] = "bvsrem" };
        if (p == P_NEG) { bput(b, "(bvneg ", 7); if (!smt(b, e->kid[0])) return 0; bput(b, ")", 1); return 1; }
        if (p == P_NOT) { bput(b, "(ite (= ", 8); if (!smt(b, e->kid[0])) return 0; bprintf(b, " %s) %s %s)", ZERO, ONE, ZERO); return 1; }
        int t = smt_tmp++;
        bprintf(b, "(let ((x%d ", t); if (!smt(b, e->kid[0])) return 0; bprintf(b, ") (y%d ", t); if (!smt(b, e->kid[1])) return 0; bput(b, ")) ", 3);
        const char *X = "x", *Y = "y";
        switch (p) {
        case P_DIV: bprintf(b, "(ite (= y%d %s) %s (bvsdiv x%d y%d))", t, ZERO, ZERO, t, t); break;
        case P_SHL: case P_SHR: bprintf(b, "(%s x%d (bvand y%d #x000000000000003f))", p == P_SHL ? "bvshl" : "bvashr", t, t); break;
        case P_MIN: case P_MAX: bprintf(b, "(ite (%s x%d y%d) x%d y%d)", p == P_MIN ? "bvslt" : "bvsgt", t, t, t, t); break;
        case P_EQ: bprintf(b, "(ite (= x%d y%d) %s %s)", t, t, ONE, ZERO); break;
        case P_NE: bprintf(b, "(ite (= x%d y%d) %s %s)", t, t, ZERO, ONE); break;
        case P_LT: case P_LE: case P_GT: case P_GE: {
            static const char *c[] = { "bvslt", "bvsle", "bvsgt", "bvsge" }; bprintf(b, "(ite (%s x%d y%d) %s %s)", c[p - P_LT], t, t, ONE, ZERO); break; }
        default: bprintf(b, "(%s x%d y%d)", bv[p], t, t);
        }
        (void)X; (void)Y; bput(b, ")", 1); return 1;
    }
    }
    return 0;
}
/* a definition is defined in the solver once, under its Merkle hash */
static int smt_define(Def *d) {
    if (d->smt_state) return d->smt_state; merkle(d);
    Buf b = { 0 }; bput(&b, "(define-fun ", 12); fname(&b, d); bput(&b, " (", 2);
    for (int i = 0; i < d->np; i++) bprintf(&b, "(l%d (_ BitVec 64))", i);
    bput(&b, ") (_ BitVec 64) ", 16);
    if (!smt(&b, d->body)) { free(b.p); return d->smt_state = -1; }
    bput(&b, ")\n", 2); fputs(b.p, z3in); free(b.p); return d->smt_state = 1;
}
static char z3_reply[1 << 16];
static const char *z3_check(const char *query) {
    double t0 = now(); fputs(query, z3in); fflush(z3in);
    if (!fgets(z3_reply, sizeof z3_reply, z3out)) die("z3 died");
    z3_reply[strcspn(z3_reply, "\n")] = 0; z3_time += now() - t0; z3_queries++; return z3_reply;
}
static void z3_model(char *out, int cap) { /* reads one balanced s-expression */
    int depth = 0, n = 0, started = 0; int c;
    while ((c = fgetc(z3out)) != EOF) { if (c == '(') { depth++; started = 1; } if (c == ')') depth--; if (n < cap - 1 && c != '\n') out[n++] = c; if (started && !depth) break; }
    out[n] = 0;
}
/* proves (prove name (x...) e): e != 0 for all inputs.  -> 1 proved, 0 refuted, -1 outside, -2 unknown */
static int prove(Def *p, char *cex, int cexcap) {
    if (smt_define(p) < 0) return -1;
    Buf b = { 0 }; bput(&b, "(push)\n", 7);
    for (int i = 0; i < p->np; i++) bprintf(&b, "(declare-const a%d (_ BitVec 64))\n", i);
    bput(&b, "(assert (= (", 12); fname(&b, p); for (int i = 0; i < p->np; i++) bprintf(&b, " a%d", i); bprintf(&b, ") %s))\n(check-sat)\n", ZERO);
    const char *r = z3_check(b.p); free(b.p); int res = !strcmp(r, "unsat") ? 1 : !strcmp(r, "sat") ? 0 : -2;
    if (res == 0 && cex) { Buf q = { 0 }; bput(&q, "(get-value (", 12); for (int i = 0; i < p->np; i++) bprintf(&q, " a%d", i); bput(&q, "))\n", 3); fputs(q.p, z3in); fflush(z3in); free(q.p); z3_model(cex, cexcap); }
    fputs("(pop)\n", z3in); fflush(z3in); return res;
}
/* are two versions of a function equal on every input? same codes as prove */
static int prove_equiv(Def *a, Def *b, char *cex, int cexcap) {
    if (a->np != b->np) return 0;
    if (smt_define(a) < 0 || smt_define(b) < 0) return -1;
    Buf q = { 0 }; bput(&q, "(push)\n", 7);
    for (int i = 0; i < a->np; i++) bprintf(&q, "(declare-const a%d (_ BitVec 64))\n", i);
    bput(&q, "(assert (not (= (", 17); fname(&q, a); for (int i = 0; i < a->np; i++) bprintf(&q, " a%d", i);
    bput(&q, ") (", 3); fname(&q, b); for (int i = 0; i < a->np; i++) bprintf(&q, " a%d", i); bput(&q, "))))\n(check-sat)\n", 16);
    const char *r = z3_check(q.p); free(q.p); int res = !strcmp(r, "unsat") ? 1 : !strcmp(r, "sat") ? 0 : -2;
    if (res == 0 && cex) { Buf g = { 0 }; bput(&g, "(get-value (", 12); for (int i = 0; i < a->np; i++) bprintf(&g, " a%d", i); bput(&g, "))\n", 3); fputs(g.p, z3in); fflush(z3in); free(g.p); z3_model(cex, cexcap); }
    fputs("(pop)\n", z3in); fflush(z3in); return res;
}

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
