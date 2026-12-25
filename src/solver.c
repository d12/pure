/* ------------------------------------------------------------ own SMT solver (QF_BV): rewrite, bit-blast, CDCL
 * Speaks the SMT-LIB subset smt.c emits, in-process, through a FILE pair that stands in for the Z3 pipe, so
 * smt.c is backend-agnostic.  Pipeline per check-sat: hash-consed terms (constant folding and local rewrites at
 * construction; define-fun is inlined by substitution) -> And-Inverter Graph with structural hashing -> Tseitin
 * CNF over the cone of the assertions -> CDCL (two watched literals, 1UIP learning with minimisation, VSIDS,
 * sv_phase saving, Luby restarts, LBD-based clause deletion).  A "sat" model is re-checked by evaluating every
 * assertion with the concrete semantics below, so a bit-blasting bug cannot produce a wrong counterexample.
 * The concrete semantics (sv_ev) are the SMT-LIB ones, which smt.c already maps to ARM64's. */
#include <setjmp.h>
#include <pthread.h>
#include <poll.h>
#include <signal.h>
/* runs inside a stdio cookie callback: exit() would re-enter it while flushing smt.c's stream, so leave with _exit */
static void sv_die(const char *f, ...) { va_list a; va_start(a, f); vfprintf(stderr, f, a); va_end(a); fputc('\n', stderr); fflush(stdout); _exit(1); }

/* symbols (separate from the program's symbol table so solver names never enter trace or slot tables) */
static char **sv_name; static int sv_nsym, sv_capsym, *sv_ht, sv_htcap;
static int sv_intern(const char *s, int n) {
    if (!sv_ht) { sv_htcap = 1 << 16; sv_ht = xcalloc(sv_htcap, sizeof(int)); }
    if (2 * sv_nsym >= sv_htcap) {
        free(sv_ht); sv_htcap *= 2; sv_ht = xcalloc(sv_htcap, sizeof(int));
        for (int k = 0; k < sv_nsym; k++) { u64 i = hbytes(sv_name[k], strlen(sv_name[k])).a & (sv_htcap - 1); while (sv_ht[i]) i = (i + 1) & (sv_htcap - 1); sv_ht[i] = k + 1; }
    }
    for (u64 i = hbytes(s, n).a & (sv_htcap - 1);; i = (i + 1) & (sv_htcap - 1)) {
        int id = sv_ht[i];
        if (!id) {
            if (sv_nsym == sv_capsym) { sv_capsym = sv_capsym ? 2 * sv_capsym : 1024; sv_name = realloc(sv_name, sv_capsym * sizeof(char *)); }
            char *c = xmalloc(n + 1); memcpy(c, s, n); c[n] = 0; sv_name[sv_nsym] = c; sv_ht[i] = sv_nsym + 1; return sv_nsym++;
        }
        if (!strncmp(sv_name[id - 1], s, n) && !sv_name[id - 1][n]) return id - 1;
    }
}

/* s-expressions, sv_bump-allocated and dropped after each command */
typedef struct SV { int n, sym; struct SV **kid; } SV; /* n < 0: atom */
static char *sv_ar; static size_t sv_arn, sv_arcap;
static void *sv_alloc(size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (sv_arn + n > sv_arcap) { /* chunks are leaked into a list-free arena; commands are small, reset per command */
        size_t c = sv_arcap ? sv_arcap * 2 : 1 << 20; while (c < n) c *= 2; sv_ar = xmalloc(c); sv_arcap = c; sv_arn = 0; }
    void *p = sv_ar + sv_arn; sv_arn += n; return p;
}
static const char *sv_p, *sv_e;
static SV *sv_read(void) {
    while (sv_p < sv_e && isspace((u8)*sv_p)) sv_p++;
    SV *x = sv_alloc(sizeof *x);
    if (*sv_p == '(') {
        sv_p++; int cap = 4; x->n = 0; x->kid = sv_alloc(cap * sizeof(SV *));
        for (;;) {
            while (sv_p < sv_e && isspace((u8)*sv_p)) sv_p++;
            if (*sv_p == ')') { sv_p++; return x; }
            if (x->n == cap) { SV **k = sv_alloc(2 * cap * sizeof(SV *)); memcpy(k, x->kid, cap * sizeof(SV *)); x->kid = k; cap *= 2; }
            x->kid[x->n++] = sv_read();
        }
    }
    const char *s = sv_p; if (*sv_p == '|') { sv_p++; while (*sv_p != '|') sv_p++; sv_p++; }
    else while (sv_p < sv_e && !isspace((u8)*sv_p) && *sv_p != '(' && *sv_p != ')') sv_p++;
    x->n = -1; x->sym = sv_intern(s, sv_p - s); return x;
}

/* ------------------------------------------------------------ terms */
enum { O_CONST, O_VAR, O_PARAM, O_NOT, O_AND, O_ITE, O_EQ, O_BNOT, O_NEG, O_ADD, O_SUB, O_MUL, O_UDIV, O_UREM, O_SDIV, O_SREM,
       O_BAND, O_BOR, O_BXOR, O_SHL, O_LSHR, O_ASHR, O_ULT, O_SLT, O_EXTRACT, O_CONCAT, O_SEXT, O_ZEXT,
       /* structured values (datatypes, arrays): eliminated before bit-blasting, see "structured values" below */
       O_TUP, O_BOUND, O_LAM, O_ACONST, O_AVAR, O_ASTORE, O_ASEL, O_FSEL, O_ISC, O_VEQ, O_AEQ };
typedef struct { u8 op, w, par; int a[3]; u64 v; } SvTm; /* w = 0: Bool; par: mentions a define-fun parameter */
static void sv_fail(const char *m);
static SvTm *sv_tm; static int sv_ntm, sv_captm, *sv_tht, sv_thtcap, sv_tmlim = 0x7fffffff; /* sv_tmlim: a check-sat that grows the terms past it answers unknown */
static void sv_tmeta(int t); static int sv_smk(int op, int w, int a, int b, int c, u64 v);
static u64 sv_mask(int w) { return w >= 64 ? ~0ULL : w ? (1ULL << w) - 1 : 1; }
static i64 sv_sx(u64 x, int w) { return w >= 64 || !w ? (i64)x : (i64)(x << (64 - w)) >> (64 - w); }
static u64 sv_th(int op, int w, int a, int b, int c, u64 v) { return fmix(((u64)op << 56 ^ (u64)w << 48 ^ (u64)(u32)a) * 0x9E3779B97F4A7C15ULL ^ fmix((u64)(u32)b << 32 ^ (u32)c) ^ fmix(v + 0x632BE59BD9B4E019ULL)); }
static int sv_traw(int op, int w, int a, int b, int c, u64 v) {
    if (2 * sv_ntm >= sv_thtcap) {
        free(sv_tht); sv_thtcap = sv_thtcap ? 2 * sv_thtcap : 1 << 16; sv_tht = xcalloc(sv_thtcap, sizeof(int));
        for (int k = 0; k < sv_ntm; k++) { SvTm *t = &sv_tm[k]; u64 i = sv_th(t->op, t->w, t->a[0], t->a[1], t->a[2], t->v) & (sv_thtcap - 1); while (sv_tht[i]) i = (i + 1) & (sv_thtcap - 1); sv_tht[i] = k + 1; }
    }
    u64 i = sv_th(op, w, a, b, c, v) & (sv_thtcap - 1);
    for (; sv_tht[i]; i = (i + 1) & (sv_thtcap - 1)) { SvTm *t = &sv_tm[sv_tht[i] - 1]; if (t->op == op && t->w == w && t->a[0] == a && t->a[1] == b && t->a[2] == c && t->v == v) return sv_tht[i] - 1; }
    if (sv_ntm >= sv_tmlim) { sv_tmlim = 0x7fffffff; sv_fail("own solver: term limit"); }
    if (sv_ntm == sv_captm) { int nc = sv_captm ? 2 * sv_captm : 1 << 14; SvTm *n = realloc(sv_tm, nc * sizeof(SvTm)); if (!n) { sv_tmlim = 0x7fffffff; sv_fail("own solver: out of memory for terms"); } sv_tm = n; sv_captm = nc; }
    SvTm *t = &sv_tm[sv_ntm]; t->op = op; t->w = w; t->a[0] = a; t->a[1] = b; t->a[2] = c; t->v = v;
    t->par = op == O_PARAM || (op > O_PARAM && ((a >= 0 && sv_tm[a].par) || (b >= 0 && sv_tm[b].par) || (c >= 0 && sv_tm[c].par)));
    sv_tmeta(sv_ntm); sv_tht[i] = sv_ntm + 1; return sv_ntm++;
}
#define TC(t) (sv_tm[t].op == O_CONST)
static int sv_tconst(int w, u64 v) { return sv_traw(O_CONST, w, -1, -1, -1, v & sv_mask(w)); }
static int sv_ttrue(void) { return sv_tconst(0, 1); }
static int sv_tfalse(void) { return sv_tconst(0, 0); }
static int sv_arity(int op) { if (op >= O_TUP) return op == O_LAM || op == O_ACONST || op == O_FSEL || op == O_ISC ? 1 : op == O_ASTORE ? 3 : op == O_ASEL || op == O_VEQ || op == O_AEQ ? 2 : 0;
    return op <= O_PARAM ? 0 : op == O_ITE ? 3 : op == O_NOT || op == O_BNOT || op == O_NEG || op >= O_EXTRACT && op != O_CONCAT ? 1 : 2; }

/* concrete semantics, shared by constant folding and model checking */
static u64 sv_udiv(u64 x, u64 y, int w) { return y ? x / y : sv_mask(w); }
static u64 sv_urem(u64 x, u64 y) { return y ? x % y : x; }
static u64 sv_ev(int op, int w, int aw, u64 x, u64 y, u64 z, u64 v) {
    u64 m = sv_mask(w), sm = 1ULL << ((aw ? aw : 1) - 1); int nx = !!(x & sm), ny = !!(y & sm);
    u64 ax = nx ? (-x) & sv_mask(aw) : x, ay = ny ? (-y) & sv_mask(aw) : y;
    switch (op) {
    case O_NOT: return !x;
    case O_AND: return x && y;
    case O_ITE: return x ? y : z;
    case O_EQ: return x == y;
    case O_BNOT: return ~x & m;
    case O_NEG: return -x & m;
    case O_ADD: return (x + y) & m;
    case O_SUB: return (x - y) & m;
    case O_MUL: return (x * y) & m;
    case O_UDIV: return sv_udiv(x, y, w);
    case O_UREM: return sv_urem(x, y);
    case O_SDIV: { u64 q = sv_udiv(ax, ay, w); return (nx ^ ny ? -q : q) & m; }
    case O_SREM: { u64 r = sv_urem(ax, ay); return (nx ? -r : r) & m; }
    case O_BAND: return x & y;
    case O_BOR: return x | y;
    case O_BXOR: return x ^ y;
    case O_SHL: return y >= (u64)w ? 0 : (x << y) & m;
    case O_LSHR: return y >= (u64)w ? 0 : x >> y;
    case O_ASHR: return y >= (u64)w ? (nx ? m : 0) : (u64)(sv_sx(x, w) >> y) & m;
    case O_ULT: return x < y;
    case O_SLT: return sv_sx(x, aw) < sv_sx(y, aw);
    case O_EXTRACT: return (x >> (v & 255)) & m;
    case O_CONCAT: return (x << (w - aw) | y) & m; /* aw = width of the high part */
    case O_SEXT: return (u64)sv_sx(x, aw) & m;
    case O_ZEXT: return x;
    }
    return 0;
}
static int sv_targw(int op, int a) { (void)op; return a >= 0 ? sv_tm[a].w : 0; }

/* smart constructor: folds constants and applies cheap local rewrites, so most unrolled-loop structure
 * collapses before bit-blasting.  Every rewrite is an identity of the concrete semantics above. */
static int sv_tmk(int op, int w, int a, int b, int c, u64 v);
static int sv_tnot(int a) { return sv_tmk(O_NOT, 0, a, -1, -1, 0); }
static int sv_tand(int a, int b) { return sv_tmk(O_AND, 0, a, b, -1, 0); }
static int sv_tor(int a, int b) { return sv_tnot(sv_tand(sv_tnot(a), sv_tnot(b))); }
static int sv_tite(int c, int a, int b) { return sv_tmk(O_ITE, sv_tm[a].w, c, a, b, 0); }
static int sv_teq(int a, int b) { return sv_tmk(O_EQ, 0, a, b, -1, 0); }
/* linear normal form: sums of constant multiples of atoms (mod 2^w) are flattened, merged and rebuilt in atom order,
 * so (g+1)*100 and g*100+100 become the same term and their equality is decided before any bit-blasting */
typedef struct { int t; u64 k; } SvMono;
static int sv_lin_go(int t, u64 k, SvMono *ms, int *n, u64 *c0) {
    SvTm x = sv_tm[t];
    if (x.op == O_CONST) { *c0 += k * x.v; return 1; }
    if (x.op == O_ADD || x.op == O_SUB) return sv_lin_go(x.a[0], k, ms, n, c0) && sv_lin_go(x.a[1], x.op == O_SUB ? -k : k, ms, n, c0);
    if (x.op == O_NEG) return sv_lin_go(x.a[0], -k, ms, n, c0);
    if (x.op == O_MUL && TC(x.a[1])) return sv_lin_go(x.a[0], k * sv_tm[x.a[1]].v, ms, n, c0);
    for (int i = 0; i < *n; i++) if (ms[i].t == t) { ms[i].k += k; return 1; }
    if (*n == 64) return 0;
    ms[(*n)++] = (SvMono){ t, k }; return 1;
}
static int sv_cmp_mono(const void *x, const void *y) { return ((const SvMono *)x)->t - ((const SvMono *)y)->t; }
static int sv_tlin(int w, int a, u64 ka, int b, u64 kb) { /* ka*a + kb*b in normal form; b < 0: ka*a; -1 if too many atoms */
    SvMono ms[64]; int n = 0; u64 c0 = 0, m = sv_mask(w);
    if (!sv_lin_go(a, ka, ms, &n, &c0) || (b >= 0 && !sv_lin_go(b, kb, ms, &n, &c0))) return -1;
    qsort(ms, n, sizeof *ms, sv_cmp_mono); int r = -1;
    for (int i = 0; i < n; i++) { u64 k = ms[i].k & m; if (!k) continue;
        int e = k == 1 ? ms[i].t : k == m ? sv_traw(O_NEG, w, ms[i].t, -1, -1, 0) : sv_traw(O_MUL, w, ms[i].t, sv_tconst(w, k), -1, 0);
        r = r < 0 ? e : sv_traw(O_ADD, w, r, e, -1, 0); }
    c0 &= m; if (r < 0) return sv_tconst(w, c0);
    return c0 ? sv_traw(O_ADD, w, r, sv_tconst(w, c0), -1, 0) : r;
}
/* Ranges.  A 64-bit variable declared and bounded in the same frame (smt.c bounds every length to [0, 2^32]) gets a
 * signed interval, and every 64-bit term an interval derived from its operands (sv_rng: a superset of its values in
 * every model of the frame's assertions).  Comparisons whose operands' intervals settle them fold at construction:
 * a byte read inside a concatenation's first part, or a clamp max(0, min(at, len v)) of an in-range offset, then
 * never reaches the bit-blaster, whose adders cannot see that 24 + n1 + n2 >= 24 + n1 (the codec round trips of typed
 * tables took 10-20 s each, Z3 18 s).  The frame rule keeps it sound: a variable's terms live only inside the scope
 * of the assertion that bounds it (variables are never reused after a pop). */
static int sv_cx_ft[4], sv_cx_fv[4], sv_cx_nf; /* the guards of the ite branches being rebuilt */
static i64 *sv_vrlo, *sv_vrhi; static u8 *sv_vrset; static int *sv_vdepth, sv_vrcap; static int sv_nsframe;
static i64 *sv_rglo, *sv_rghi; static u32 *sv_rgst, sv_rgep = 1; static int sv_rgcap;
#define SV_IMIN ((i64)0x8000000000000000ULL)
#define SV_IMAX ((i64)0x7fffffffffffffffULL)
static void sv_vr_grow(int n) { if (n < sv_vrcap) return; int nc = 2 * n + 64;
    sv_vrlo = realloc(sv_vrlo, nc * sizeof(i64)); sv_vrhi = realloc(sv_vrhi, nc * sizeof(i64)); sv_vrset = realloc(sv_vrset, nc); sv_vdepth = realloc(sv_vdepth, nc * sizeof(int));
    memset(sv_vrset + sv_vrcap, 0, nc - sv_vrcap); sv_vrcap = nc; }
static int sv_fit(__int128 lo, __int128 hi, i64 *l, i64 *h) { if (lo < SV_IMIN || hi > SV_IMAX) { *l = SV_IMIN; *h = SV_IMAX; return 0; } *l = (i64)lo; *h = (i64)hi; return 1; }
static int sv_svar_of(int t);
static void sv_rng(int t, i64 *lo, i64 *hi, int dep) {
    SvTm x = sv_tm[t]; *lo = SV_IMIN; *hi = SV_IMAX;
    if (x.w != 64 || x.par) { if (x.w && x.w < 64 && x.op == O_CONST) *lo = *hi = (i64)x.v; return; }
    if (x.op == O_CONST) { *lo = *hi = (i64)x.v; return; }
    if (x.op == O_VAR) { int v = sv_svar_of(t); if (v >= 0 && v < sv_vrcap && sv_vrset[v]) { *lo = sv_vrlo[v]; *hi = sv_vrhi[v]; } return; }
    if (dep > 48) return;
    if (t < sv_rgcap && sv_rgst[t] == sv_rgep) { *lo = sv_rglo[t]; *hi = sv_rghi[t]; return; }
    i64 al, ah, bl, bh; __int128 L = SV_IMIN, H = SV_IMAX;
    switch (x.op) {
    case O_ZEXT: { int aw = sv_tm[x.a[0]].w; if (aw < 64) { L = 0; H = (aw ? ((__int128)1 << aw) : 2) - 1; } break; }
    case O_CONCAT: { int hw = sv_tm[x.a[0]].w; if (sv_tm[x.a[0]].op == O_CONST && !sv_tm[x.a[0]].v && hw > 0) { L = 0; H = ((__int128)1 << (64 - hw)) - 1; } break; }
    case O_ADD: sv_rng(x.a[0], &al, &ah, dep + 1); sv_rng(x.a[1], &bl, &bh, dep + 1); if ((al != SV_IMIN || ah != SV_IMAX) && (bl != SV_IMIN || bh != SV_IMAX)) { L = (__int128)al + bl; H = (__int128)ah + bh; } break;
    case O_SUB: sv_rng(x.a[0], &al, &ah, dep + 1); sv_rng(x.a[1], &bl, &bh, dep + 1); if ((al != SV_IMIN || ah != SV_IMAX) && (bl != SV_IMIN || bh != SV_IMAX)) { L = (__int128)al - bh; H = (__int128)ah - bl; } break;
    case O_NEG: sv_rng(x.a[0], &al, &ah, dep + 1); if (al != SV_IMIN) { L = -(__int128)ah; H = -(__int128)al; } break;
    case O_MUL: if (sv_tm[x.a[1]].op == O_CONST) { i64 k = (i64)sv_tm[x.a[1]].v; sv_rng(x.a[0], &al, &ah, dep + 1);
            if (al != SV_IMIN || ah != SV_IMAX) { __int128 p = (__int128)al * k, q = (__int128)ah * k; L = p < q ? p : q; H = p < q ? q : p; } } break;
    case O_BAND: sv_rng(x.a[0], &al, &ah, dep + 1); sv_rng(x.a[1], &bl, &bh, dep + 1);
        if (al >= 0 && bl >= 0) { L = 0; H = ah < bh ? ah : bh; } else if (al >= 0) { L = 0; H = ah; } else if (bl >= 0) { L = 0; H = bh; } break;
    case O_BOR: case O_BXOR: sv_rng(x.a[0], &al, &ah, dep + 1); sv_rng(x.a[1], &bl, &bh, dep + 1);
        if (al >= 0 && bl >= 0) { u64 m = (u64)(ah > bh ? ah : bh); m |= m >> 1; m |= m >> 2; m |= m >> 4; m |= m >> 8; m |= m >> 16; m |= m >> 32; L = 0; H = (i64)m; } break;
    case O_LSHR: case O_ASHR: if (sv_tm[x.a[1]].op == O_CONST && sv_tm[x.a[1]].v < 64) { int k = (int)sv_tm[x.a[1]].v; sv_rng(x.a[0], &al, &ah, dep + 1);
            if (al >= 0 || x.op == O_ASHR) { L = al >> k; H = ah >> k; } else if (k) { L = 0; H = (i64)(~0ULL >> k); } } break;
    case O_SHL: if (sv_tm[x.a[1]].op == O_CONST && sv_tm[x.a[1]].v < 64) { int k = (int)sv_tm[x.a[1]].v; sv_rng(x.a[0], &al, &ah, dep + 1);
            if (al >= 0 && al != SV_IMIN && ah != SV_IMAX) { L = (__int128)al << k; H = (__int128)ah << k; } } break;
    case O_ITE: { int c = x.a[0]; i64 tl, th, el, eh; sv_rng(x.a[1], &tl, &th, dep + 1); sv_rng(x.a[2], &el, &eh, dep + 1);
        SvTm C = sv_tm[c]; int neg = 0; if (C.op == O_NOT) { neg = 1; C = sv_tm[C.a[0]]; }
        if ((C.op == O_SLT || C.op == O_ULT) && sv_tm[C.a[0]].w == 64) { /* each branch knows the comparison's outcome */
            int p = C.a[0], q = C.a[1]; i64 pl, ph, ql, qh; sv_rng(p, &pl, &ph, dep + 1); sv_rng(q, &ql, &qh, dep + 1);
            if (C.op == O_SLT || (pl >= 0 && ql >= 0)) {
                int tb = neg ? x.a[2] : x.a[1], eb = neg ? x.a[1] : x.a[2]; i64 *TL = neg ? &el : &tl, *TH = neg ? &eh : &th, *EL = neg ? &tl : &el, *EH = neg ? &th : &eh;
                if (tb == p && qh != SV_IMIN && qh - 1 < *TH) *TH = qh - 1;     /* p < q */
                if (tb == q && pl != SV_IMAX && pl + 1 > *TL) *TL = pl + 1;
                if (eb == p && ql > *EL) *EL = ql;                              /* p >= q */
                if (eb == q && ph < *EH) *EH = ph; } }
        L = tl < el ? tl : el; H = th > eh ? th : eh; break; }
    }
    i64 l, h; sv_fit(L, H, &l, &h); if (l > h) { l = SV_IMIN; h = SV_IMAX; }
    if (t >= sv_rgcap) { int nc = 2 * sv_ntm + 1024; sv_rglo = realloc(sv_rglo, nc * sizeof(i64)); sv_rghi = realloc(sv_rghi, nc * sizeof(i64)); sv_rgst = realloc(sv_rgst, nc * sizeof(u32));
        memset(sv_rgst + sv_rgcap, 0, (nc - sv_rgcap) * sizeof(u32)); sv_rgcap = nc; }
    sv_rgst[t] = sv_rgep; sv_rglo[t] = l; sv_rghi[t] = h; *lo = l; *hi = h;
}
static int sv_tlin(int w, int a, u64 ka, int b, u64 kb);
/* a < b (signed, 64-bit) decided by intervals: 1 true, 0 false, -1 open.  With both operands bounded so that b - a
 * cannot wrap, the difference's own interval (its linear form cancels shared atoms) decides it too. */
static int sv_rg_slt(int a, int b) {
    i64 al, ah, bl, bh; sv_rng(a, &al, &ah, 0); sv_rng(b, &bl, &bh, 0);
    if (ah < bl) return 1; if (al >= bh) return 0;
    if (al == SV_IMIN && ah == SV_IMAX) return -1; if (bl == SV_IMIN && bh == SV_IMAX) return -1;
    i64 dl, dh; if (!sv_fit((__int128)bl - ah, (__int128)bh - al, &dl, &dh)) return -1;
    int d = sv_tlin(64, b, 1, a, ~0ULL); if (d < 0) return -1; sv_rng(d, &dl, &dh, 0);
    if (dl >= 1) return 1; if (dh <= 0) return 0;
    for (int i = 0; i < sv_cx_nf; i++) { /* a guard v <u t of an enclosing ite: t - v >= 1, so b - a >= 1 + min(b - a - (t - v)) */
        int e = sv_tlin(64, d, 1, sv_cx_ft[i], ~0ULL); if (e < 0) continue; e = sv_tlin(64, e, 1, sv_cx_fv[i], 1); if (e < 0) continue;
        i64 el, eh; sv_rng(e, &el, &eh, 0); if (el >= 0 && el != SV_IMIN) return 1; }
    return -1;
}
static u32 *sv_fx_st, sv_fx_gen, sv_fx_next; static u8 *sv_fx_v; static int sv_fx_cap; /* Bool terms a root conjunct fixes */
/* a < b with both sides in [0, 2^62] (no wrap, so unsigned and signed agree) is b - a > 0 over the integers: common
 * atoms cancel and the rest is rebuilt as P < Q, P the atoms with negative coefficients and Q the positive ones and the
 * constant.  i + 1 <u len x + 1 and 17 + n + i <u 17 + n + len x both become i < len x, the claim's own guard, which a
 * root fact then folds (an option field's payload read back after other fields: seconds of SAT over 64-bit adders).
 * The canonical form is only compared, never returned. */
static int sv_lt_canon(int op, int a, int b) {
    i64 al, ah, bl, bh; sv_rng(a, &al, &ah, 0); sv_rng(b, &bl, &bh, 0);
    if (al < 0 || bl < 0 || ah > ((i64)1 << 62) || bh > ((i64)1 << 62)) return -1;
    SvMono ms[64]; int n = 0; u64 c0 = 0; if (!sv_lin_go(b, 1, ms, &n, &c0) || !sv_lin_go(a, ~0ULL, ms, &n, &c0)) return -1;
    qsort(ms, n, sizeof *ms, sv_cmp_mono); int P = -1, Q = -1, na = 0;
    for (int i = 0; i < n; i++) { i64 k = (i64)ms[i].k; if (!k) continue; na++; u64 ak = k < 0 ? (u64)-k : (u64)k;
        int e = ak == 1 ? ms[i].t : sv_traw(O_MUL, 64, ms[i].t, sv_tconst(64, ak), -1, 0);
        if (k < 0) P = P < 0 ? e : sv_traw(O_ADD, 64, P, e, -1, 0); else Q = Q < 0 ? e : sv_traw(O_ADD, 64, Q, e, -1, 0); }
    i64 c = (i64)c0; if (c > 0) Q = Q < 0 ? sv_tconst(64, c) : sv_traw(O_ADD, 64, Q, sv_tconst(64, c), -1, 0);
    else if (c < 0) P = P < 0 ? sv_tconst(64, (u64)-c) : sv_traw(O_ADD, 64, P, sv_tconst(64, (u64)-c), -1, 0);
    if (P < 0) P = sv_tconst(64, 0); if (Q < 0) Q = sv_tconst(64, 0);
    if (!na || (op == O_SLT && P == a && Q == b)) return -1;
    i64 pl, ph, ql, qh; sv_rng(P, &pl, &ph, 0); sv_rng(Q, &ql, &qh, 0); /* P and Q must not wrap either */
    if (pl < 0 || ql < 0 || ph > ((i64)1 << 62) || qh > ((i64)1 << 62)) return -1;
    /* only an answer is used: the canonical comparison is a root fact, or its operands' intervals settle it (rewriting
     * every comparison would hide the guards v <u t that the ite contexts read) */
    int r = sv_rg_slt(P, Q); if (r >= 0) return r ? sv_ttrue() : sv_tfalse();
    if (!sv_fx_gen) return -1; int t = sv_traw(O_SLT, 0, P, Q, -1, 0);
    return t < sv_fx_cap && sv_fx_st[t] == sv_fx_gen ? (sv_fx_v[t] ? sv_ttrue() : sv_tfalse()) : -1;
}
static int sv_rg_on(void) { static int on = -1; if (on < 0) on = !getenv("PURE_SOLVER_NORANGE"); return on; }
/* a bound from an assertion: conjuncts (not (slt x k)), (slt k x), ... on a variable of this frame */
static int sv_rg_tmp, *sv_rg_undo, sv_rg_nundo, sv_rg_capundo; static i64 *sv_rg_undov; /* bounds taken for one check-sat only */
static int sv_rg_assert(int t) { /* 1 if t (a conjunct) gave a bound */
    SvTm x = sv_tm[t]; if (!sv_rg_on()) return 0;
    if (x.op == O_AND && !sv_rg_tmp) { int r = sv_rg_assert(x.a[0]); return sv_rg_assert(x.a[1]) | r; }
    int neg = 0; if (x.op == O_NOT) { neg = 1; x = sv_tm[x.a[0]]; }
    if ((x.op != O_SLT && (x.op != O_EQ || neg)) || sv_tm[x.a[0]].w != 64) return 0;
    int a = x.a[0], b = x.a[1], v, k; i64 c; int var_left;
    i64 cl, ch; /* the other side's interval: a constant, or a term whose range is known (i < len x, len x in [0, 2^32]) */
    if (sv_tm[a].op == O_VAR && sv_tm[b].op == O_CONST) { v = a; c = (i64)sv_tm[b].v; var_left = 1; cl = ch = c; }
    else if (sv_tm[b].op == O_VAR && sv_tm[a].op == O_CONST) { v = b; c = (i64)sv_tm[a].v; var_left = 0; cl = ch = c; }
    else if (sv_tm[a].op == O_VAR && sv_tm[b].op != O_VAR) { v = a; var_left = 1; sv_rng(b, &cl, &ch, 0); if (cl == SV_IMIN && ch == SV_IMAX) return 0; }
    else if (sv_tm[b].op == O_VAR && sv_tm[a].op != O_VAR) { v = b; var_left = 0; sv_rng(a, &cl, &ch, 0); if (cl == SV_IMIN && ch == SV_IMAX) return 0; }
    else return 0;
    k = sv_svar_of(v); if (k < 0 || k >= sv_vrcap || (!sv_rg_tmp && sv_vdepth[k] != sv_nsframe)) return 0;
    if (sv_rg_tmp) { if (sv_rg_nundo == sv_rg_capundo) { sv_rg_capundo = 2 * sv_rg_capundo + 64; sv_rg_undo = realloc(sv_rg_undo, sv_rg_capundo * 2 * sizeof(int)); sv_rg_undov = realloc(sv_rg_undov, sv_rg_capundo * 2 * sizeof(i64)); }
        sv_rg_undo[2 * sv_rg_nundo] = k; sv_rg_undo[2 * sv_rg_nundo + 1] = sv_vrset[k]; sv_rg_undov[2 * sv_rg_nundo] = sv_vrlo[k]; sv_rg_undov[2 * sv_rg_nundo + 1] = sv_vrhi[k]; sv_rg_nundo++; }
    i64 lo = sv_vrset[k] ? sv_vrlo[k] : SV_IMIN, hi = sv_vrset[k] ? sv_vrhi[k] : SV_IMAX;
    /* x < c, not (x < c): x >= c, c < x, not (c < x): x <= c, x = c */
    /* with the other side in [cl, ch]: x < it gives x <= ch - 1, x >= it gives x >= cl, and so on */
    if (x.op == O_EQ) { if (cl > lo) lo = cl; if (ch < hi) hi = ch; }
    else if (var_left && !neg) { if (ch == SV_IMIN) return 0; if (ch - 1 < hi) hi = ch - 1; }
    else if (var_left) { if (cl > lo) lo = cl; }
    else if (!neg) { if (cl == SV_IMAX) return 0; if (cl + 1 > lo) lo = cl + 1; }
    else { if (ch < hi) hi = ch; }
    (void)c;
    if (lo > hi) return 0; /* contradictory: the assertions themselves answer it */
    sv_vrset[k] = 1; sv_vrlo[k] = lo; sv_vrhi[k] = hi;
    if (++sv_rgep == 0) { memset(sv_rgst, 0, sv_rgcap * sizeof(u32)); sv_rgep = 1; }
    return 1;
}
/* Bits.  Extracts, extensions, concatenations, constant shifts and masks are wiring: each result bit is a constant or
 * one bit of an atom.  When the wiring is a single piece (an atom, a slice of one, or a constant), or a slice under
 * zeros, the term is rebuilt as that piece, so reading a value back from its big-endian bytes (table.at64 of
 * table.be64) gives the value itself. */
static int sv_bits(int t, i64 *bt, int dep) { /* bt[i] = 2*(atom*64+bit)+2 for an atom bit, 0/1 for a constant; 0 if not wiring */
    SvTm x = sv_tm[t]; int w = x.w; i64 a[64], b[64];
    if (w == 0 || w > 64) return 0;
    if (x.op == O_CONST) { for (int i = 0; i < w; i++) bt[i] = (x.v >> i) & 1; return 1; }
    if (dep > 0) switch (x.op) {
    case O_EXTRACT: if (!sv_bits(x.a[0], a, dep - 1)) break; for (int i = 0; i < w; i++) bt[i] = a[i + (int)x.v]; return 1;
    case O_ZEXT: { int aw = sv_tm[x.a[0]].w; if (!sv_bits(x.a[0], a, dep - 1)) break; for (int i = 0; i < w; i++) bt[i] = i < aw ? a[i] : 0; return 1; }
    case O_CONCAT: { int lw = sv_tm[x.a[1]].w; if (!sv_bits(x.a[0], a, dep - 1) || !sv_bits(x.a[1], b, dep - 1)) break; for (int i = 0; i < w; i++) bt[i] = i < lw ? b[i] : a[i - lw]; return 1; }
    case O_SHL: case O_LSHR: case O_ASHR: { if (sv_tm[x.a[1]].op != O_CONST || !sv_bits(x.a[0], a, dep - 1)) break; u64 k = sv_tm[x.a[1]].v;
        for (int i = 0; i < w; i++) { u64 j = x.op == O_SHL ? (u64)i - k : (u64)i + k;
            bt[i] = x.op == O_SHL ? ((u64)i < k ? 0 : a[j]) : j < (u64)w ? a[j] : x.op == O_LSHR ? 0 : a[w - 1]; } return 1; }
    case O_BAND: case O_BOR: { if (!sv_bits(x.a[0], a, dep - 1) || !sv_bits(x.a[1], b, dep - 1)) break; int and = x.op == O_BAND;
        for (int i = 0; i < w; i++) { i64 p = a[i], q = b[i];
            if (p < 2 && q < 2) bt[i] = and ? p & q : p | q;
            else if (p < 2) bt[i] = and ? (p ? q : 0) : (p ? 1 : q);
            else if (q < 2) bt[i] = and ? (q ? p : 0) : (q ? 1 : p);
            else if (p == q) bt[i] = p; else return 0; } return 1; }
    default: break; }
    if (w > 64) return 0;
    for (int i = 0; i < w; i++) bt[i] = 2 * ((i64)t * 64 + i) + 2; return 1;
}
static int sv_slice(int t, int hi, int lo) { int w = sv_tm[t].w; return lo == 0 && hi == w - 1 ? t : sv_traw(O_EXTRACT, hi - lo + 1, t, -1, -1, lo); }
static int sv_rewire(int op, int w, int a, int b, int c, u64 v) { /* -1: leave the term as it is */
    i64 bt[64]; int t = sv_traw(op, w, a, b, c, v); if (!sv_bits(t, bt, 6)) return -1;
    int z = w; while (z > 0 && bt[z - 1] == 0) z--; /* zeros on top */
    if (z == 0) return sv_tconst(w, 0);
    int allc = 1; for (int i = 0; i < z; i++) allc &= bt[i] < 2; if (allc) { u64 k = 0; for (int i = 0; i < z; i++) k |= (u64)bt[i] << i; return sv_tconst(w, k); }
    if (bt[0] < 2) return -1; int at = (int)((bt[0] - 2) / 2 / 64), lo = (int)((bt[0] - 2) / 2 % 64);
    for (int i = 1; i < z; i++) if (bt[i] != bt[0] + 2 * i) return -1; /* one run of one atom */
    int p = sv_slice(at, lo + z - 1, lo), r = z == w ? p : sv_traw(O_ZEXT, w, p, -1, -1, 0);
    return r == t ? -1 : r;
}
static int sv_svar_of(int t) { return sv_tm[t].op == O_VAR ? (int)sv_tm[t].v : -1; }
/* Inside ite(v <u t, x, y), v is in [0, max t - 1]: x is rebuilt with that range (an array index guarded by a length,
 * as every bget and slice emits), so offsets past the guard fold too.  Only bit-vector structure is rebuilt, at most
 * SV_CTX_MAX terms, with a memo for this rebuild alone. */
#define SV_CTX_MAX 4000
#define SV_CTX_WORK (2 << 20)
static long sv_cx_work; static int sv_cx_tmp;
static int sv_cx_lim;
static jmp_buf sv_jb; static int *sv_cx_memo; static u32 *sv_cx_st, sv_cx_gen, sv_cx_next; static int sv_cx_cap, sv_cx_n, sv_cx_depth;
static int sv_cx_deep; static int sv_tup_map(int t, int (*f)(int));
/* negated conjunctions of equalities to constants among the root's facts: not (and (= x0 c0) ...), a key's prefix test
 * (users.save-stays-inside: k does not start with "users") */
#define SV_NF 64
static int sv_nf_x[SV_NF][64], sv_nf_n[SV_NF], sv_nnf; /* each fact's leaves */
/* witnesses sv_wit_fact made false: they leave the cone, so the model gives them no bits; false in every model of the root */
static int *sv_wf, sv_nwf, sv_wfcap;
static int sv_wit_fact(int t);
static int sv_cx_go(int t);
/* In a root rebuild (facts on), an ite on x = K (a datatype's case: tag = 0) has each branch rebuilt knowing its answer,
 * as a fact like a root conjunct's: the some-branch of an option claim then folds every read of the payload that the
 * encoding guarded by the same tag.  Each branch gets a memo of its own; at most 3 nested, so the work is at most 8x. */
static int sv_cx_bdepth;
static int sv_cx_case(SvTm x) {
    int c = sv_cx_go(x.a[0]);
    if (TC(c)) return sv_cx_go(sv_tm[c].v ? x.a[1] : x.a[2]);
    if (sv_tm[c].op != O_EQ || !(TC(sv_tm[c].a[0]) || TC(sv_tm[c].a[1]))) return -1;
    if (c >= sv_fx_cap) { int nc = 2 * sv_ntm + 1024; sv_fx_st = realloc(sv_fx_st, nc * sizeof(u32)); sv_fx_v = realloc(sv_fx_v, nc); memset(sv_fx_st + sv_fx_cap, 0, (nc - sv_fx_cap) * sizeof(u32)); sv_fx_cap = nc; }
    u32 os = sv_fx_st[c], og = sv_cx_gen; u8 ov = sv_fx_v[c]; int br[2]; sv_cx_bdepth++;
    for (int k = 0; k < 2; k++) {
        if (!++sv_cx_next) { memset(sv_cx_st, 0, sv_cx_cap * sizeof(u32)); sv_cx_next = 1; } sv_cx_gen = sv_cx_next;
        sv_fx_st[c] = sv_fx_gen; sv_fx_v[c] = (u8)(k == 0); br[k] = sv_cx_go(x.a[1 + k]); }
    sv_cx_bdepth--; sv_fx_st[c] = os; sv_fx_v[c] = ov; sv_cx_gen = og;
    return sv_tite(c, br[0], br[1]);
}
static int sv_cx_go(int t) {
    if (sv_fx_gen && t < sv_fx_cap && sv_fx_st[t] == sv_fx_gen) return sv_fx_v[t] ? sv_ttrue() : sv_tfalse();
    SvTm x = sv_tm[t];
    if (x.op == O_VAR && !x.w && sv_nnf && sv_fx_gen) { int r = sv_wit_fact(t); if (r >= 0) {
        if (sv_nwf == sv_wfcap) { sv_wfcap = 2 * sv_wfcap + 16; sv_wf = realloc(sv_wf, sv_wfcap * sizeof(int)); } sv_wf[sv_nwf++] = t; return r; } }
    if (x.op <= O_PARAM || (x.op >= O_TUP && !sv_cx_deep) || x.par || x.op == O_BOUND || x.op == O_AVAR) return t;
    if (t < sv_cx_cap && sv_cx_st[t] == sv_cx_gen) return sv_cx_memo[t];
    if (++sv_cx_n > sv_cx_lim) sv_fail("ctx"); sv_cx_work++;
    int r;
    if (x.op == O_TUP) r = sv_tup_map(t, sv_cx_go); /* structured terms only in the root pass before the theory closure */
    else if (x.op == O_ITE && sv_fx_gen && sv_cx_bdepth < 3 && (r = sv_cx_case(x)) >= 0) {}
    else { int n = sv_arity(x.op), k[3] = { -1, -1, -1 }; for (int i = 0; i < n; i++) k[i] = sv_cx_go(x.a[i]);
        r = sv_tmk(x.op, x.w, k[0], k[1], k[2], x.v); }
    if (t >= sv_cx_cap) { int nc = 2 * sv_ntm + 1024; sv_cx_memo = realloc(sv_cx_memo, nc * sizeof(int)); sv_cx_st = realloc(sv_cx_st, nc * sizeof(u32)); memset(sv_cx_st + sv_cx_cap, 0, (nc - sv_cx_cap) * sizeof(u32)); sv_cx_cap = nc; }
    sv_cx_st[t] = sv_cx_gen; sv_cx_memo[t] = r; return r;
}
/* a fixed conjunct rebuilt under the other facts: from its arguments, so its own fact does not make it true.  Facts sit
 * in a DAG, so a fact only ever reads facts below it, and every one of them is still asserted: by induction from the
 * lowest, the rebuilt conjunction holds exactly when the original does (when every conjunct was a fact, as in
 * `(or (not (is-some o)) body)`, none was rebuilt and an option's tag stayed in every read of its payload) */
static int sv_cx_fact(int t) {
    int neg = sv_tm[t].op == O_NOT, c = neg ? sv_tm[t].a[0] : t; SvTm x = sv_tm[c];
    if (x.op <= O_PARAM || x.op >= O_TUP || x.par || x.op == O_BOUND || x.op == O_AVAR) return t;
    int n = sv_arity(x.op), k[3] = { -1, -1, -1 }; for (int i = 0; i < n; i++) k[i] = sv_cx_go(x.a[i]);
    int r = sv_tmk(x.op, x.w, k[0], k[1], k[2], x.v); return neg ? sv_tmk(O_NOT, 0, r, -1, -1, 0) : r;
}
static int sv_cx_var, sv_cx_seen;
static int sv_cx_size_ok(int t, int lim, u32 g) { /* at most lim distinct bit-vector terms below t */
    static u32 *mk; static int cap; static int cnt; if (lim == -2) return cnt; if (t >= cap) { int nc = 2 * sv_ntm + 1024; mk = realloc(mk, nc * sizeof(u32)); memset(mk + cap, 0, (nc - cap) * sizeof(u32)); cap = nc; }
    if (lim == -1) { cnt = 0; return 1; }
    SvTm x = sv_tm[t]; if (mk[t] == g) return 1; mk[t] = g; sv_cx_work++; if (t == sv_cx_var) sv_cx_seen = 1; if (x.op <= O_PARAM || x.op >= O_TUP) return 1; if (++cnt > lim) return 0;
    int n = sv_arity(x.op); for (int i = 0; i < n; i++) if (!sv_cx_size_ok(x.a[i], lim, g)) return 0; return 1;
}
/* At check-sat: conjuncts of the root that bound a variable (s >= 500, s <= 599 from a claim's guard) give ranges for the
 * rest, which is rebuilt under them (a status-dispatching mold then folds to its 5xx branch, and the JSON reads of the
 * other branches drop out of the cone).  The bounding conjuncts are kept as they are, so the root stays equivalent. */
static int sv_rg_root(int root, int deep) {
    if (!sv_rg_on() || TC(root)) return root;
    int cap = 4096, n = 0, *cj = malloc(cap * sizeof(int)), st[64], sp = 0; st[sp++] = root;
    while (sp) { int t = st[--sp]; if (sv_tm[t].op == O_AND && sp < 62) { st[sp++] = sv_tm[t].a[1]; st[sp++] = sv_tm[t].a[0]; continue; } if (n == cap) { cap *= 2; cj = realloc(cj, cap * sizeof(int)); } cj[n++] = t; }
    u8 *bd = calloc(n, 1); int nb = 0; sv_rg_tmp = 1; sv_rg_nundo = 0;
    for (int p = 0; p < 2; p++) for (int i = 0; i < n; i++) if (!bd[i] && sv_rg_assert(cj[i])) { bd[i] = 1; nb++; } /* twice: i < len x needs len x's bound, which may come later */
    sv_rg_tmp = 0; int r = root;
    /* a Bool conjunct (or a negated one) fixes that term everywhere else: not (owned d j) leaves only the branch
     * where the job lost its lease, so the other's db writes never reach the bit-blaster */
    if (!++sv_fx_next) { memset(sv_fx_st, 0, sv_fx_cap * sizeof(u32)); sv_fx_next = 1; } sv_fx_gen = sv_fx_next; sv_nnf = 0;
    for (int i = 0; i < n; i++) { int c = cj[i], v = 1; if (sv_tm[c].op == O_NOT) { c = sv_tm[c].a[0]; v = 0; } /* a bounding conjunct fixes its term too: not (= tag 0) also folds every ite on (= tag 0) */
        if (!v && sv_nnf < SV_NF && sv_tm[c].op == O_AND) { /* not (and ...): its leaves, for the array equalities it decides */
            int k = sv_nnf, m = 0, st2[64], sp2 = 0; st2[sp2++] = c;
            while (sp2 && m < 64) { int u = st2[--sp2]; if (sv_tm[u].op == O_AND && sp2 < 62) { st2[sp2++] = sv_tm[u].a[1]; st2[sp2++] = sv_tm[u].a[0]; continue; } sv_nf_x[k][m++] = u; }
            if (!sp2 && m) { sv_nf_n[k] = m; sv_nnf++; nb++; } }
        if (sv_tm[c].w || sv_tm[c].op == O_CONST || sv_tm[c].op == O_AND) continue;
        if (c >= sv_fx_cap) { int nc = 2 * sv_ntm + 1024; sv_fx_st = realloc(sv_fx_st, nc * sizeof(u32)); sv_fx_v = realloc(sv_fx_v, nc); memset(sv_fx_st + sv_fx_cap, 0, (nc - sv_fx_cap) * sizeof(u32)); sv_fx_cap = nc; }
        if (sv_fx_st[c] == sv_fx_gen) { if (sv_fx_v[c] != v) { nb = 0; break; } continue; } /* p and not p: the SAT core answers it */
        sv_fx_st[c] = sv_fx_gen; sv_fx_v[c] = (u8)v; if (!bd[i]) { bd[i] = 2; nb++; } }

    if (!nb) sv_fx_gen = 0;
    if (nb) { u32 og = sv_cx_gen; int on = sv_cx_n, ol = sv_cx_lim; if (!++sv_cx_next) { memset(sv_cx_st, 0, sv_cx_cap * sizeof(u32)); sv_cx_next = 1; } sv_cx_gen = sv_cx_next; sv_cx_n = 0; sv_cx_lim = 1 << 22;
        jmp_buf save; memcpy(save, sv_jb, sizeof save); sv_cx_deep = deep; sv_cx_tmp++;
        if (!setjmp(sv_jb)) { int q = sv_ttrue(); for (int i = 0; i < n; i++) q = sv_tand(q, bd[i] == 2 ? sv_cx_fact(cj[i]) : bd[i] ? cj[i] : sv_cx_go(cj[i])); r = q; } else r = root;
        memcpy(sv_jb, save, sizeof save); sv_cx_tmp--; sv_cx_deep = 0; sv_cx_gen = og; sv_cx_n = on; sv_cx_lim = ol; }
    sv_fx_gen = 0; sv_nnf = 0; /* facts apply to this rebuild only (gen 0: none) */
    while (sv_rg_nundo) { sv_rg_nundo--; int k = sv_rg_undo[2 * sv_rg_nundo]; sv_vrset[k] = (u8)sv_rg_undo[2 * sv_rg_nundo + 1]; sv_vrlo[k] = sv_rg_undov[2 * sv_rg_nundo]; sv_vrhi[k] = sv_rg_undov[2 * sv_rg_nundo + 1]; }
    if (++sv_rgep == 0) { memset(sv_rgst, 0, sv_rgcap * sizeof(u32)); sv_rgep = 1; }
    free(cj); free(bd); return r;
}
/* Work bounds: the size walks and rebuilds of one command (an assert, a check-sat) stop at SV_CTX_WORK terms, and a
 * guard's rebuild outside any temporary context is remembered by the raw ite (users.save-stays-inside built 160,000
 * guarded reads, each walked again on every construction) */
static int *sv_cx_im, sv_cx_imcap;
static int sv_ite_ctx_go(int a, int b);
static int sv_ite_ctx(int a, int b, int c, int w) {
    SvTm C = sv_tm[a]; if (C.op != O_ULT || sv_tm[C.a[0]].op != O_VAR || sv_tm[C.a[0]].w != 64 || sv_cx_depth > 2 || sv_cx_work > SV_CTX_WORK) return -1;
    if (sv_cx_tmp || sv_cx_depth) return sv_ite_ctx_go(a, b);
    int key = sv_traw(O_ITE, w, a, b, c, 0); if (key < sv_cx_imcap && sv_cx_im[key]) return sv_cx_im[key] - 2;
    int r = sv_ite_ctx_go(a, b);
    if (key >= sv_cx_imcap) { int nc = 2 * key + 1024; sv_cx_im = realloc(sv_cx_im, nc * sizeof(int)); memset(sv_cx_im + sv_cx_imcap, 0, (nc - sv_cx_imcap) * sizeof(int)); sv_cx_imcap = nc; }
    sv_cx_im[key] = r + 2; return r;
}
static int sv_ite_ctx_go(int a, int b) { /* b rebuilt under a = (v <u t); -1 if nothing applies */
    SvTm C = sv_tm[a];
    int v = (int)sv_tm[C.a[0]].v; if (v >= sv_vrcap) return -1; i64 tl, th; sv_rng(C.a[1], &tl, &th, 0); if (tl < 0 || th == SV_IMAX || th < 1) return -1;
    i64 lo = 0, hi = th - 1; if (sv_vrset[v]) { if (sv_vrlo[v] > lo) lo = sv_vrlo[v]; if (sv_vrhi[v] < hi) hi = sv_vrhi[v]; if (lo == sv_vrlo[v] && hi == sv_vrhi[v]) return -1; }
    static u32 g; sv_cx_size_ok(b, -1, 0); sv_cx_var = C.a[0]; sv_cx_seen = 0; if (!sv_cx_size_ok(b, SV_CTX_MAX, ++g) || !sv_cx_seen) return -1;
    u8 os = sv_vrset[v]; i64 ol = sv_vrlo[v], oh = sv_vrhi[v]; u32 og = sv_cx_gen; int on = sv_cx_n, olim = sv_cx_lim, odeep = sv_cx_deep; sv_cx_lim = SV_CTX_MAX; sv_cx_deep = 0;
    sv_cx_ft[sv_cx_nf] = C.a[1]; sv_cx_fv[sv_cx_nf++] = C.a[0];
    sv_vrset[v] = 1; sv_vrlo[v] = lo; sv_vrhi[v] = hi; if (++sv_rgep == 0) { memset(sv_rgst, 0, sv_rgcap * sizeof(u32)); sv_rgep = 1; }
    sv_cx_depth++; if (!++sv_cx_next) { memset(sv_cx_st, 0, sv_cx_cap * sizeof(u32)); sv_cx_next = 1; } sv_cx_gen = sv_cx_next; sv_cx_n = 0;
    jmp_buf save; memcpy(save, sv_jb, sizeof save); int r;
    if (!setjmp(sv_jb)) r = sv_cx_go(b); else r = -1;
    memcpy(sv_jb, save, sizeof save);
    sv_cx_depth--; sv_cx_nf--; sv_cx_gen = og; sv_cx_n = on; sv_cx_lim = olim; sv_cx_deep = odeep;
    sv_vrset[v] = os; sv_vrlo[v] = ol; sv_vrhi[v] = oh; if (++sv_rgep == 0) { memset(sv_rgst, 0, sv_rgcap * sizeof(u32)); sv_rgep = 1; }
    return r == b ? -1 : r;
}
static int sv_tmk(int op, int w, int a, int b, int c, u64 v) {
    if (op >= O_TUP || w == 255) return sv_smk(op, w, a, b, c, v);
    int n = sv_arity(op);
    if (n && TC(a) && (n < 2 || TC(b)) && (n < 3 || TC(c)))
        return sv_tconst(w, sv_ev(op, w, op == O_CONCAT ? sv_tm[a].w : sv_targw(op, a), sv_tm[a].v, n > 1 ? sv_tm[b].v : 0, n > 2 ? sv_tm[c].v : 0, v));
    /* bit wiring over ite(c, x, K) with a constant arm is pushed inside, where it folds: table.be64 of a length
     * ite(c, 1 + len x, 0) (an option field's) is bytes ite(c, byte k of 1 + len x, 0), and table.at64 reading them back
     * then rewires to ite(c, 1 + len x, 0) again, the term the offsets past that field are built from (wiring alone
     * cannot rebuild it: each byte is its own ite).  Other operands must be constants or ites on the same condition. */
    if ((op == O_EXTRACT || op == O_ZEXT || op == O_SEXT || op == O_CONCAT || op == O_BAND || op == O_BOR || op == O_BXOR || op == O_SHL || op == O_LSHR || op == O_ASHR) && n <= 2) {
        int ka = sv_tm[a].op == O_ITE && sv_tm[a].w && (TC(sv_tm[a].a[1]) || TC(sv_tm[a].a[2])), kb = n > 1 && sv_tm[b].op == O_ITE && sv_tm[b].w && (TC(sv_tm[b].a[1]) || TC(sv_tm[b].a[2]));
        int cd = ka ? sv_tm[a].a[0] : kb ? sv_tm[b].a[0] : -1;
        if (cd >= 0 && (ka || TC(a)) && (n < 2 || kb || TC(b)) && (!ka || !kb || sv_tm[b].a[0] == cd)) {
            int r[2]; for (int k = 0; k < 2; k++) r[k] = sv_tmk(op, w, ka ? sv_tm[a].a[1 + k] : a, n > 1 ? (kb ? sv_tm[b].a[1 + k] : b) : b, c, v);
            return sv_tite(cd, r[0], r[1]); } }
    u64 m = sv_mask(w);
    if (op == O_MUL && TC(a)) { int t = a; a = b; b = t; }
    if (op == O_ADD || op == O_SUB || op == O_NEG || (op == O_MUL && TC(b))) {
        int r = op == O_NEG ? sv_tlin(w, a, m, -1, 0) : op == O_MUL ? sv_tlin(w, a, sv_tm[b].v, -1, 0) : sv_tlin(w, a, 1, b, op == O_SUB ? m : 1);
        if (r >= 0) return r;
    }
    /* not commutes with slices, and a zero-extended negated bit is 1 minus the bit: popcount(x) + popcount(~x), a sum
     * of the bits and of their complements, then cancels to 64 in the linear form */
    if (op == O_EXTRACT && sv_tm[a].op == O_BNOT) return sv_tmk(O_BNOT, w, sv_tmk(O_EXTRACT, w, sv_tm[a].a[0], -1, -1, v), -1, -1, 0);
    if (op == O_ZEXT && sv_tm[a].op == O_BNOT && sv_tm[a].w == 1) return sv_tmk(O_SUB, w, sv_tconst(w, 1), sv_tmk(O_ZEXT, w, sv_tm[a].a[0], -1, -1, 0), -1, 0);
    if (sv_rg_on()) {
        if (op == O_EQ && sv_tm[a].w == 64) { i64 l1, h1, l2, h2; sv_rng(a, &l1, &h1, 0); sv_rng(b, &l2, &h2, 0);
            if (h1 < l2 || h2 < l1) return sv_tfalse(); }
        if ((op == O_SLT || op == O_ULT) && sv_tm[a].w == 64) { int r = sv_rg_slt(a, b);
            if (r >= 0 && op == O_ULT) { i64 l1, h1, l2, h2; sv_rng(a, &l1, &h1, 0); sv_rng(b, &l2, &h2, 0); if (l1 < 0 || l2 < 0) r = -1; }
            if (r >= 0) return r ? sv_ttrue() : sv_tfalse();
            r = sv_lt_canon(op, a, b); if (r >= 0) return r; }
        if (op == O_EXTRACT || op == O_ZEXT || op == O_CONCAT || op == O_BAND || op == O_BOR || ((op == O_SHL || op == O_LSHR || op == O_ASHR) && TC(b))) {
            int r = sv_rewire(op, w, a, b, c, v); if (r >= 0) return r; }
    }
    switch (op) {
    case O_NOT: if (sv_tm[a].op == O_NOT) return sv_tm[a].a[0]; break;
    case O_AND:
        if (TC(a)) { int t = a; a = b; b = t; }
        if (TC(b)) return sv_tm[b].v ? a : b;
        if (a == b) return a;
        if ((sv_tm[a].op == O_NOT && sv_tm[a].a[0] == b) || (sv_tm[b].op == O_NOT && sv_tm[b].a[0] == a)) return sv_tfalse();
        if (a > b) { int t = a; a = b; b = t; }
        break;
    case O_ITE:
        if (TC(a)) return sv_tm[a].v ? b : c;
        if (b == c) return b;
        if (sv_tm[a].op == O_NOT) return sv_tmk(O_ITE, w, sv_tm[a].a[0], c, b, 0);
        if (sv_tm[b].op == O_ITE && sv_tm[b].a[0] == a) b = sv_tm[b].a[1];
        if (sv_tm[c].op == O_ITE && sv_tm[c].a[0] == a) c = sv_tm[c].a[2];
        if (b == c) return b;
        if (sv_rg_on() && w) { int r = sv_ite_ctx(a, b, c, w); if (r >= 0) return sv_tmk(O_ITE, w, a, r, c, 0); }
        if (sv_rg_on() && (sv_tm[a].op == O_SLT || sv_tm[a].op == O_ULT) && sv_tm[b].w == 64) { /* min/max of ordered operands */
            int p = sv_tm[a].a[0], q = sv_tm[a].a[1];
            if ((b == p && c == q) || (b == q && c == p)) { int r = sv_tm[a].op == O_SLT ? sv_rg_slt(q, p) : -1; /* 0: p <= q */
                if (r == 0) return b == p ? p : q;
                r = sv_tm[a].op == O_SLT ? sv_rg_slt(p, q) : -1; /* 0: q <= p, so p < q is false */
                if (r == 0) return c; } }
        if ((sv_tm[a].op == O_SLT || sv_tm[a].op == O_ULT) && sv_tm[a].a[0] > sv_tm[a].a[1]) { /* min/max: one form for both operand orders */
            int p = sv_tm[a].a[0], q = sv_tm[a].a[1]; /* ite(p<q, p, q) = ite(q<p, q, p) and ite(p<q, q, p) = ite(q<p, p, q), equal also when p = q */
            if ((b == p && c == q) || (b == q && c == p)) return sv_tmk(O_ITE, w, sv_tmk(sv_tm[a].op, 0, q, p, -1, 0), c, b, 0); }
        if (!w) return sv_tor(sv_tand(a, b), sv_tand(sv_tnot(a), c));
        break;
    case O_EQ:
        if (a == b) return sv_ttrue();
        if (TC(a)) { int t = a; a = b; b = t; }
        if (!sv_tm[a].w) { /* Bool */
            if (TC(b)) return sv_tm[b].v ? a : sv_tnot(a);
            if ((sv_tm[a].op == O_NOT && sv_tm[a].a[0] == b) || (sv_tm[b].op == O_NOT && sv_tm[b].a[0] == a)) return sv_tfalse();
        } else if (TC(b) && sv_tm[a].op == O_ITE) { /* (= (ite c k1 x) k) collapses the 0/1 booleans smt.c emits */
            int ic = sv_tm[a].a[0], x = sv_tm[a].a[1], y = sv_tm[a].a[2];
            if (TC(x)) return x == b ? sv_tor(ic, sv_teq(y, b)) : sv_tand(sv_tnot(ic), sv_teq(y, b));
            if (TC(y)) return y == b ? sv_tor(sv_tnot(ic), sv_teq(x, b)) : sv_tand(ic, sv_teq(x, b));
        }
        if (a > b && !TC(b)) { int t = a; a = b; b = t; }
        break;
    case O_BNOT: if (sv_tm[a].op == O_BNOT) return sv_tm[a].a[0]; break;
    case O_NEG: if (sv_tm[a].op == O_NEG) return sv_tm[a].a[0]; break;
    case O_ADD: case O_MUL: case O_BAND: case O_BOR: case O_BXOR:
        if (TC(a) || (a > b && !TC(b))) { int t = a; a = b; b = t; }
        if (TC(b)) {
            u64 k = sv_tm[b].v;
            if (k == 0) { if (op == O_MUL || op == O_BAND) return b; return a; }
            if (op == O_MUL && k == 1) return a;
            if (k == m) { if (op == O_BAND) return a; if (op == O_BOR) return b; if (op == O_BXOR) return sv_tmk(O_BNOT, w, a, -1, -1, 0); }
        }
        if (a == b) { if (op == O_BAND || op == O_BOR) return a; if (op == O_BXOR) return sv_tconst(w, 0); }
        break;
    case O_SUB:
        if (a == b) return sv_tconst(w, 0);
        if (TC(b) && !sv_tm[b].v) return a;
        if (TC(a) && !sv_tm[a].v) return sv_tmk(O_NEG, w, b, -1, -1, 0);
        break;
    case O_SHL: case O_LSHR: case O_ASHR:
        if (TC(b) && !sv_tm[b].v) return a;
        if (TC(a) && !sv_tm[a].v) return a;
        break;
    case O_ULT: if (a == b || (TC(b) && !sv_tm[b].v)) return sv_tfalse(); break;
    case O_SLT: if (a == b) return sv_tfalse(); break;
    }
    return sv_traw(op, w, a, b, c, v);
}

/* define-fun bodies are terms over O_PARAM leaves; application substitutes and re-simplifies */
static int *sb_memo, *sb_stamp, sb_cap, sb_gen; static const int *sb_args;
static int sv_tup_map(int t, int (*f)(int));
static int sv_sb_go(int t) {
    if (!sv_tm[t].par) return t;
    if (sv_tm[t].op == O_PARAM) return sb_args[(u32)sv_tm[t].v];
    if (t < sb_cap && sb_stamp[t] == sb_gen) return sb_memo[t];
    SvTm x = sv_tm[t]; int n = sv_arity(x.op), k[3] = { -1, -1, -1 }, r;
    if (x.op == O_TUP) r = sv_tup_map(t, sv_sb_go);
    else { for (int i = 0; i < n; i++) k[i] = sv_sb_go(x.a[i]);
        r = sv_tmk(x.op, x.w, k[0], k[1], k[2], x.v); }
    if (t >= sb_cap) { int nc = 2 * sv_ntm + 1024; sb_memo = realloc(sb_memo, nc * sizeof(int)); sb_stamp = realloc(sb_stamp, nc * sizeof(int)); memset(sb_stamp + sb_cap, 0, (nc - sb_cap) * sizeof(int)); sb_cap = nc; }
    sb_stamp[t] = sb_gen; sb_memo[t] = r; return r;
}
static int sv_tsubst(int body, const int *args) { sb_args = args; sb_gen++; return sv_sb_go(body); }
/* An application whose bit-vector argument is a small ite tree is pushed through it: f(ite(c, a, b)) = ite(c, f(a), f(b)).
 * A loop's result (one leaf per unrolled exit) passed to a function the loop body also called then expands to the very
 * terms the body built, so structural hashing equates them instead of the SAT core proving two copies equivalent. */
#ifndef SV_PUSH_LEAVES
#define SV_PUSH_LEAVES 64
#endif
static int sv_ite_nc; /* leaves that are not constants: each pushed copy of the body over one is new work for the SAT core */
static int sv_ite_leaves(int t, int lim) { if (sv_tm[t].op != O_ITE || !sv_tm[t].w) { sv_ite_nc += sv_tm[t].op != O_CONST; return 1; } int n = sv_ite_leaves(sv_tm[t].a[1], lim); return n > lim ? n : n + sv_ite_leaves(sv_tm[t].a[2], lim - n); }
static int sv_ite_push_ok(int t) { if (sv_tm[t].op != O_ITE || !sv_tm[t].w) return 0; sv_ite_nc = 0; return sv_ite_leaves(t, SV_PUSH_LEAVES) <= SV_PUSH_LEAVES && sv_ite_nc <= 4; }
static int sv_apply_ite(int body, int *args, int i) { /* one argument only, so the expansion is at most 16 bodies */
    int a = args[i]; if (sv_tm[a].op != O_ITE || !sv_tm[a].w) return sv_tsubst(body, args);
    int r[2]; for (int k = 0; k < 2; k++) { args[i] = sv_tm[a].a[1 + k]; r[k] = sv_apply_ite(body, args, i); }
    args[i] = a; return sv_tite(sv_tm[a].a[0], r[0], r[1]);
}

/* concrete evaluation under a model (memoised over the DAG) */
static u64 *ev_val, *ev_model; static int *ev_stamp, ev_cap, ev_gen, ev_nmodel;
static u64 sv_ev_go(int t) {
    SvTm x = sv_tm[t];
    if (x.op == O_CONST) return x.v;
    if (x.op == O_VAR) return x.v < (u64)ev_nmodel ? ev_model[x.v] : 0;
    if (t < ev_cap && ev_stamp[t] == ev_gen) return ev_val[t];
    int n = sv_arity(x.op); u64 k[3] = { 0, 0, 0 };
    for (int i = 0; i < n; i++) k[i] = sv_ev_go(x.a[i]);
    u64 r = sv_ev(x.op, x.w, x.op == O_CONCAT ? sv_tm[x.a[0]].w : sv_targw(x.op, x.a[0]), k[0], k[1], k[2], x.v);
    if (t >= ev_cap) { int nc = 2 * sv_ntm + 1024; ev_val = realloc(ev_val, nc * sizeof(u64)); ev_stamp = realloc(ev_stamp, nc * sizeof(int)); memset(ev_stamp + ev_cap, 0, (nc - ev_cap) * sizeof(int)); ev_cap = nc; }
    ev_stamp[t] = ev_gen; ev_val[t] = r; return r;
}
static u64 sv_teval(int t) { ev_gen++; return sv_ev_go(t); }

/* ------------------------------------------------------------ SMT-LIB commands -> terms */
typedef struct { int np, *pw, w, body, bad; } SvSFun;
static SvSFun *sv_sfun; static int sv_nsfun;
static int *sv_sbind; static int sv_sbindcap;              /* per symbol: 0 none, t+1 term, -(f+1) function */
static int *sv_strail, sv_nstrail, sv_captrail;               /* (sym, old binding) pairs undone by pop */
static int *sv_sasrt, sv_nsasrt, sv_capasrt;                  /* assertions in scope; -1 = outside the supported fragment */
static int sv_sframe[256][2], sv_nsframe;
static int *sv_svars, sv_nsvars, sv_capvars;                  /* var id -> term */
static int sv_let_sym[1 << 14], sv_let_t[1 << 14], sv_nlet;
static int sv_fn_par_sym[64], sv_fn_npar, sv_fn_parw[64];
static jmp_buf sv_jb; static const char *sv_err;
static int sv_deflim; /* set by smt.c for the next define-fun: the most terms it may build (0 no limit) */
static void sv_fail(const char *m) { sv_err = m; longjmp(sv_jb, 1); }
static void sv_bind(int sym, int v) {
    if (sym >= sv_sbindcap) { int nc = 2 * sym + 1024; sv_sbind = realloc(sv_sbind, nc * sizeof(int)); memset(sv_sbind + sv_sbindcap, 0, (nc - sv_sbindcap) * sizeof(int)); sv_sbindcap = nc; }
    if (sv_nstrail + 2 > sv_captrail) { sv_captrail = 2 * sv_captrail + 1024; sv_strail = realloc(sv_strail, sv_captrail * sizeof(int)); }
    sv_strail[sv_nstrail++] = sym; sv_strail[sv_nstrail++] = sv_sbind[sym]; sv_sbind[sym] = v;
}
static int sv_is(SV *x, const char *s) { return x->n < 0 && !strcmp(sv_name[x->sym], s); }
#include "theory.c"
static int sv_sort(SV *x) {
    if (sv_is(x, "Bool")) return 0;
    if (x->n == 3 && sv_is(x->kid[0], "_") && sv_is(x->kid[1], "BitVec")) { int w = atoi(sv_name[x->kid[2]->sym]); if (w >= 1 && w <= 64) return w; }
    return sv_sort_ext(x);
}
static int sv_lit(const char *s) {
    if (s[0] == '#' && (s[1] == 'x' || s[1] == 'b')) {
        int hex = s[1] == 'x', n = strlen(s + 2), w = hex ? 4 * n : n; if (w < 1 || w > 64) sv_fail("literal width");
        return sv_tconst(w, strtoull(s + 2, 0, hex ? 16 : 2));
    }
    return -1;
}
static int sv_term(SV *x);
static int sv_w(int t, int w) { if (sv_tsort(t) != w) sv_fail("sort mismatch"); return t; }
static int sv_app(int op, SV *x) { /* left-associative chain over bit-vector arguments */
    if (x->n < 3) sv_fail("sv_arity"); int r = sv_term(x->kid[1]), w = sv_tm[r].w; if (!w) sv_fail("bit-vector expected");
    for (int i = 2; i < x->n; i++) r = sv_tmk(op, w, r, sv_w(sv_term(x->kid[i]), w), -1, 0);
    return r;
}
static int sv_cmp(int op, int swap, int neg, SV *x) {
    if (x->n != 3) sv_fail("sv_arity"); int a = sv_term(x->kid[1]), b = sv_term(x->kid[2]);
    if (!sv_tm[a].w || sv_tm[a].w != sv_tm[b].w) sv_fail("sort mismatch");
    int r = swap ? sv_tmk(op, 0, b, a, -1, 0) : sv_tmk(op, 0, a, b, -1, 0); return neg ? sv_tnot(r) : r;
}
static int sv_term(SV *x) {
    if (x->n < 0) {
        const char *s = sv_name[x->sym]; int t = sv_lit(s); if (t >= 0) return t;
        if (!strcmp(s, "true")) return sv_ttrue(); if (!strcmp(s, "false")) return sv_tfalse();
        for (int i = sv_nlet - 1; i >= 0; i--) if (sv_let_sym[i] == x->sym) return sv_let_t[i];
        for (int i = 0; i < sv_fn_npar; i++) if (sv_fn_par_sym[i] == x->sym) return sv_tparam(sv_fn_parw[i], i);
        if (x->sym < sv_sbindcap && sv_sbind[x->sym] > 0) return sv_sbind[x->sym] - 1;
        if (x->sym < sv_sbindcap && sv_sbind[x->sym] < 0 && !sv_sfun[-sv_sbind[x->sym] - 1].np) { SvSFun *f = &sv_sfun[-sv_sbind[x->sym] - 1]; if (f->bad) sv_fail("callee outside fragment"); return f->body; }
        { int t = sv_term_ext_atom(x); if (t >= 0) return t; }
        sv_fail("unknown symbol"); }
    if (!x->n) sv_fail("empty list");
    SV *h = x->kid[0];
    { int t = sv_term_ext(x); if (t >= 0) return t; } /* datatypes, arrays, lambdas */
    if (h->n > 0) { /* indexed operators */
        if (h->n < 3 || !sv_is(h->kid[0], "_") || x->n != 2) sv_fail("unsupported indexed operator");
        int a = sv_term(x->kid[1]), aw = sv_tm[a].w, i = atoi(sv_name[h->kid[2]->sym]); if (!aw) sv_fail("bit-vector expected");
        if (sv_is(h->kid[1], "extract") && h->n == 4) { int lo = atoi(sv_name[h->kid[3]->sym]); if (lo < 0 || i < lo || i >= aw) sv_fail("extract"); return sv_tmk(O_EXTRACT, i - lo + 1, a, -1, -1, lo); }
        if (sv_is(h->kid[1], "zero_extend") || sv_is(h->kid[1], "sign_extend")) { if (aw + i > 64) sv_fail("width > 64"); if (!i) return a;
            return sv_tmk(sv_is(h->kid[1], "zero_extend") ? O_ZEXT : O_SEXT, aw + i, a, -1, -1, 0); }
        sv_fail("unsupported indexed operator");
    }
    const char *s = sv_name[h->sym];
    if (!strcmp(s, "_")) { /* (_ bvN w) */
        if (x->n != 3 || strncmp(sv_name[x->kid[1]->sym], "bv", 2)) sv_fail("unsupported _"); int w = atoi(sv_name[x->kid[2]->sym]);
        if (w < 1 || w > 64) sv_fail("literal width"); return sv_tconst(w, strtoull(sv_name[x->kid[1]->sym] + 2, 0, 10)); }
    if (!strcmp(s, "let")) {
        SV *bs = x->kid[1]; int base = sv_nlet, vals[64]; if (x->n != 3 || bs->n < 0 || bs->n > 64) sv_fail("let");
        for (int i = 0; i < bs->n; i++) vals[i] = sv_term(bs->kid[i]->kid[1]); /* parallel let: values in the outer scope */
        if (sv_nlet + bs->n > (int)(sizeof sv_let_sym / sizeof *sv_let_sym)) sv_fail("let nesting too deep");
        for (int i = 0; i < bs->n; i++) { sv_let_sym[sv_nlet] = bs->kid[i]->kid[0]->sym; sv_let_t[sv_nlet++] = vals[i]; }
        int r = sv_term(x->kid[2]); sv_nlet = base; return r;
    }
    if (!strcmp(s, "not")) { if (x->n != 2) sv_fail("sv_arity"); return sv_tnot(sv_w(sv_term(x->kid[1]), 0)); }
    if (!strcmp(s, "and") || !strcmp(s, "or")) { int o = s[0] == 'o', r = o ? sv_tfalse() : sv_ttrue();
        for (int i = 1; i < x->n; i++) { int a = sv_w(sv_term(x->kid[i]), 0); r = o ? sv_tor(r, a) : sv_tand(r, a); } return r; }
    if (!strcmp(s, "=>")) { if (x->n != 3) sv_fail("sv_arity"); return sv_tor(sv_tnot(sv_w(sv_term(x->kid[1]), 0)), sv_w(sv_term(x->kid[2]), 0)); }
    if (!strcmp(s, "xor")) { if (x->n != 3) sv_fail("sv_arity"); return sv_tnot(sv_teq(sv_w(sv_term(x->kid[1]), 0), sv_w(sv_term(x->kid[2]), 0))); }
    if (!strcmp(s, "=") || !strcmp(s, "distinct")) {
        if (x->n < 3) sv_fail("sv_arity"); int d = s[0] == 'd', r = sv_ttrue(), k[64]; if (x->n > 65) sv_fail("sv_arity");
        for (int i = 1; i < x->n; i++) { k[i] = sv_term(x->kid[i]); if (sv_tsort(k[i]) != sv_tsort(k[1])) sv_fail("sort mismatch"); }
        for (int i = 1; i < x->n; i++) for (int j = d ? i + 1 : i + 1; j < x->n && (d || j == i + 1); j++) r = sv_tand(r, d ? sv_tnot(sv_veq(k[i], k[j])) : sv_veq(k[i], k[j]));
        return r;
    }
    if (!strcmp(s, "ite")) { if (x->n != 4) sv_fail("sv_arity"); int c = sv_w(sv_term(x->kid[1]), 0), a = sv_term(x->kid[2]), b = sv_term(x->kid[3]);
        if (sv_tsort(a) != sv_tsort(b)) sv_fail("sort mismatch"); return sv_tite(c, a, b); }
    static const struct { const char *n; int op; } bin[] = { { "bvadd", O_ADD }, { "bvsub", O_SUB }, { "bvmul", O_MUL }, { "bvudiv", O_UDIV }, { "bvurem", O_UREM },
        { "bvsdiv", O_SDIV }, { "bvsrem", O_SREM }, { "bvand", O_BAND }, { "bvor", O_BOR }, { "bvxor", O_BXOR }, { "bvshl", O_SHL }, { "bvlshr", O_LSHR }, { "bvashr", O_ASHR } };
    for (int i = 0; i < (int)(sizeof bin / sizeof *bin); i++) if (!strcmp(s, bin[i].n)) return sv_app(bin[i].op, x);
    if (!strcmp(s, "bvneg") || !strcmp(s, "bvnot")) { if (x->n != 2) sv_fail("sv_arity"); int a = sv_term(x->kid[1]); if (!sv_tm[a].w) sv_fail("bit-vector expected");
        return sv_tmk(s[2] == 'n' && s[3] == 'e' ? O_NEG : O_BNOT, sv_tm[a].w, a, -1, -1, 0); }
    if (!strcmp(s, "concat")) { if (x->n != 3) sv_fail("sv_arity"); int a = sv_term(x->kid[1]), b = sv_term(x->kid[2]);
        if (!sv_tm[a].w || !sv_tm[b].w || sv_tm[a].w + sv_tm[b].w > 64) sv_fail("concat width"); return sv_tmk(O_CONCAT, sv_tm[a].w + sv_tm[b].w, a, b, -1, 0); }
    static const struct { const char *n; int op, swap, neg; } cmp[] = { { "bvult", O_ULT, 0, 0 }, { "bvugt", O_ULT, 1, 0 }, { "bvule", O_ULT, 1, 1 }, { "bvuge", O_ULT, 0, 1 },
        { "bvslt", O_SLT, 0, 0 }, { "bvsgt", O_SLT, 1, 0 }, { "bvsle", O_SLT, 1, 1 }, { "bvsge", O_SLT, 0, 1 } };
    for (int i = 0; i < 8; i++) if (!strcmp(s, cmp[i].n)) return sv_cmp(cmp[i].op, cmp[i].swap, cmp[i].neg, x);
    if (h->sym < sv_sbindcap && sv_sbind[h->sym] < 0) {
        SvSFun *f = &sv_sfun[-sv_sbind[h->sym] - 1]; int args[64]; if (f->bad) sv_fail("callee outside fragment");
        if (x->n - 1 != f->np) sv_fail("sv_arity");
        for (int i = 0; i < f->np; i++) args[i] = sv_w(sv_term(x->kid[i + 1]), f->pw[i]);
        for (int i = 0; i < f->np; i++) if (sv_ite_push_ok(args[i])) return sv_apply_ite(f->body, args, i);
        return sv_tsubst(f->body, args);
    }
    sv_fail("unsupported operator"); return -1;
}

/* ------------------------------------------------------------ And-Inverter Graph with structural hashing
 * literal = 2*node + negated; node 0 is the constant, so literal 0 is false and 1 is true. */
static int *sv_ag_l, *sv_ag_r, sv_ag_n, sv_ag_cap, *sv_ag_ht, sv_ag_htcap;
static void sv_ag_reset(void) {
    sv_ag_n = 1; if (!sv_ag_cap) { sv_ag_cap = 1 << 16; sv_ag_l = xmalloc(sv_ag_cap * sizeof(int)); sv_ag_r = xmalloc(sv_ag_cap * sizeof(int)); }
    sv_ag_l[0] = sv_ag_r[0] = -1; if (!sv_ag_ht) { sv_ag_htcap = 1 << 17; sv_ag_ht = xmalloc(sv_ag_htcap * sizeof(int)); } memset(sv_ag_ht, 0, sv_ag_htcap * sizeof(int));
}
static int sv_ag_new(int l, int r) {
    if (sv_ag_n >= 1 << 23) sv_fail("AIG limit (8M nodes)"); /* a query this size would take gigabytes in the SAT core; the next query rebuilds the AIG */
    if (sv_ag_n == sv_ag_cap) { sv_ag_cap *= 2; sv_ag_l = realloc(sv_ag_l, sv_ag_cap * sizeof(int)); sv_ag_r = realloc(sv_ag_r, sv_ag_cap * sizeof(int)); }
    sv_ag_l[sv_ag_n] = l; sv_ag_r[sv_ag_n] = r; return sv_ag_n++;
}
static int sv_ag_input(void) { return 2 * sv_ag_new(-1, -1); }
static u64 sv_ag_h(int a, int b) { return fmix((u64)(u32)a << 32 | (u32)b); }
static int sv_g_and(int a, int b) {
    if (a > b) { int t = a; a = b; b = t; }
    if (a == 0) return 0; if (a == 1 || a == b) return b; if (a == (b ^ 1)) return 0;
    if (2 * sv_ag_n >= sv_ag_htcap) {
        free(sv_ag_ht); sv_ag_htcap *= 2; sv_ag_ht = xcalloc(sv_ag_htcap, sizeof(int));
        for (int k = 1; k < sv_ag_n; k++) if (sv_ag_l[k] >= 0) { u64 i = sv_ag_h(sv_ag_l[k], sv_ag_r[k]) & (sv_ag_htcap - 1); while (sv_ag_ht[i]) i = (i + 1) & (sv_ag_htcap - 1); sv_ag_ht[i] = k; }
    }
    u64 i = sv_ag_h(a, b) & (sv_ag_htcap - 1);
    for (; sv_ag_ht[i]; i = (i + 1) & (sv_ag_htcap - 1)) if (sv_ag_l[sv_ag_ht[i]] == a && sv_ag_r[sv_ag_ht[i]] == b) return 2 * sv_ag_ht[i];
    int n = sv_ag_new(a, b); sv_ag_ht[i] = n; return 2 * n;
}
static int sv_g_or(int a, int b) { return sv_g_and(a ^ 1, b ^ 1) ^ 1; }
static int sv_g_xor(int a, int b) { return sv_g_or(sv_g_and(a, b ^ 1), sv_g_and(a ^ 1, b)); }
static int sv_g_mux(int s, int t, int e) { return t == e ? t : sv_g_or(sv_g_and(s, t), sv_g_and(s ^ 1, e)); }
static int sv_g_maj(int a, int b, int c) { return sv_g_or(sv_g_and(a, b), sv_g_and(c, sv_g_or(a, b))); }

/* bit-blasting: each term's bits live in a pool, addressed by offset because the pool grows */
static int *sv_bb_off, *sv_bb_stamp, sv_bb_cap, sv_bb_gen, *sv_bb_pool, sv_bb_n, sv_bb_poolcap;
static int sv_bb_put(const int *r, int w) {
    if (sv_bb_n + w > sv_bb_poolcap) { sv_bb_poolcap = 2 * (sv_bb_n + w) + 4096; sv_bb_pool = realloc(sv_bb_pool, sv_bb_poolcap * sizeof(int)); }
    memcpy(sv_bb_pool + sv_bb_n, r, w * sizeof(int)); sv_bb_n += w; return sv_bb_n - w;
}
static void sv_bb_add(const int *a, const int *b, int c, int *r, int w) { for (int i = 0; i < w; i++) { int x = sv_g_xor(a[i], b[i]); r[i] = sv_g_xor(x, c); c = sv_g_or(sv_g_and(a[i], b[i]), sv_g_and(c, x)); } }
static void sv_bb_neg(const int *a, int *r, int w) { int na[64], z[64]; for (int i = 0; i < w; i++) { na[i] = a[i] ^ 1; z[i] = 0; } sv_bb_add(na, z, 1, r, w); }
static int sv_bb_ult(const int *a, const int *b, int w) { int c = 1; for (int i = 0; i < w; i++) c = sv_g_maj(a[i], b[i] ^ 1, c); return c ^ 1; } /* borrow of a - b */
static void sv_bb_divrem_rel(const int *a, const int *b, int *q, int *r, int w);
static void sv_bb_divrem(const int *a, const int *b, int *q, int *r, int w) { /* restoring division; b = 0 gives q = ~0, r = a as SMT-LIB requires */
    { int k = 0; for (int i = 0; i < w; i++) k += b[i] > 1; if (k) { sv_bb_divrem_rel(a, b, q, r, w); return; } }
    for (int i = 0; i < w; i++) r[i] = 0;
    for (int i = w - 1; i >= 0; i--) {
        int top = r[w - 1]; for (int j = w - 1; j > 0; j--) r[j] = r[j - 1]; r[0] = a[i];
        int d[64], c = 1; for (int j = 0; j < w; j++) { int x = sv_g_xor(r[j], b[j] ^ 1); d[j] = sv_g_xor(x, c); c = sv_g_or(sv_g_and(r[j], b[j] ^ 1), sv_g_and(c, x)); }
        int ge = sv_g_or(top, c); q[i] = ge; for (int j = 0; j < w; j++) r[j] = sv_g_mux(ge, d[j], r[j]);
    }
}
/* division by a non-constant: fresh quotient and remainder bits tied to the operands by a relation
 * (b = 0: q = ~0, r = a; else r < b and q*b + r = a with no overflow), instead of a restoring divider.
 * The relation exposes r < b directly, which is what range claims about % need, and the circuit is about
 * the size of the divider's.  The relation is conjoined to the query root (sv_bb_side). */
static int *sv_bb_side, sv_nbbside;
static void sv_bb_divrem_rel(const int *a, const int *b, int *q, int *r, int w) {
    for (int i = 0; i < w; i++) { q[i] = sv_ag_input(); r[i] = sv_ag_input(); }
    int bz = 1, zc = 1; for (int i = 0; i < w; i++) { bz = sv_g_and(bz, b[i] ^ 1); zc = sv_g_and(zc, sv_g_and(q[i], sv_g_xor(r[i], a[i]) ^ 1)); }
    int lt = sv_bb_ult(r, b, w), so[65], p[65], ov = 0; so[w] = 0;
    for (int j = w - 1; j >= 0; j--) so[j] = sv_g_or(so[j + 1], b[j]);
    for (int i = 0; i < w; i++) ov = sv_g_or(ov, sv_g_and(q[i], so[w - i])); /* q_i b_j with i + j >= w: the product is >= 2^w */
    for (int i = 0; i <= w; i++) p[i] = 0;
    for (int i = 0; i < w; i++) { int c = 0; for (int k = i; k <= w; k++) { int y = k - i < w ? sv_g_and(q[i], b[k - i]) : 0, x = sv_g_xor(p[k], y);
            int nc = sv_g_or(sv_g_and(p[k], y), sv_g_and(c, x)); p[k] = sv_g_xor(x, c); c = nc; } }
    ov = sv_g_or(ov, p[w]);
    int c = 0, eq = 1; for (int i = 0; i < w; i++) { int x = sv_g_xor(p[i], r[i]), s = sv_g_xor(x, c); c = sv_g_or(sv_g_and(p[i], r[i]), sv_g_and(c, x)); eq = sv_g_and(eq, sv_g_xor(s, a[i]) ^ 1); }
    int nz = sv_g_and(lt, sv_g_and(ov ^ 1, sv_g_and(c ^ 1, eq)));
    if (!(sv_nbbside & (sv_nbbside - 1))) sv_bb_side = realloc(sv_bb_side, (2 * sv_nbbside + 16) * sizeof(int));
    sv_bb_side[sv_nbbside++] = sv_g_mux(bz, zc, nz);
}
static void sv_bb_shift(int op, const int *a, const int *s, int *r, int w) {
    int fill = op == O_ASHR ? a[w - 1] : 0, cw[64], t[64];
    for (int i = 0; i < w; i++) { r[i] = a[i]; cw[i] = i < 31 && (w >> i) & 1 ? 1 : 0; } /* (w >> i) past 31 is undefined: x86 took it mod 32, so shifts by 64.. were not zero */
    for (int k = 0; (1 << k) < w; k++) {
        int d = 1 << k;
        for (int i = 0; i < w; i++) { int src = op == O_SHL ? i - d : i + d; t[i] = sv_g_mux(s[k], src >= 0 && src < w ? r[src] : fill, r[i]); }
        memcpy(r, t, w * sizeof(int));
    }
    int over = sv_bb_ult(s, cw, w) ^ 1; for (int i = 0; i < w; i++) r[i] = sv_g_mux(over, fill, r[i]);
}
static int *sv_bb_varbits; static int sv_bb_capvar; /* var id -> pool offset + 1 */
/* bit-blasting is post-order over the term DAG with an explicit stack: whole-app terms are tens of thousands of
 * nodes deep, and a recursive walk with 3 KB frames overflowed the default 8 MB stack */
#define SV_BB_DONE(t) ((t) < sv_bb_cap && sv_bb_stamp[t] == sv_bb_gen)
static int sv_bb_node(int t);
static int *sv_bb_st, sv_bb_stcap;
static int sv_bb_go(int t) {
    if (SV_BB_DONE(t)) return sv_bb_off[t];
    int sp = 0; if (!sv_bb_stcap) { sv_bb_stcap = 1024; sv_bb_st = malloc(sv_bb_stcap * sizeof(int)); } sv_bb_st[sp++] = t;
    while (sp) { int u = sv_bb_st[sp - 1]; if (SV_BB_DONE(u)) { sp--; continue; }
        int n = sv_arity(sv_tm[u].op), pend = 0;
        for (int i = n - 1; i >= 0; i--) { int c = sv_tm[u].a[i]; if (!SV_BB_DONE(c)) { if (sp == sv_bb_stcap) { sv_bb_stcap *= 2; sv_bb_st = realloc(sv_bb_st, sv_bb_stcap * sizeof(int)); } sv_bb_st[sp++] = c; pend = 1; } }
        if (!pend) { sv_bb_node(u); sp--; } }
    return sv_bb_off[t];
}
static int sv_bb_node(int t) {
    SvTm x = sv_tm[t]; int w = x.w ? x.w : 1, n = sv_arity(x.op), o[3] = { 0, 0, 0 }, r[64];
    for (int i = 0; i < n; i++) o[i] = sv_bb_off[x.a[i]];
    int A[64], B[64], C[64], aw = n ? (sv_tm[x.a[0]].w ? sv_tm[x.a[0]].w : 1) : 0, bw = n > 1 ? (sv_tm[x.a[1]].w ? sv_tm[x.a[1]].w : 1) : 0;
    if (n > 0) memcpy(A, sv_bb_pool + o[0], aw * sizeof(int));
    if (n > 1) memcpy(B, sv_bb_pool + o[1], bw * sizeof(int));
    if (n > 2) memcpy(C, sv_bb_pool + o[2], w * sizeof(int));
    switch (x.op) {
    case O_CONST: for (int i = 0; i < w; i++) r[i] = (x.v >> i) & 1; break;
    case O_VAR: for (int i = 0; i < w; i++) r[i] = sv_ag_input(); break;
    case O_NOT: r[0] = A[0] ^ 1; break;
    case O_AND: r[0] = sv_g_and(A[0], B[0]); break;
    case O_ITE: for (int i = 0; i < w; i++) r[i] = sv_g_mux(A[0], B[i], C[i]); break;
    case O_EQ: r[0] = 1; for (int i = 0; i < aw; i++) r[0] = sv_g_and(r[0], sv_g_xor(A[i], B[i]) ^ 1); break;
    case O_BNOT: for (int i = 0; i < w; i++) r[i] = A[i] ^ 1; break;
    case O_NEG: sv_bb_neg(A, r, w); break;
    case O_ADD: sv_bb_add(A, B, 0, r, w); break;
    case O_SUB: { int nb[64]; for (int i = 0; i < w; i++) nb[i] = B[i] ^ 1; sv_bb_add(A, nb, 1, r, w); break; }
    case O_MUL: { /* shift-and-add, rows selected by the operand with more constant-zero bits */
        int za = 0, zb = 0; for (int i = 0; i < w; i++) { za += !A[i]; zb += !B[i]; }
        const int *P = za > zb ? B : A, *Q = za > zb ? A : B; int row[64];
        for (int i = 0; i < w; i++) r[i] = 0;
        for (int i = 0; i < w; i++) { if (!Q[i]) continue;
            for (int j = 0; j < w; j++) row[j] = j < i ? 0 : sv_g_and(P[j - i], Q[i]);
            int sum[64]; sv_bb_add(r + i, row + i, 0, sum, w - i); memcpy(r + i, sum, (w - i) * sizeof(int)); }
        break; }
    case O_UDIV: case O_UREM: { int q[64], m[64]; sv_bb_divrem(A, B, q, m, w); memcpy(r, x.op == O_UDIV ? q : m, w * sizeof(int)); break; }
    case O_SDIV: case O_SREM: {
        int sa = A[w - 1], sb = B[w - 1], na[64], nb[64], ua[64], ub[64], q[64], m[64], nr[64];
        sv_bb_neg(A, na, w); sv_bb_neg(B, nb, w);
        for (int i = 0; i < w; i++) { ua[i] = sv_g_mux(sa, na[i], A[i]); ub[i] = sv_g_mux(sb, nb[i], B[i]); }
        sv_bb_divrem(ua, ub, q, m, w); int *v = x.op == O_SDIV ? q : m, s = x.op == O_SDIV ? sv_g_xor(sa, sb) : sa;
        sv_bb_neg(v, nr, w); for (int i = 0; i < w; i++) r[i] = sv_g_mux(s, nr[i], v[i]); break; }
    case O_BAND: for (int i = 0; i < w; i++) r[i] = sv_g_and(A[i], B[i]); break;
    case O_BOR: for (int i = 0; i < w; i++) r[i] = sv_g_or(A[i], B[i]); break;
    case O_BXOR: for (int i = 0; i < w; i++) r[i] = sv_g_xor(A[i], B[i]); break;
    case O_SHL: case O_LSHR: case O_ASHR: sv_bb_shift(x.op, A, B, r, w); break;
    case O_ULT: r[0] = sv_bb_ult(A, B, aw); break;
    case O_SLT: A[aw - 1] ^= 1; B[aw - 1] ^= 1; r[0] = sv_bb_ult(A, B, aw); break;
    case O_EXTRACT: for (int i = 0; i < w; i++) r[i] = A[i + (x.v & 255)]; break;
    case O_CONCAT: for (int i = 0; i < bw; i++) r[i] = B[i]; for (int i = 0; i < aw; i++) r[bw + i] = A[i]; break;
    case O_SEXT: case O_ZEXT: for (int i = 0; i < w; i++) r[i] = i < aw ? A[i] : x.op == O_SEXT ? A[aw - 1] : 0; break;
    default: sv_die("own solver: cannot bit-blast op %d", x.op);
    }
    int off = sv_bb_put(r, w);
    if (x.op == O_VAR) { if ((int)x.v >= sv_bb_capvar) { int nc = 2 * x.v + 64; sv_bb_varbits = realloc(sv_bb_varbits, nc * sizeof(int)); memset(sv_bb_varbits + sv_bb_capvar, 0, (nc - sv_bb_capvar) * sizeof(int)); sv_bb_capvar = nc; } sv_bb_varbits[x.v] = off + 1; }
    if (t >= sv_bb_cap) { int nc = 2 * sv_ntm + 1024; sv_bb_off = realloc(sv_bb_off, nc * sizeof(int)); sv_bb_stamp = realloc(sv_bb_stamp, nc * sizeof(int)); memset(sv_bb_stamp + sv_bb_cap, 0, (nc - sv_bb_cap) * sizeof(int)); sv_bb_cap = nc; }
    sv_bb_stamp[t] = sv_bb_gen; sv_bb_off[t] = off; return off;
}

/* ------------------------------------------------------------ CDCL SAT
 * clause arena: [size][flags: 1 learnt, 2 deleted, lbd << 2][lits...]; the literal a clause implies is lits[0] */
typedef struct { int c, blk; } SvSW;
static int *sv_ca, sv_ca_n, sv_ca_cap, *sv_learnts, sv_nlearnts, sv_caplearnts;
static SvSW **sv_wl; static int *sv_wn, *sv_wcap;
static u8 *sv_lv, *sv_phase; static int *sv_level, *sv_reason, *sv_trail, sv_ntrail, *sv_trail_lim, sv_dl, sv_qhead, sv_nv, *sv_seen;
static double *sv_act, sv_var_inc; static int *sv_heap, sv_nheap, *sv_hpos;
static int sv_sat_cap;
static void sv_h_up(int i) { int v = sv_heap[i]; while (i) { int p = (i - 1) / 2; if (sv_act[sv_heap[p]] >= sv_act[v]) break; sv_heap[i] = sv_heap[p]; sv_hpos[sv_heap[i]] = i; i = p; } sv_heap[i] = v; sv_hpos[v] = i; }
static void sv_h_down(int i) { int v = sv_heap[i]; for (;;) { int c = 2 * i + 1; if (c >= sv_nheap) break; if (c + 1 < sv_nheap && sv_act[sv_heap[c + 1]] > sv_act[sv_heap[c]]) c++; if (sv_act[sv_heap[c]] <= sv_act[v]) break; sv_heap[i] = sv_heap[c]; sv_hpos[sv_heap[i]] = i; i = c; } sv_heap[i] = v; sv_hpos[v] = i; }
static u32 *sv_cmark, sv_cgen; /* incremental: only the current query's cone is decided */
static void sv_h_ins(int v) { if (sv_hpos[v] >= 0 || sv_cmark[v] != sv_cgen) return; sv_heap[sv_nheap] = v; sv_hpos[v] = sv_nheap++; sv_h_up(sv_nheap - 1); }
static int sv_h_pop(void) { int v = sv_heap[0]; sv_hpos[v] = -1; if (--sv_nheap) { sv_heap[0] = sv_heap[sv_nheap]; sv_hpos[sv_heap[0]] = 0; sv_h_down(0); } return v; }
static void sv_bump(int v) {
    if ((sv_act[v] += sv_var_inc) > 1e100) { for (int i = 0; i < sv_nv; i++) sv_act[i] *= 1e-100; sv_var_inc *= 1e-100; }
    if (sv_hpos[v] >= 0) sv_h_up(sv_hpos[v]);
}
/* Incremental SAT: variable v is AIG node v, and the clause database lives for the whole session.  A
 * node's Tseitin clauses only define it, so they, and every clause learnt from them, hold in every later
 * query; a query asserts its root as an assumption (level 1) and decides only its own cone. */
static void sv_sat_grow(int n) {
    if (n <= sv_nv) return;
    if (n > sv_sat_cap) {
        int nc = 2 * n + 1024, L = 2 * nc, oL = 2 * sv_sat_cap;
        sv_lv = realloc(sv_lv, L); sv_phase = realloc(sv_phase, nc); sv_level = realloc(sv_level, nc * sizeof(int)); sv_reason = realloc(sv_reason, nc * sizeof(int));
        sv_trail = realloc(sv_trail, nc * sizeof(int)); sv_trail_lim = realloc(sv_trail_lim, (nc + 1) * sizeof(int)); sv_seen = realloc(sv_seen, nc * sizeof(int));
        sv_act = realloc(sv_act, nc * sizeof(double)); sv_heap = realloc(sv_heap, nc * sizeof(int)); sv_hpos = realloc(sv_hpos, nc * sizeof(int));
        sv_cmark = realloc(sv_cmark, nc * sizeof(u32)); memset(sv_cmark + sv_sat_cap, 0, (nc - sv_sat_cap) * sizeof(u32));
        sv_wl = realloc(sv_wl, L * sizeof(SvSW *)); sv_wn = realloc(sv_wn, L * sizeof(int)); sv_wcap = realloc(sv_wcap, L * sizeof(int));
        for (int i = oL; i < L; i++) { sv_wl[i] = NULL; sv_wcap[i] = 0; }
        sv_sat_cap = nc;
    }
    for (int v = sv_nv; v < n; v++) { sv_lv[2 * v] = sv_lv[2 * v + 1] = 0; sv_phase[v] = 1; sv_seen[v] = 0; sv_act[v] = 0; sv_hpos[v] = -1; sv_reason[v] = -1; sv_level[v] = 0; sv_wn[2 * v] = sv_wn[2 * v + 1] = 0; }
    sv_nv = n;
}
static void sv_sat_reset(void) { for (int i = 0; i < 2 * sv_nv; i++) sv_wn[i] = 0; sv_nv = 0; sv_ca_n = 0; sv_nlearnts = 0; sv_ntrail = sv_qhead = sv_dl = 0; sv_var_inc = 1; sv_nheap = 0; }
static void sv_watch(int l, int c, int blk) {
    if (sv_wn[l] == sv_wcap[l]) { sv_wcap[l] = sv_wcap[l] ? 2 * sv_wcap[l] : 4; sv_wl[l] = realloc(sv_wl[l], sv_wcap[l] * sizeof(SvSW)); }
    sv_wl[l][sv_wn[l]++] = (SvSW){ c, blk };
}
static int sv_clause_new(const int *lits, int n, int learnt, int lbd) {
    if (sv_ca_n + n + 2 > sv_ca_cap) { sv_ca_cap = 2 * (sv_ca_n + n + 2) + (1 << 16); sv_ca = realloc(sv_ca, sv_ca_cap * sizeof(int)); }
    int c = sv_ca_n; sv_ca[c] = n; sv_ca[c + 1] = learnt | lbd << 2; memcpy(sv_ca + c + 2, lits, n * sizeof(int)); sv_ca_n += n + 2;
    sv_watch(lits[0], c, lits[1]); sv_watch(lits[1], c, lits[0]);
    if (learnt) { if (sv_nlearnts == sv_caplearnts) { sv_caplearnts = 2 * sv_caplearnts + 1024; sv_learnts = realloc(sv_learnts, sv_caplearnts * sizeof(int)); } sv_learnts[sv_nlearnts++] = c; }
    return c;
}
static void sv_enq(int l, int r) { sv_lv[l] = 1; sv_lv[l ^ 1] = 2; sv_level[l >> 1] = sv_dl; sv_reason[l >> 1] = r; sv_trail[sv_ntrail++] = l; }
static int sv_propagate(void) {
    while (sv_qhead < sv_ntrail) {
        int fl = sv_trail[sv_qhead++] ^ 1; SvSW *ws = sv_wl[fl]; int n = sv_wn[fl], i = 0, j = 0;
        while (i < n) {
            SvSW w = ws[i++];
            if (sv_lv[w.blk] == 1) { ws[j++] = w; continue; }
            int c = w.c, *L = sv_ca + c + 2; if (sv_ca[c + 1] & 2) continue;
            if (L[0] == fl) { L[0] = L[1]; L[1] = fl; }
            int first = L[0]; if (first != w.blk && sv_lv[first] == 1) { ws[j++] = (SvSW){ c, first }; continue; }
            int sz = sv_ca[c], k = 2; for (; k < sz; k++) if (sv_lv[L[k]] != 2) break;
            if (k < sz) { L[1] = L[k]; L[k] = fl; sv_watch(L[1], c, first); continue; }
            ws[j++] = (SvSW){ c, first };
            if (sv_lv[first] == 2) { while (i < n) ws[j++] = ws[i++]; sv_wn[fl] = j; sv_qhead = sv_ntrail; return c; }
            sv_enq(first, c);
        }
        sv_wn[fl] = j;
    }
    return -1;
}
static void sv_backtrack(int lvl) {
    if (sv_dl <= lvl) return;
    for (int i = sv_ntrail - 1; i >= sv_trail_lim[lvl]; i--) { int v = sv_trail[i] >> 1; sv_lv[2 * v] = sv_lv[2 * v + 1] = 0; sv_reason[v] = -1; sv_phase[v] = sv_trail[i] & 1; sv_h_ins(v); }
    sv_ntrail = sv_qhead = sv_trail_lim[lvl]; sv_dl = lvl;
}
static int *sv_lrn, sv_caplrn, *sv_lvstamp, sv_caplvs, sv_lvgen;
static int sv_analyze(int confl, int *btl, int *lbd) {
    int n = 1, pathc = 0, p = -1, idx = sv_ntrail - 1;
    if (sv_caplrn < sv_nv + 1) { sv_caplrn = 2 * sv_nv + 2; sv_lrn = realloc(sv_lrn, sv_caplrn * sizeof(int)); }
    do {
        int *L = sv_ca + confl + 2, sz = sv_ca[confl];
        for (int k = p < 0 ? 0 : 1; k < sz; k++) {
            int q = L[k], v = q >> 1; if (sv_seen[v] || !sv_level[v]) continue;
            sv_seen[v] = 1; sv_bump(v); if (sv_level[v] >= sv_dl) pathc++; else sv_lrn[n++] = q;
        }
        while (!sv_seen[sv_trail[idx] >> 1]) idx--;
        p = sv_trail[idx--]; confl = sv_reason[p >> 1]; sv_seen[p >> 1] = 0; pathc--;
    } while (pathc > 0);
    sv_lrn[0] = p ^ 1;
    int m = 1; /* drop literals implied by others already in the clause (local minimisation); clear marks after deciding */
    static u8 *sv_keep; static int sv_capkeep; if (sv_capkeep < n) { sv_capkeep = 2 * n; sv_keep = realloc(sv_keep, sv_capkeep); }
    for (int i = 1; i < n; i++) {
        int v = sv_lrn[i] >> 1, r = sv_reason[v]; sv_keep[i] = 1;
        if (r >= 0) { sv_keep[i] = 0; for (int k = 1; k < sv_ca[r]; k++) { int u = sv_ca[r + 2 + k] >> 1; if (!sv_seen[u] && sv_level[u]) { sv_keep[i] = 1; break; } } }
    }
    for (int i = 1; i < n; i++) sv_seen[sv_lrn[i] >> 1] = 0;
    for (int i = 1; i < n; i++) if (sv_keep[i]) sv_lrn[m++] = sv_lrn[i];
    n = m;
    int bi = 1; for (int i = 2; i < n; i++) if (sv_level[sv_lrn[i] >> 1] > sv_level[sv_lrn[bi] >> 1]) bi = i;
    if (n > 1) { int t = sv_lrn[1]; sv_lrn[1] = sv_lrn[bi]; sv_lrn[bi] = t; *btl = sv_level[sv_lrn[1] >> 1]; } else *btl = 0;
    if (sv_caplvs < sv_dl + 2) { sv_caplvs = 2 * sv_dl + 16; sv_lvstamp = realloc(sv_lvstamp, sv_caplvs * sizeof(int)); memset(sv_lvstamp, 0, sv_caplvs * sizeof(int)); sv_lvgen = 0; }
    sv_lvgen++; int d = 0; for (int i = 0; i < n; i++) { int l = sv_level[sv_lrn[i] >> 1]; if (sv_lvstamp[l] != sv_lvgen) { sv_lvstamp[l] = sv_lvgen; d++; } }
    *lbd = d; return n;
}
static int sv_cmp_learnt(const void *x, const void *y) { int a = *(const int *)x, b = *(const int *)y, la = sv_ca[a + 1] >> 2, lb = sv_ca[b + 1] >> 2; return la != lb ? lb - la : sv_ca[b] - sv_ca[a]; }
static void sv_reduce_db(void) { /* delete the worse half of learnt clauses by LBD, keeping reasons and glue clauses */
    qsort(sv_learnts, sv_nlearnts, sizeof(int), sv_cmp_learnt); int j = 0;
    for (int i = 0; i < sv_nlearnts; i++) {
        int c = sv_learnts[i], l0 = sv_ca[c + 2], locked = sv_reason[l0 >> 1] == c && sv_lv[l0] == 1;
        if (i < sv_nlearnts / 2 && !locked && (sv_ca[c + 1] >> 2) > 2) sv_ca[c + 1] |= 2; else sv_learnts[j++] = c;
    }
    sv_nlearnts = j;
}
static volatile int sv_cancel; /* set by another thread: the query in progress answers unknown at its next check (src/session.c) */
static long sv_luby(int x) { int size, seq; for (size = 1, seq = 0; size < x + 1; seq++, size = 2 * size + 1); while (size - 1 != x) { size = (size - 1) >> 1; seq--; x = x % size; } return 1L << seq; }
static long sat_conflicts, sat_decisions, sat_props;
/* 10: unsat, 20: sat, 0: unknown (time budget exhausted, matching the 10 s Z3 timeout smt.c sets) */
static int sat_solve(double budget, int assume) { /* assume: a literal decided first at level 1, or -1 */
    double t0 = now(); int restarts = 0; long next_restart = 100, cl = 0, max_learnts = sv_ca_n / 6 + 4000;
    for (;;) {
        int c = sv_propagate();
        if (c >= 0) {
            sat_conflicts++; cl++; if (!sv_dl) return 10;
            int btl, lbd, n = sv_analyze(c, &btl, &lbd); sv_backtrack(btl);
            if (n == 1) sv_enq(sv_lrn[0], -1); else sv_enq(sv_lrn[0], sv_clause_new(sv_lrn, n, 1, lbd));
            sv_var_inc /= 0.95;
            if ((cl & 63) == 0 && (now() - t0 > budget || sv_cancel)) return 0;
            continue;
        }
        if (cl >= next_restart) { sv_backtrack(0); cl = 0; next_restart = 100 * sv_luby(++restarts); }
        if (sv_nlearnts - sv_ntrail > max_learnts) { sv_reduce_db(); max_learnts += max_learnts / 10; }
        if (assume >= 0 && !sv_dl) { if (sv_lv[assume] == 2) return 10; sv_trail_lim[sv_dl++] = sv_ntrail; if (!sv_lv[assume]) sv_enq(assume, -1); continue; }
        int v = -1; while (sv_nheap) { int u = sv_h_pop(); if (!sv_lv[2 * u]) { v = u; break; } }
        if (v < 0) return 20;
        sat_decisions++; sv_trail_lim[sv_dl++] = sv_ntrail; sv_enq(2 * v + sv_phase[v], -1);
    }
}

/* ------------------------------------------------------------ check-sat: assertions -> AIG -> CNF -> CDCL -> checked model */
static u64 *sv_model; static int sv_nmodel;
static int sv_mode; /* 1 own, 2 check, 3 auto */
static int sv_stats; static double sv_t_blast, sv_t_sat, sv_budget = 10.0; /* seconds per query; then auto mode asks Z3 (it once did after 1 s, which lost proofs Z3 then could not finish) */
static int sv_incr;              /* PURE_SOLVER_INCR=1: keep the AIG and clauses across queries (measured no faster yet: docs/design.md) */
static double sv_timeout;        /* the caller's deadline per query, (set-option :timeout ms); 0: none */
static long sv_sim_sat, sv_nq; static int sv_late; /* the last unknown came from the caller's deadline */   /* queries answered by simulation; queries that reached the SAT core */
static u8 *sv_enc; static int sv_enc_cap, *sv_cst, *sv_cone, sv_cstcap;
static int sv_litval(int l) { int n = l >> 1; if (!n) return l & 1; return (sv_lv[2 * n] == 1) ^ (l & 1); }
static int sv_holds(void) { /* every assertion evaluates to true under sv_model */
    ev_model = sv_model; ev_nmodel = sv_nmodel;
    for (int i = 0; i < sv_nsasrt; i++) if (!sv_teval(sv_sasrt[i])) return 0;
    return 1;
}
/* Random simulation: most refutable queries (an edit that changes behaviour) have counterexamples almost
 * everywhere, and evaluating the term DAG on a few inputs costs microseconds where bit-blasting costs
 * milliseconds.  A hit is a model under the same concrete semantics sv_holds checks, so it is exact. */
static int sv_simulate(int root) {
    static u64 s = 0x2545F4914F6CDD1DULL;
    for (int r = 0; r < 16; r++) {
        for (int v = 0; v < sv_nsvars; v++) { int w = sv_tm[sv_svars[v]].w, b = w ? w : 1; u64 x;
            s ^= s << 13; s ^= s >> 7; s ^= s << 17;
            x = r == 0 ? 0 : r == 1 ? ~0ULL : r == 2 ? 1 : r == 3 ? 1ULL << (b - 1) : r == 4 ? (1ULL << (b - 1)) - 1 : r < 10 ? (s & 255) - 128 : s;
            sv_model[v] = x & sv_mask(w); }
        ev_model = sv_model; ev_nmodel = sv_nmodel;
        if (sv_teval(root) & 1) return 1;
    }
    return 0;
}
/* a definitional clause added at level 0, between queries: literals false at level 0 are dropped, and a clause already true there is never needed */
static void sv_def_clause(int *L, int n) {
    int k = 0; for (int i = 0; i < n; i++) { if (sv_lv[L[i]] == 1) return; if (sv_lv[L[i]] != 2) L[k++] = L[i]; }
    if (!k) sv_die("own solver: definitional clauses unsatisfiable");
    if (k == 1) sv_enq(L[0], -1); else sv_clause_new(L, k, 0, 0);
}

/* Unsat answers are memoised by the shape of the query (PURE_PROOF_CACHE, $PURE_CACHE/unsat).  The key is a 128-bit
 * structural hash of the root after the theory closure and width reduction: a pure bit-vector term DAG, hashed by
 * operator, width, constant and children, with variables numbered by first visit, so it names the formula up to
 * renaming of variables, which keeps satisfiability.  The SAT core's answer is a function of that formula alone (the
 * side constraints are derived from it), so an unsat recorded under the key is the answer any later query of the same
 * shape gets, whatever claim, program or edit produced it.  This is what makes re-proving after an edit cheap when
 * the edit does not reach the queries: a claim whose closure holds the edited function but whose queries never mention
 * it (the function feeds a field the claim does not read) is encoded again and its queries are answered from here.
 * Only unsat is kept (sat needs a model; unknown is tried again), and only the own solver's (a Z3 answer is about the
 * whole text, which the closure may have weakened). */
static int sv_uc_on = -1, sv_uc_skip, sv_lazy; static u64 sv_uc_hits; static u64 *sv_uck; static u32 sv_ucn, sv_uccap; static u64 *sv_uh; static u32 *sv_ug, sv_ugen; static int sv_uhcap;
static int sv_uc_has(u64 a, u64 b) { if (!sv_uccap) return 0; for (u32 i = (u32)a & (sv_uccap - 1);; i = (i + 1) & (sv_uccap - 1)) { u64 *e = sv_uck + 2 * i; if (!e[0] && !e[1]) return 0; if (e[0] == a && e[1] == b) return 1; } }
static void sv_uc_ins(u64 a, u64 b) {
    if (sv_uc_has(a, b)) return;
    if (2 * (sv_ucn + 1) > sv_uccap) { u32 oc = sv_uccap; u64 *ok = sv_uck; sv_uccap = oc ? 2 * oc : 1 << 12; sv_uck = xcalloc(sv_uccap, 16); sv_ucn = 0;
        for (u32 i = 0; i < oc; i++) if (ok[2 * i] || ok[2 * i + 1]) sv_uc_ins(ok[2 * i], ok[2 * i + 1]); free(ok); }
    for (u32 i = (u32)a & (sv_uccap - 1);; i = (i + 1) & (sv_uccap - 1)) { u64 *e = sv_uck + 2 * i; if (!e[0] && !e[1]) { e[0] = a; e[1] = b; sv_ucn++; return; } }
}
static void sv_uc_load(void) {
    sv_uc_on = pack_on && !getenv("PURE_PROOF_CACHE"); if (!sv_uc_on) return;
    char p[1100]; pack_path(p, "unsat"); int fd = open(p, O_RDONLY); if (fd < 0) return; struct stat st;
    if (!fstat(fd, &st) && st.st_size > 0 && st.st_size < (1L << 30)) { u64 *b = xmalloc(st.st_size); flock(fd, LOCK_SH); ssize_t n = read(fd, b, st.st_size); flock(fd, LOCK_UN);
        for (ssize_t i = 0; i + 16 <= n; i += 16) sv_uc_ins(b[i / 8], b[i / 8 + 1]); free(b); }
    close(fd);
}
static void sv_uc_put(u64 a, u64 b) {
    sv_uc_ins(a, b); { u64 e[2] = { a, b }; pack_mark('U', e); } char p[1100]; pack_path(p, "unsat"); int fd = open(p, O_WRONLY | O_CREAT | O_APPEND, 0644); if (fd < 0) return; u64 e[2] = { a, b };
    flock(fd, LOCK_EX); struct stat st; if (!fstat(fd, &st) && st.st_size > (64L << 20)) { if (ftruncate(fd, 0)) {} } if (write(fd, e, 16) != 16) {} flock(fd, LOCK_UN); close(fd);
}
static int sv_rkey(int root, u64 *ka, u64 *kb) { /* 0: the cone still holds a structured term */
    if (sv_uhcap < sv_ntm) { sv_uhcap = 2 * sv_ntm; sv_uh = realloc(sv_uh, sv_uhcap * 16); sv_ug = realloc(sv_ug, sv_uhcap * 4); memset(sv_ug, 0, sv_uhcap * 4); sv_ugen = 0; }
    if (++sv_ugen == 0) { memset(sv_ug, 0, sv_uhcap * 4); sv_ugen = 1; }
    static int *st; static int stcap; int sp = 0; u64 nvar = 0;
    if (stcap < 2 * sv_ntm + 2) { stcap = 2 * sv_ntm + 2; st = realloc(st, stcap * sizeof(int)); }
    st[sp++] = root; st[sp++] = 0;
    while (sp) { int t = st[sp - 2], k = st[sp - 1]; SvTm *x = &sv_tm[t]; if (x->op >= O_TUP || x->op == O_PARAM) return 0;
        int ar = sv_arity(x->op);
        if (k < ar) { st[sp - 1] = k + 1; int c = x->a[k]; if (c >= 0 && sv_ug[c] != sv_ugen) { st[sp++] = c; st[sp++] = 0; } continue; }
        sp -= 2; if (sv_ug[t] == sv_ugen) continue;
        u64 v = x->op == O_VAR ? nvar++ : x->v, h1 = fmix(((u64)x->op << 56 ^ (u64)x->w << 48) + 0x9E3779B97F4A7C15ULL ^ fmix(v)), h2 = fmix(((u64)x->op << 40 ^ (u64)x->w << 32) + 0xC2B2AE3D27D4EB4FULL ^ fmix(v ^ 0x165667B19E3779F9ULL));
        for (int i = 0; i < ar; i++) { int c = x->a[i]; u64 c1 = c >= 0 ? sv_uh[2 * c] : 1, c2 = c >= 0 ? sv_uh[2 * c + 1] : 2;
            h1 = fmix(h1 * 0x9E3779B97F4A7C15ULL ^ c1 ^ (u64)i << 61); h2 = fmix(h2 * 0xD6E8FEB86659FD93ULL ^ c2 ^ (u64)i << 59); }
        sv_uh[2 * t] = h1; sv_uh[2 * t + 1] = h2; sv_ug[t] = sv_ugen; }
    u64 bid = PURE_PROVE_ID; *ka = fmix(sv_uh[2 * root] ^ bid) ^ 0x5555; *kb = fmix(sv_uh[2 * root + 1] + bid); return 1;
}
/* PURE_SOLVER_DUMP: the root handed to bit-blasting, one shared term per line (debugging rewrites) */
static void sv_dump(int root) {
    static const char *nm[] = { "const", "var", "param", "not", "and", "ite", "=", "bvnot", "neg", "+", "-", "*", "udiv", "urem", "sdiv", "srem",
        "&", "|", "^", "shl", "lshr", "ashr", "ult", "slt", "extract", "concat", "sext", "zext" };
    u8 *seen = calloc(sv_ntm, 1); int *st = malloc(sizeof(int) * (sv_ntm + 1)), *ord = malloc(sizeof(int) * (sv_ntm + 1)), sp = 0, no = 0; st[sp++] = root;
    while (sp) { int t = st[sp - 1]; if (seen[t] == 2) { sp--; continue; } if (seen[t] == 1) { seen[t] = 2; ord[no++] = t; sp--; continue; } seen[t] = 1;
        int n = sv_tm[t].op <= O_PARAM ? 0 : sv_arity(sv_tm[t].op); for (int i = 0; i < n; i++) if (!seen[sv_tm[t].a[i]]) st[sp++] = sv_tm[t].a[i]; }
    for (int i = 0; i < no; i++) { int t = ord[i]; SvTm x = sv_tm[t]; if (x.op == O_CONST) continue;
        fprintf(stderr, "t%d:%d = %s", t, x.w, x.op < 28 ? nm[x.op] : "?"); int n = x.op <= O_PARAM ? 0 : sv_arity(x.op);
        for (int j = 0; j < n; j++) { int a = x.a[j]; if (sv_tm[a].op == O_CONST) fprintf(stderr, " #%llx", (unsigned long long)sv_tm[a].v); else fprintf(stderr, " t%d", a); }
        if (x.op == O_EXTRACT || x.op == O_VAR) fprintf(stderr, " [%llu]", (unsigned long long)x.v); fputc('\n', stderr); }
    fprintf(stderr, "root t%d\n", root); free(seen); free(st); free(ord);
}
static const char *sv_check_sat_once(void) {
    /* auto mode hands a query to Z3 after 1 s, but a closure retry (hidden reads, shifted instances) is a query only the
     * own solver's theory makes small: Z3 gets the same text without that and can run unbounded, so these get 10 s */
    double base = sv_mode == 3 && (sv_deep || sv_shift) && sv_budget < 10.0 ? 10.0 : sv_budget;
    sv_retry = 0; sv_nwf = 0; double t0 = now(), budget = sv_timeout > 0 && sv_timeout < base ? sv_timeout : base; sv_late = 0;
    int root = sv_ttrue(); for (int i = 0; i < sv_nsasrt; i++) { if (sv_sasrt[i] < 0) { if (sv_stats) fprintf(stderr, "own solver: an assertion is outside the fragment\n"); return "unknown"; } root = sv_tand(root, sv_sasrt[i]); }
    root = sv_rg_root(root, 1); /* facts and bounds of the root's conjuncts, before reads become constraints */
    if ((root = sv_th_close(root)) < 0) { if (sv_stats) fprintf(stderr, "own solver: theory closure failed (structured term in the cone, or term cap)\n"); return "unknown"; } /* arrays and datatypes -> pure bit-vector constraints */
    root = sv_rg_root(root, 0); /* again over the closure's bit-vectors */
    root = sv_th_shrink(root); /* order-only values -> a few bits */
    /* and after it, until nothing changes (at most 3 rounds): terms that differed only in width before (a datatype's tag
     * tested as 64 and as 3 bits) are one now, and a conjunct a fact folded can bound a variable for the next round
     * (i < (ite (is-some o) (len x) 0) becomes i < len x) */
    for (int k = 0; k < 3; k++) { int r2 = sv_rg_root(root, 0); if (r2 == root) break; root = r2; }
    if (getenv("PURE_SOLVER_DUMP")) sv_dump(root);
    sv_model = realloc(sv_model, (sv_nsvars + 1) * sizeof(u64)); sv_nmodel = sv_nsvars; memset(sv_model, 0, (sv_nsvars + 1) * sizeof(u64));
    if (sv_uc_on < 0) sv_uc_load(); u64 uka = 0, ukb = 0; int uk = !TC(root) && sv_uc_on && sv_rkey(root, &uka, &ukb);
    if (uk && sv_uc_skip) uk = 0;
    if (uk && sv_uc_has(uka, ukb)) { sv_uc_hits++; { u64 e[2] = { uka, ukb }; pack_mark('U', e); } if (sv_stats) fprintf(stderr, "own solver: %d terms, unsat from the cache\n", sv_ntm); return "unsat"; }
    /* sat is kept only from a complete closure (then the root is equisatisfiable with the query) and used only by one:
     * the query is sat, whatever model this run would find; a model asked for later is found then (sv_lazy) */
    /* a model the structured terms refused (an incomplete closure, or an array equality the model cannot back): the
     * root is all the SAT core sees, so the same root gets the same retry; unknown never proves anything */
    /* (a recorded retry is not answered from here: the escalation after it (sv_ext_inc, sv_hidden, the Z3 fallback) needs
     * the state this run's attempt sets, and answering unknown early turned refutations into unknowns, docs/foreign.md) */
    if (uk && !sv_th_incomplete && sv_uc_has(uka, ukb ^ 0x5A7)) { sv_uc_hits++; { u64 e[2] = { uka, ukb ^ 0x5A7 }; pack_mark('U', e); } sv_lazy = 1; if (sv_stats) fprintf(stderr, "own solver: %d terms, sat from the cache\n", sv_ntm); return "sat"; }
    if (TC(root)) { if (sv_tm[root].v && sv_th_incomplete) { sv_retry = 1; return "unknown"; } return sv_tm[root].v ? "sat" : "unsat"; }
    if (sv_simulate(root) && (sv_th_model_fix(), sv_th_model_ok())) { /* a hit resting on an array equality goes to the SAT core */
        sv_sim_sat++; if (sv_stats) fprintf(stderr, "own solver: %d terms, sat by simulation in %.3f ms\n", sv_ntm, (now() - t0) * 1e3); return "sat"; }
    sv_nq++;
    /* the AIG, the bit-blasting memo and the clause database persist across queries (terms are hash-consed
     * for the whole session, so a term blasted once is never blasted again); bounded, then rebuilt */
    if (!sv_incr || !sv_ag_n || sv_ag_n > (1 << 22) || sv_ca_n > (1 << 26)) {
        sv_ag_reset(); sv_bb_gen++; sv_bb_n = 0; if (sv_bb_capvar) memset(sv_bb_varbits, 0, sv_bb_capvar * sizeof(int));
        sv_sat_reset(); if (sv_enc) memset(sv_enc, 0, sv_enc_cap); }
    sv_nbbside = 0; int ag0 = sv_ag_n, ro = sv_bb_go(root), rl = sv_bb_pool[ro];
    for (int i = 0; i < sv_nbbside; i++) rl = sv_g_and(rl, sv_bb_side[i]); /* division relations: encoded with this cone, then kept as units */
    if (rl == 0) return "unsat";
    /* Tseitin over the cone of the root, adding clauses only for nodes no earlier query encoded */
    sv_sat_grow(sv_ag_n); if (sv_ag_n > sv_enc_cap) { int nc = 2 * sv_ag_n; sv_enc = realloc(sv_enc, nc); memset(sv_enc + sv_enc_cap, 0, nc - sv_enc_cap); sv_enc_cap = nc; }
    if (sv_cstcap < sv_ag_n) { sv_cstcap = 2 * sv_ag_n; sv_cst = realloc(sv_cst, sv_cstcap * sizeof(int)); sv_cone = realloc(sv_cone, sv_cstcap * sizeof(int)); }
    if (++sv_cgen == 0) { memset(sv_cmark, 0, sv_sat_cap * sizeof(u32)); sv_cgen = 1; }
    for (int i = 0; i < sv_nheap; i++) sv_hpos[sv_heap[i]] = -1; sv_nheap = 0;
    int ns = 0, ncone = 0; long ncl = 0; if (rl > 1) { sv_cst[ns++] = rl >> 1; sv_cmark[rl >> 1] = sv_cgen; }
    while (ns) { int x = sv_cst[--ns]; sv_cone[ncone++] = x; if (sv_ag_l[x] < 0) continue;
        if (!sv_enc[x]) { sv_enc[x] = 1; int o = 2 * x, a = sv_ag_l[x], b = sv_ag_r[x], c1[2] = { o ^ 1, a }, c2[2] = { o ^ 1, b }, c3[3] = { o, a ^ 1, b ^ 1 };
            sv_def_clause(c1, 2); sv_def_clause(c2, 2); sv_def_clause(c3, 3); ncl += 3; }
        for (int k = 0; k < 2; k++) { int c = (k ? sv_ag_r[x] : sv_ag_l[x]) >> 1; if (sv_cmark[c] != sv_cgen) { sv_cmark[c] = sv_cgen; sv_cst[ns++] = c; } } }
    for (int i = 0; i < sv_nbbside; i++) if (sv_bb_side[i] > 1) { int L = sv_bb_side[i]; sv_def_clause(&L, 1); } /* q, r are defined by it in every later query */
    double t1 = now(); sv_t_blast += t1 - t0;
    int res = 0;
    if (t1 - t0 <= budget && !sv_cancel) {
        for (int i = 0; i < ncone; i++) if (!sv_lv[2 * sv_cone[i]]) sv_h_ins(sv_cone[i]); /* the decision candidates: this cone only */
        long c0 = sat_conflicts; res = rl > 1 ? sat_solve(budget - (t1 - t0), rl) : 20;
        if (sv_stats) fprintf(stderr, "own solver: %d terms, %d aig nodes (%d new), cone %d, %ld new clauses, %d learnt kept, %ld conflicts, blast %.2f ms, sat %.2f ms -> %s\n",
                              sv_ntm, sv_ag_n, sv_ag_n - ag0, ncone, ncl, sv_nlearnts, sat_conflicts - c0, (t1 - t0) * 1e3, (now() - t1) * 1e3, res == 10 ? "unsat" : res == 20 ? "sat" : "unknown");
    }
    sv_t_sat += now() - t1;
    if (res == 20) for (int v = 0; v < sv_nsvars; v++) if (v < sv_bb_capvar && sv_bb_varbits[v]) {
        int off = sv_bb_varbits[v] - 1, w = sv_tm[sv_svars[v]].w ? sv_tm[sv_svars[v]].w : 1; u64 x = 0;
        for (int i = 0; i < w; i++) x |= (u64)sv_litval(sv_bb_pool[off + i]) << i;
        sv_model[v] = x; }
    sv_backtrack(0);
    if (res == 10) { if (uk) sv_uc_put(uka, ukb); return "unsat"; }
    if (res == 0) { sv_late = budget < base || sv_cancel; if (sv_stats) fprintf(stderr, "own solver: unknown: out of time\n"); return "unknown"; }
    sv_th_model_fix();
    for (int i = 0; i < sv_nwf; i++) { int v = sv_svar_of(sv_wf[i]); if (v >= 0 && v < sv_nmodel) sv_model[v] = 0; }
    if (!sv_holds()) sv_die("own solver: model fails its own assertions (bit-blasting bug)");
    if (!sv_th_model_ok()) { sv_retry = 1; if (uk) sv_uc_put(uka, ukb ^ 0xE77); return "unknown"; }
    if (uk && !sv_th_incomplete) sv_uc_put(uka, ukb ^ 0x5A7);
    return "sat";
}
/* Extensionality is instantiated lazily: first with witnesses only (cheap, and enough for most unsat answers), then,
 * if the answer rests on an array equality the model cannot back, again with one and two rounds of instances. */
static const char *sv_check_sat_go(void) {
    static int maxr = -1; if (maxr < 0) { const char *v = getenv("PURE_SOLVER_EXT_ROUNDS"); maxr = v ? atoi(v) : 2; }
    const char *r = "unknown";
    /* between the witnesses and instances at every read: instances at constant indices only (a key that is known not
     * to start with a table's prefix differs from every key built from it there; 571 reads x 12 equalities was 5M AIG nodes) */
    sv_shift = sv_hidden = 0; for (sv_xr = 0; sv_xr <= maxr; sv_xr++) { r = sv_check_sat_once(); if (strcmp(r, "unknown") || !sv_retry || !sv_ext_inc) break;
        if (sv_xr == 0 && !sv_late) { sv_xconst = 1; sv_xr = 1; r = sv_check_sat_once(); sv_xconst = 0; sv_xr = 0; if (strcmp(r, "unknown") || !sv_retry || !sv_ext_inc) break; } }
    /* still resting on an array equality: once more with instances at the shifted indices concatenations read at
     * (they help key comparisons and cost others, so they come last) */
    if (!strcmp(r, "unknown") && sv_retry && !sv_late && sv_ext_inc) { sv_shift = 1; for (sv_xr = 1; sv_xr <= maxr; sv_xr++) { r = sv_check_sat_once(); if (strcmp(r, "unknown") || !sv_retry) break; } sv_shift = 0; }
    /* reads that only array values mention (an id read from a function's result, inside a key): with them in the
     * cone, their Ackermann constraints and summary instances: first the reads of functions with summaries, then all.
     * In auto mode also after running out of the first second: Z3 would get the query without that closure */
    for (sv_deep = 1; sv_deep <= 2 && !strcmp(r, "unknown") && (sv_retry || sv_mode == 3) && !sv_late && sv_hidden; sv_deep++) for (sv_xr = 0; sv_xr <= maxr; sv_xr++) { r = sv_check_sat_once(); if (strcmp(r, "unknown") || !sv_retry || !sv_ext_inc) break; }
    sv_deep = 0;
    return r;
}
/* beta reduction and the theory closure can blow up: past 4M new terms (128 MB, plus the hash table) the query answers unknown, so auto asks Z3 instead of running out of memory */
static const char *sv_check_sat(void) {
    sv_tmlim = sv_ntm + (4 << 20); if (setjmp(sv_jb)) { sv_tmlim = 0x7fffffff; if (sv_stats) fprintf(stderr, "own solver: unknown: %s (closure: %d reads, %d array equalities, %d constraints)\n", sv_err, sv_ninrd, sv_ninae, sv_nextra); return "unknown"; }
    const char *r = sv_check_sat_go(); sv_tmlim = 0x7fffffff; return r;
}
static void sv_value(Buf *o, u64 v, int w) {
    if (!w) { bprintf(o, v ? "true" : "false"); return; }
    if (w % 4 == 0) { bprintf(o, "#x"); for (int i = w / 4 - 1; i >= 0; i--) bprintf(o, "%c", "0123456789abcdef"[(v >> (4 * i)) & 15]); }
    else { bprintf(o, "#b"); for (int i = w - 1; i >= 0; i--) bprintf(o, "%c", '0' + (int)((v >> i) & 1)); }
}
static void sv_print(Buf *o, SV *x) {
    if (x->n < 0) { bprintf(o, "%s", sv_name[x->sym]); return; }
    bput(o, "(", 1); for (int i = 0; i < x->n; i++) { if (i) bput(o, " ", 1); sv_print(o, x->kid[i]); } bput(o, ")", 1);
}
static int sv_last_sat;
static void sv_cmd(SV *x, Buf *o) {
    sv_cx_work = 0;
    if (x->n < 1 || x->kid[0]->n >= 0) return;
    const char *c = sv_name[x->kid[0]->sym];
    if (!strcmp(c, "push")) { int k = x->n > 1 ? atoi(sv_name[x->kid[1]->sym]) : 1;
        while (k-- > 0) { if (sv_nsframe == 256) sv_die("own solver: push depth"); sv_sframe[sv_nsframe][0] = sv_nsasrt; sv_sframe[sv_nsframe++][1] = sv_nstrail; } return; }
    if (!strcmp(c, "pop")) { int k = x->n > 1 ? atoi(sv_name[x->kid[1]->sym]) : 1;
        while (k-- > 0 && sv_nsframe) { sv_nsframe--; sv_nsasrt = sv_sframe[sv_nsframe][0];
            while (sv_nstrail > sv_sframe[sv_nsframe][1]) { sv_nstrail -= 2; sv_sbind[sv_strail[sv_nstrail]] = sv_strail[sv_nstrail + 1]; } } return; }
    if (!strcmp(c, "declare-const") || !strcmp(c, "declare-fun")) {
        int fun = c[8] == 'f';
        if (x->n != 3 + fun || (fun && x->kid[2]->n != 0) || setjmp(sv_jb)) { /* outside the fragment: uses answer unknown */
            static SvSFun bad = { 0, 0, 0, 0, 1 }; sv_sfun = realloc(sv_sfun, (sv_nsfun + 1) * sizeof(SvSFun)); sv_sfun[sv_nsfun] = bad; sv_bind(x->kid[1]->sym, -(++sv_nsfun)); return; }
        int w = sv_sort(x->kid[2 + fun]);
        if (w > 64) { sv_bind(x->kid[1]->sym, sv_vfresh(w, -1) + 1); return; }
        if (sv_nsvars == sv_capvars) { sv_capvars = 2 * sv_capvars + 64; sv_svars = realloc(sv_svars, sv_capvars * sizeof(int)); }
        sv_svars[sv_nsvars] = sv_traw(O_VAR, w, -1, -1, -1, sv_nsvars); sv_bind(x->kid[1]->sym, sv_svars[sv_nsvars] + 1);
        sv_vr_grow(sv_nsvars); sv_vrset[sv_nsvars] = 0; sv_vdepth[sv_nsvars] = sv_nsframe; sv_nsvars++; return;
    }
    if (!strcmp(c, "define-fun")) {
        static SvSFun f; memset(&f, 0, sizeof f); f.np = x->n == 5 && x->kid[2]->n > 0 ? x->kid[2]->n : 0; f.pw = xmalloc(64 * sizeof(int));
        if (x->n != 5 || x->kid[2]->n < 0 || x->kid[2]->n > 64) f.bad = 1;
        else if (!setjmp(sv_jb)) {
            /* a function's body that expands past smt.c's limit (PURE_SMT_MAX_TERMS) is left uninterpreted for its callers
             * anyway, so expanding stops there: ae.squish, eight text.replace passes, spent 8 minutes building terms
             * inside a session's 20 ms equivalence proof (1M terms: 3 s) */
            if (sv_deflim) sv_tmlim = sv_ntm + sv_deflim;
            sv_fn_npar = 0; sv_nlet = 0;
            for (int i = 0; i < f.np; i++) { SV *p = x->kid[2]->kid[i]; if (p->n != 2) sv_fail("bad parameter"); sv_fn_par_sym[i] = p->kid[0]->sym; f.pw[i] = sv_fn_parw[i] = sv_sort(p->kid[1]); sv_fn_npar++; }
            f.w = sv_sort(x->kid[3]); f.body = sv_term(x->kid[4]); if (sv_tsort(f.body) != f.w) sv_fail("sort mismatch");
            sv_tmlim = 0x7fffffff;
        } else { f.bad = 1; if (sv_stats) fprintf(stderr, "own solver: define-fun %s outside the fragment: %s\n", sv_name[x->kid[1]->sym], sv_err); } /* outside the fragment: any query that uses it answers unknown */
        sv_fn_npar = 0; sv_nlet = 0;
        sv_sfun = realloc(sv_sfun, (sv_nsfun + 1) * sizeof(SvSFun)); sv_sfun[sv_nsfun] = f; sv_bind(x->kid[1]->sym, -(++sv_nsfun)); return;
    }
    if (!strcmp(c, "assert") && x->n == 2 && x->kid[1]->n == 3 && x->kid[1]->kid[0]->n < 0 && !strcmp(sv_name[x->kid[1]->kid[0]->sym], "forall")) {
        /* (forall ((x S)) body): an axiom, instantiated at check-sat on every index of sort S read from a free array in the
         * query's cone (smt.c emits these only for proved function summaries, one tuple sort per function).  Each instance
         * is a consequence of the axiom, so "unsat" stays sound; a form we cannot read is dropped, which only weakens. */
        SV *q = x->kid[1]; sv_nlet = 0;
        if (q->kid[1]->n == 1 && q->kid[1]->kid[0]->n == 2 && !setjmp(sv_jb)) {
            SV *p = q->kid[1]->kid[0], *body = q->kid[2];
            if (body->n >= 2 && body->kid[0]->n < 0 && !strcmp(sv_name[body->kid[0]->sym], "!")) body = body->kid[1];
            int is = sv_sort(p->kid[1]), id = sv_nbound++, bt = sv_traw(O_BOUND, sv_tw(is), -1, -1, -1, sv_tv(is) | (u32)id);
            sv_let_sym[0] = p->kid[0]->sym; sv_let_t[0] = bt; sv_nlet = 1; int t = sv_term(body); sv_nlet = 0;
            if (!sv_tm[t].w) { sv_ax = realloc(sv_ax, (sv_nax + 1) * 3 * sizeof(int)); sv_ax[3 * sv_nax] = id; sv_ax[3 * sv_nax + 1] = is; sv_ax[3 * sv_nax + 2] = t; sv_nax++; } }
        sv_nlet = 0; return;
    }
    if (!strcmp(c, "assert")) {
        static int t; t = -1; sv_nlet = 0; if (!setjmp(sv_jb) && x->n == 2) { t = sv_term(x->kid[1]); if (sv_tm[t].w) t = -1; } else if (sv_stats) fprintf(stderr, "own solver: assert outside the fragment: %s\n", sv_err);
        if (sv_nsasrt == sv_capasrt) { sv_capasrt = 2 * sv_capasrt + 64; sv_sasrt = realloc(sv_sasrt, sv_capasrt * sizeof(int)); }
        sv_sasrt[sv_nsasrt++] = t; sv_nlet = 0; if (t >= 0) (void)sv_rg_assert(t); return;
    }
    if (!strcmp(c, "declare-datatypes")) { if (!setjmp(sv_jb)) sv_datatypes(x); return; }
    if (!strcmp(c, "check-sat")) { const char *r = sv_check_sat(); sv_last_sat = !strcmp(r, "sat"); bprintf(o, "%s\n", r); return; }
    if (!strcmp(c, "get-value")) {
        if (!sv_last_sat || x->n != 2 || x->kid[1]->n < 0) { bprintf(o, "(error \"model is not available\")\n"); return; }
        ev_model = sv_model; ev_nmodel = sv_nmodel; bput(o, "(", 1);
        for (int i = 0; i < x->kid[1]->n; i++) {
            SV *e = x->kid[1]->kid[i]; sv_nlet = 0; if (i) bput(o, " ", 1); bput(o, "(", 1); sv_print(o, e); bput(o, " ", 1);
            if (setjmp(sv_jb)) bprintf(o, "?"); else sv_vprint(o, sv_term(e));
            bput(o, ")", 1);
        }
        bput(o, ")\n", 2); return;
    }
    if (!strcmp(c, "set-option") && x->n == 3 && x->kid[1]->n < 0 && !strcmp(sv_name[x->kid[1]->sym], ":timeout") && x->kid[2]->n < 0) { sv_timeout = atof(sv_name[x->kid[2]->sym]) / 1e3; return; }
    /* set-logic, set-info, other options, exit: nothing to do */
}

/* ------------------------------------------------------------ the pipe smt.c talks to
 * PURE_SOLVER=own answers every query in-process ("unknown" outside the fragment or after 10 s).  The default, auto,
 * hands Z3 the queries the own solver cannot express (arrays, datatypes) or does not finish within 1 s, started lazily and replayed the
 * transcript, so no Z3 process exists unless such a query arrives.  =z3 leaves smt.c on Z3; =check runs both on
 * every query, fails on any sat/unsat disagreement, and checks Z3's counterexamples against our semantics too. */
static Buf sv_in, sv_out, sv_log; static size_t sv_outpos;
static FILE *sv_zout; static int sv_zfd = -1;
static FILE *sv_trace; /* PURE_SOLVER_LOG=file: the transcript smt.c sent */
static size_t sv_zsent, *sv_lpush; static int sv_nlpush, sv_caplpush, sv_lpush_bad;
static int sv_zlive, sv_from_z3, sv_disagree, sv_queries, sv_fallbacks;
static void sv_zline(char *b, int cap) { if (!fgets(b, cap, sv_zout)) sv_die("z3 died"); b[strcspn(b, "\n")] = 0; }
static pid_t sv_zpid; static int sv_zgone;
static void sv_zkill(void) { kill(sv_zpid, SIGKILL); waitpid(sv_zpid, NULL, 0); close(sv_zfd); fclose(sv_zout); sv_zfd = -1; sv_zout = NULL; sv_zlive = 0; sv_zgone = 1; }
/* Z3 does not always keep its own :timeout (lambdas over datatypes ran for minutes): a fallback answer not back within
 * 20 s is "unknown", and Z3 is stopped and not asked again in this run (each new one would replay the whole log) */
static int sv_zline_by(char *b, int cap, int ms) {
    struct pollfd pf = { fileno(sv_zout), POLLIN, 0 }; /* sv_zout is unbuffered, so nothing waits in stdio */
    if (poll(&pf, 1, ms) <= 0) { sv_zkill(); return 0; }
    sv_zline(b, cap); return 1;
}
/* every write to Z3 goes through here: in auto mode a Z3 that stops reading its input for 20 s (busy on an earlier
 * command) is stopped the same way, so a slow fallback never blocks the proofs; check mode waits for it */
static void sv_zw(const void *p, size_t n) { /* non-blocking in auto mode: a write larger than the pipe's free space blocked in write() itself (billing's proofs hung there for good) */
    const char *c = p; double end = now() + 20.0;
    while (n && sv_zlive) { if (sv_mode == 3) { int left = (int)((end - now()) * 1e3); struct pollfd pf = { sv_zfd, POLLOUT, 0 }; if (left <= 0 || poll(&pf, 1, left) <= 0) { sv_zkill(); return; } }
        ssize_t w = write(sv_zfd, c, n); if (w < 0) { if (errno == EINTR || errno == EAGAIN) continue; sv_die("z3 died"); } c += w; n -= w; }
}
static void sv_zs(const char *t) { sv_zw(t, strlen(t)); }
static void sv_zsexp(Buf *b) { int d = 0, st = 0, c; while ((c = fgetc(sv_zout)) != EOF) { if (c == '(') { d++; st = 1; } if (c == ')') d--; if (c != '\n') bput(b, (char *)&c, 1); if (st && !d) break; } while (c != EOF && c != '\n') c = fgetc(sv_zout); }
static int sv_zspawn(void) {
    if (sv_mode == 3 && (sv_zgone || system("command -v z3 >/dev/null 2>&1"))) return 0;
    int a[2], b[2]; if (pipe(a) || pipe(b)) sv_die("pipe");
    pid_t pid = fork(); if (pid < 0) sv_die("fork");
    if (!pid) { dup2(a[0], 0); dup2(b[1], 1); close(a[1]); close(b[0]); execlp("z3", "z3", "-in", "-smt2", NULL); _exit(127); }
    sv_zpid = pid;
    close(a[0]); close(b[1]); sv_zfd = a[1]; if (sv_mode == 3) fcntl(sv_zfd, F_SETFL, fcntl(sv_zfd, F_GETFL) | O_NONBLOCK); sv_zout = fdopen(b[0], "r"); setvbuf(sv_zout, NULL, _IONBF, 0); sv_zlive = 1;
    sv_zs("(set-option :print-success false)\n(set-option :timeout 10000)\n"); sv_zw(sv_log.p, sv_log.n); sv_zsent = sv_log.n;
    return sv_zlive;
}
/* In auto mode a live Z3 is sent the log only when a fallback needs it (what it has not seen yet), and a push...pop
 * that Z3 never saw is dropped from the log at its pop (it has no effect after the pop).  Forwarding every command as
 * it came made the prover wait on Z3's parsing of each large definition after the first fallback: 2 s claims took 34 s
 * in the feed app's run. */
static void sv_zsync(void) { if (sv_zlive && sv_log.n > sv_zsent) { sv_zw(sv_log.p + sv_zsent, sv_log.n - sv_zsent); sv_zsent = sv_log.n; } }
static int sv_nofb;
static void sv_run(SV *x, const char *txt, size_t len) {
    const char *c = x->n > 0 && x->kid[0]->n < 0 ? sv_name[x->kid[0]->sym] : "";
    /* (set-option :pure-fallback false): unknowns stay unknown (smt.c's own option, never forwarded to Z3) */
    if (!strcmp(c, "set-option") && x->n == 3 && x->kid[1]->n < 0 && !strcmp(sv_name[x->kid[1]->sym], ":pure-fallback")) { sv_nofb = x->kid[2]->n < 0 && !strcmp(sv_name[x->kid[2]->sym], "false"); return; }
    int query = !strcmp(c, "check-sat") || !strcmp(c, "get-value");
    if (sv_trace) { fwrite(txt, 1, len, sv_trace); fputc('\n', sv_trace); fflush(sv_trace); }
    if (!query) { int bare = x->n == 1;
        if (sv_mode == 3 && !strcmp(c, "pop") && bare && !sv_lpush_bad && sv_nlpush && sv_lpush[sv_nlpush - 1] >= sv_zsent) sv_log.n = sv_lpush[--sv_nlpush];
        else { if (!strcmp(c, "push")) { if (!bare) sv_lpush_bad = 1; if (sv_nlpush == sv_caplpush) { sv_caplpush = 2 * sv_caplpush + 16; sv_lpush = realloc(sv_lpush, sv_caplpush * sizeof(size_t)); } sv_lpush[sv_nlpush++] = sv_log.n; }
            else if (!strcmp(c, "pop")) { if (!bare) sv_lpush_bad = 1; else if (sv_nlpush) sv_nlpush--; }
            bput(&sv_log, txt, len); bput(&sv_log, "\n", 1); if (sv_zlive && sv_mode != 3) { sv_zw(txt, len); sv_zs("\n"); sv_zsent = sv_log.n; } } }
    if (sv_mode == 3 && !strcmp(c, "get-value") && sv_from_z3) { /* the model is Z3's */
        Buf zb = { 0 }; sv_zsync(); sv_zw(txt, len); sv_zs("\n"); if (!sv_zlive) { bput(&sv_out, "()\n", 3); return; } sv_zsexp(&zb); bput(&sv_out, zb.p, zb.n); bput(&sv_out, "\n", 1); free(zb.p); return; }
    if (sv_lazy && !strcmp(c, "get-value")) { sv_uc_skip = 1; const char *r = sv_check_sat_go(); sv_uc_skip = 0; sv_last_sat = !strcmp(r, "sat"); } /* the cached sat's model */
    if (!strcmp(c, "check-sat") || !strcmp(c, "get-value")) sv_lazy = 0;
    size_t before = sv_out.n; sv_cmd(x, &sv_out);
    if (!strcmp(c, "check-sat")) sv_from_z3 = 0;
    if (sv_mode == 3 && !sv_nofb && !strcmp(c, "check-sat") && !strncmp(sv_out.p + before, "unknown", 7) && !sv_late && (sv_zlive || sv_zspawn())) {
        char z[256]; sv_zsync(); sv_zs("(check-sat)\n"); sv_fallbacks++;
        if (!sv_zlive || !sv_zline_by(z, sizeof z, 20000)) { if (sv_stats) fprintf(stderr, "own solver: z3 gave no answer in 20 s, stopped\n"); return; }
        sv_out.n = before; bprintf(&sv_out, "%s\n", z); sv_from_z3 = 1; return; }
    if (sv_mode != 2 || !query) return;
    sv_zw(txt, len); sv_zs("\n");
    if (!strcmp(c, "check-sat")) {
        char z[256]; sv_zline(z, sizeof z); sv_queries++;
        const char *own = sv_out.p + before; int ol = (int)strcspn(own, "\n");
        if ((!strcmp(z, "sat") || !strcmp(z, "unsat")) && (ol != (int)strlen(z) || strncmp(own, z, ol)) && strncmp(own, "unknown", 7)) {
            sv_disagree++; fprintf(stderr, "solver cross-check: own says %.*s, z3 says %s\n", ol, own, z); _exit(3); }
    } else { /* does Z3's counterexample satisfy the assertions under our semantics? */
        Buf zb = { 0 }; sv_zsexp(&zb); if (!sv_last_sat) { free(zb.p); return; }
        const char *sp = sv_p, *se = sv_e; sv_p = zb.p; sv_e = zb.p + zb.n; SV *m = sv_read(); sv_p = sp; sv_e = se;
        u64 *sv_keep = xmalloc((sv_nsvars + 1) * sizeof(u64)); memcpy(sv_keep, sv_model, (sv_nsvars + 1) * sizeof(u64)); memset(sv_model, 0, (sv_nsvars + 1) * sizeof(u64));
        int got = 0, need = 0; for (int s = 0; s < sv_sbindcap; s++) need += sv_sbind[s] > 0 && (sv_tm[sv_sbind[s] - 1].op == O_VAR || sv_tm[sv_sbind[s] - 1].w == 255); /* array values are not read back: such a model is partial */
        for (int i = 0; i < m->n; i++) { SV *pr = m->kid[i]; if (pr->n != 2 || pr->kid[0]->n >= 0 || pr->kid[1]->n >= 0) continue; got++;
            int s = pr->kid[0]->sym; const char *v = sv_name[pr->kid[1]->sym]; if (s >= sv_sbindcap || sv_sbind[s] <= 0 || sv_tm[sv_sbind[s] - 1].op != O_VAR) continue;
            sv_model[sv_tm[sv_sbind[s] - 1].v] = v[0] == '#' ? strtoull(v + 2, 0, v[1] == 'x' ? 16 : 2) : !strcmp(v, "true"); }
        if (got == need && !sv_holds()) { fprintf(stderr, "solver cross-check: z3 model %s violates our semantics\n", zb.p); _exit(3); } /* partial models (oracles) are not checkable */
        memcpy(sv_model, sv_keep, (sv_nsvars + 1) * sizeof(u64)); free(sv_keep); free(zb.p);
    }
}
static void sv_write_go(void);
/* The solver's walks (reading nested lets, bit-blasting, closure) recurse along term depth, and a JSON handler's terms
 * nest hundreds of thousands deep: they run on a thread with a 1 GB stack, reserved once (pages are touched only as used). */
static void *sv_write_th(void *a) { (void)a; sv_write_go(); return 0; }
static ssize_t sv_write(void *ck, const char *p, size_t n) {
    (void)ck; bput(&sv_in, p, n);
    static void *stk; static size_t ssz = (size_t)1 << 30;
    if (!stk) { stk = mmap(0, ssz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); if (stk == MAP_FAILED) stk = 0; }
    pthread_t th; pthread_attr_t at; pthread_attr_init(&at);
    if (stk && !pthread_attr_setstack(&at, stk, ssz) && !pthread_create(&th, &at, sv_write_th, 0)) pthread_join(th, 0); else sv_write_go();
    pthread_attr_destroy(&at); return n;
}
static void sv_write_go(void) {
    size_t i = 0, start = 0; int d = 0;
    while (i < sv_in.n) {
        char ch = sv_in.p[i];
        if (ch == ';') { while (i < sv_in.n && sv_in.p[i] != '\n') i++; if (!d) start = i; continue; }
        if (ch == '(') d++;
        else if (ch == ')' && --d == 0) { /* one complete command */
            sv_p = sv_in.p + start; sv_e = sv_in.p + i + 1; while (sv_p < sv_e && *sv_p != '(') sv_p++;
            const char *txt = sv_p; sv_arn = 0; sv_run(sv_read(), txt, sv_e - txt); start = i + 1;
        } else if (!d && isspace((u8)ch)) start = i + 1;
        i++;
    }
    memmove(sv_in.p, sv_in.p + start, sv_in.n - start); sv_in.n -= start;
}
static ssize_t sv_readf(void *ck, char *p, size_t n) {
    (void)ck; size_t k = sv_out.n - sv_outpos; if (k > n) k = n;
    memcpy(p, sv_out.p + sv_outpos, k); sv_outpos += k; if (sv_outpos == sv_out.n) sv_out.n = sv_outpos = 0; return k;
}
#ifdef __APPLE__
static int sv_write_a(void *c, const char *p, int n) { return (int)sv_write(c, p, n); }
static int sv_read_a(void *c, char *p, int n) { return (int)sv_readf(c, p, n); }
#endif
static void sv_report(void) {
    if (sv_mode == 2) fprintf(stderr, "solver cross-check: %d queries, %d disagreements\n", sv_queries, sv_disagree);
    if (sv_stats && sv_fallbacks) fprintf(stderr, "own solver: %d queries handed to z3\n", sv_fallbacks);
    if (sv_stats) fprintf(stderr, "own solver: %ld queries sat by simulation, %ld to the SAT core; blast+cnf %.2f ms, sat %.2f ms in total\n", sv_sim_sat, sv_nq, sv_t_blast * 1e3, sv_t_sat * 1e3);
}
/* returns 1 if the own solver serves smt.c's pipe; 0 to use Z3 directly */
static int solver_open(FILE **in, FILE **out) {
    const char *e = getenv("PURE_SOLVER"); sv_stats = getenv("PURE_SOLVER_STATS") != NULL;
    if (e && !strcmp(e, "z3")) return 0;
    sv_mode = !e || !*e || !strcmp(e, "auto") ? 3 : !strcmp(e, "check") ? 2 : !strcmp(e, "own") ? 1 : 0;
    if (!sv_mode) die("PURE_SOLVER must be auto, own, z3 or check");
    if (getenv("PURE_SOLVER_LOG")) sv_trace = fopen(getenv("PURE_SOLVER_LOG"), "w");
    if (sv_mode == 2) sv_zspawn();
    if (getenv("PURE_SOLVER_INCR") && !strcmp(getenv("PURE_SOLVER_INCR"), "1")) sv_incr = 1;
#ifdef __APPLE__
    *in = funopen(NULL, NULL, sv_write_a, NULL, NULL); *out = funopen(NULL, sv_read_a, NULL, NULL, NULL);
#else
    *in = fopencookie(NULL, "w", (cookie_io_functions_t){ .write = sv_write }); *out = fopencookie(NULL, "r", (cookie_io_functions_t){ .read = sv_readf });
#endif
    if (!*in || !*out) die("solver streams");
    atexit(sv_report); return 1;
}
