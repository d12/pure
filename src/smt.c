/* ------------------------------------------------------------ proofs (SMT-LIB over 64-bit bit-vectors; own solver or Z3) */
static FILE *z3in, *z3out; static double z3_time; static int z3_queries, smt_own, smt_nofb;
#include <sys/resource.h>
static void z3_start(void) {
    /* the own solver walks terms recursively, and whole-app queries are deep: let the main stack grow to 1 GB (it is only touched as it is used) */
    struct rlimit rl; if (!getrlimit(RLIMIT_STACK, &rl) && rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur < (1UL << 30)) { rl.rlim_cur = rl.rlim_max == RLIM_INFINITY || rl.rlim_max > (1UL << 30) ? 1UL << 30 : rl.rlim_max; setrlimit(RLIMIT_STACK, &rl); }
    if (solver_open(&z3in, &z3out)) { smt_own = 1; return; } /* PURE_SOLVER=auto (default) | own | check; z3 falls through */
    int a[2], b[2]; if (pipe(a) || pipe(b)) die("pipe");
    pid_t pid = fork(); if (pid < 0) die("fork");
    if (!pid) { dup2(a[0], 0); dup2(b[1], 1); close(a[1]); close(b[0]); execlp("z3", "z3", "-in", "-smt2", NULL); _exit(127); }
    close(a[0]); close(b[1]); z3in = fdopen(a[1], "w"); z3out = fdopen(b[0], "r");
    fputs("(set-option :print-success false)\n(set-option :timeout 10000)\n", z3in); fflush(z3in);
}
#define ZERO "#x0000000000000000"
#define ONE "#x0000000000000001"
static int smt_tmp, smt_loop, smt_unroll = 64, smt_unroll_sym = 8;
static u64 smt_xc, smt_xmax; /* expanded size of the encoding in progress; the most a callee may expand to (PURE_SMT_MAX_EXPAND) */
/* locals in scope at the current point of the encoding, for loop abstraction */
static Def *smt_cur; static int smt_lambda; /* the definition being encoded; lambda nesting depth */
static int smt_abs_cur, smt_nabs, smt_in_axiom; /* the encoding being built abstracts something; loop remainders abstracted so far; encoding a summary's post */
/* The context of the encoding: the let bindings in scope that hold one value for the whole query (made outside every
 * lambda and loop body), as SMT text, per frame (a define-fun's body, or a callee inlined into a claim).  Invariant
 * inference assumes a loop's free locals equal these values, which is sound because they are those locals' values
 * wherever the loop runs; it lets a loop be checked against the arguments a claim really gives it. */
typedef struct { char *t; int frame, nb; int b[8]; } Ctx;
static int smt_inline_ok, smt_inlined; /* a claim's second encoding inlines callees whose loops gain invariants in its context */
static Ctx *ctx; static int nctx, capctx, ctx_base, ctx_frame, ctx_rootframe, ctx_frames, smt_open, smt_inl; static Def *ctx_root;
static void ctx_push(const char *t, int n, int nb, const int *b) {
    if (nctx == capctx) { capctx = 2 * capctx + 64; ctx = realloc(ctx, capctx * sizeof(Ctx)); }
    Ctx *c = &ctx[nctx++]; c->t = xmalloc(n + 1); memcpy(c->t, t, n); c->t[n] = 0; c->frame = ctx_frame; c->nb = nb; for (int i = 0; i < nb; i++) c->b[i] = b[i];
}
static void ctx_pop(int to) { while (nctx > to) free(ctx[--nctx].t); }
static int ctx_closed(void) { return !smt_lambda && !smt_open && ctx_root && ctx_root->kind == D_PROVE; } /* only claims: a function's own body gains little, and copying its bindings cost seconds on the app */
static int smt_define(Def *d);
/* Sorts: int is a 64-bit vector; a block type T is a datatype (mkT len data)
 * whose data array is canonical (default element outside [0, len)), so SMT
 * equality of two values is equality of what any program can observe. */
static u8 sort_declared[MAXT];
static void smt_sort(Buf *b, int t);
static void elem_sort(Buf *b, int t) { if (t == T_BYTES) bput(b, "(_ BitVec 8)", 12); else smt_sort(b, telem[t]); }
static void smt_dflt(Buf *b, int t) {
    if (tkind[t] == 4) { db_smt_dflt(b); return; }
    if (tkind[t] == 0) { bput(b, ZERO, strlen(ZERO)); return; }
    if (tkind[t] == 3 && defs[telem[t]]->nv) { Def *r = defs[telem[t]]; if (!r->vnf[0]) { bprintf(b, "mkT%d_0", t); return; } /* nullary constructors are bare */
        bprintf(b, "(mkT%d_0", t); for (int i = 0; i < r->vnf[0]; i++) { bput(b, " ", 1); smt_dflt(b, r->vfty[0][i]); } bput(b, ")", 1); return; }
    if (tkind[t] == 3) { Def *r = defs[telem[t]]; bprintf(b, "(mkT%d", t); for (int i = 0; i < r->nf; i++) { bput(b, " ", 1); smt_dflt(b, r->fty[i]); } bput(b, ")", 1); return; }
    bprintf(b, "(mkT%d %s ((as const (Array (_ BitVec 64) ", t, ZERO); elem_sort(b, t); bput(b, ")) ", 3);
    if (t == T_BYTES) bput(b, "#x00", 4); else smt_dflt(b, telem[t]); bput(b, "))", 2);
}
static void smt_sort(Buf *b, int t) {
    if (tkind[t] == 4) { db_smt_sort(b); return; }
    if (tkind[t] == 0) { bput(b, "(_ BitVec 64)", 13); return; }
    if (!sort_declared[t] && tkind[t] == 3 && defs[telem[t]]->nv) { /* a sum: one constructor per variant */
        Def *r = defs[telem[t]]; Buf d = { 0 }; bprintf(&d, "(declare-datatypes ((T%d 0)) ((", t);
        for (int v = 0; v < r->nv; v++) { bprintf(&d, " (mkT%d_%d", t, v); for (int i = 0; i < r->vnf[v]; i++) { bprintf(&d, " (fT%d_%d_%d ", t, v, i); smt_sort(&d, r->vfty[v][i]); bput(&d, ")", 1); } bput(&d, ")", 1); }
        bput(&d, ")))\n", 5); bput(&d, "", 1); sort_declared[t] = 1; fputs(d.p, z3in); free(d.p); }
    if (!sort_declared[t] && tkind[t] == 3) { /* a record: a datatype with one constructor; records are acyclic */
        Def *r = defs[telem[t]]; Buf d = { 0 }; bprintf(&d, "(declare-datatypes ((T%d 0)) (((mkT%d", t, t);
        for (int i = 0; i < r->nf; i++) { bprintf(&d, " (fT%d_%d ", t, i); smt_sort(&d, r->fty[i]); bput(&d, ")", 1); }
        bput(&d, "))))\n", 6); bput(&d, "", 1); sort_declared[t] = 1; fputs(d.p, z3in); free(d.p); }
    if (!sort_declared[t]) { sort_declared[t] = 1; Buf d = { 0 };
        bprintf(&d, "(declare-datatypes ((T%d 0)) (((mkT%d (lenT%d (_ BitVec 64)) (datT%d (Array (_ BitVec 64) ", t, t, t, t);
        elem_sort(&d, t); bput(&d, "))))))\n", 7); bput(&d, "", 1); fputs(d.p, z3in); free(d.p); }
    bprintf(b, "T%d", t);
}
/* the symbol too: records are hashed by structure, so (. R status r) over two records of the same shape has one
 * Merkle hash but two SMT sorts (types are numbered per record), and one name for both would clash */
static int smt_search, smt_loops_seen; /* the search encoding of loops (smt_loop_abs): a last attempt, under names of its own */
static void fname(Buf *b, Def *d) { bprintf(b, "d%016llx%016llx_%d_%d%s%s", (unsigned long long)d->mk.a, (unsigned long long)d->mk.b, d->sym, smt_epoch, smt_inline_ok && d->kind == D_PROVE ? "_i" : "", smt_search ? "_s" : ""); }
static int smt_known(H k);
static int smt_declared(const char *name) { return smt_known(hbytes(name, strlen(name))); } /* 1 if the solver already has it; else marks it */
/* An uninterpreted function: a free array over a tuple of its argument sorts.  Every function in the language is
 * pure, so one value per argument tuple is exactly what it is: equal arguments give equal results (the solver's
 * Ackermann constraints), and nothing else is assumed.  Sorts are SMT-LIB text. */
static void smt_uf_need(const char *N, int na, char **ss, const char *rs) {
    if (smt_declared(N)) return; Buf d = { 0 };
    if (!na) bprintf(&d, "(declare-const %s %s)\n", N, rs);
    else { bprintf(&d, "(declare-datatypes ((U%s 0)) (((mkU%s", N, N); for (int i = 0; i < na; i++) bprintf(&d, " (U%s_%d %s)", N, i, ss[i]);
        bprintf(&d, "))))\n(declare-const %s (Array U%s %s))\n", N, N, rs); }
    bput(&d, "", 1); fputs(d.p, z3in); free(d.p);
}
static void smt_uf_open(Buf *b, const char *N, int na) { if (na) bprintf(b, "(select %s (mkU%s", N, N); else bprintf(b, "%s", N); }
static void smt_uf_close(Buf *b, int na) { if (na) bput(b, "))", 2); }
static char *smt_ty(int t) { Buf b = { 0 }; smt_sort(&b, t); bput(&b, "", 1); return b.p; } /* the sort as text (declares it first) */
/* a function seen only through its summaries (or not at all, if it has none proved): its uninterpreted function */
static void ufname(char *N, int cap, Def *c) { merkle(c); snprintf(N, cap, "u%016llx%016llx_%d", (unsigned long long)c->mk.a, (unsigned long long)c->mk.b, c->sym); }
static void smt_uf_fn(Def *c, char *N, int cap) {
    ufname(N, cap, c); char *ss[6]; for (int i = 0; i < c->np; i++) ss[i] = smt_ty(c->pty[i]); char *rs = smt_ty(c->rty);
    smt_uf_need(N, c->np, ss, rs); for (int i = 0; i < c->np; i++) free(ss[i]); free(rs);
}
static void smt_axiom(Def *s); static int sum_trivial(Def *s);
/* An uninterpreted value of a block type is made canonical as a parameter is (length in [0, 2^32], or exactly fixed
 * when it is known; data zero outside it): every real value is, so nothing true is lost, and lengths cannot wrap. */
/* open returns the wrapper's number + 1 (0: no wrapper) for close: the value between them may define callees, which take numbers too */
static int smt_canon_open(Buf *b, int t) { if (t != T_BYTES && !(tkind[t] == 2 && tkind[telem[t]] == 0)) return 0; int k = smt_tmp++; bprintf(b, "(let ((cv%d ", k); return k + 1; }
static void smt_canon_close(Buf *b, int t, const char *fixlen, int k1) {
    int k = k1 - 1; Buf n = { 0 };
    if (fixlen) bprintf(&n, "%s", fixlen); else bprintf(&n, "(ite (bvule (lenT%d cv%d) #x%016llx) (lenT%d cv%d) %s)", t, k, 1ULL << 32, t, k, ZERO);
    bprintf(b, ")) (let ((cn%d %.*s)) (mkT%d cn%d (lambda ((cj%d (_ BitVec 64))) (ite (bvult cj%d cn%d) (select (datT%d cv%d) cj%d) %s)))))",
            k, (int)n.n, n.p, t, k, k, k, k, t, k, k, t == T_BYTES ? "#x00" : ZERO); free(n.p);
}
static int smt(Buf *b, Node *e);
static const char *z3_check(const char *query);
/* Invariant inference for an abstracted int loop (Houdini over a few interval templates).  Each
 * template bounds the accumulator A at counter I, with E = I - lo the iterations done:
 *   0: A >= init   1: A <= init   2: A >= 0   3: A <= init + E   4: A >= init - E   5: A <= 1
 *   6: A <= init + 255 E
 * each only while E <= 2^55, so no bound can wrap (a length is at most 2^32).
 * A template survives if it holds at I = lo, A = init, and every step from a state satisfying all
 * survivors preserves it, with every variable the loop reads left free (so it holds for whatever
 * values they really have).  The survivors bound the remainder at the exit, which turns claims such
 * as "a count never exceeds the length" into proofs for every length. */
#define NTPL 8
/* template 7, for a while loop that stops on what it found:  A = init  or  body(I := A, A := init) = A  (the value is
 * one the body produces from the initial accumulator at index A: "r is -1 or a[r] = x" for an index-of) */
static const char *tpl_body; static int tpl_bn, tpl_iv, tpl_acc;
static void tpl(Buf *b, int k, const char *I, const char *A, const char *ini, const char *lo) {
    char E[512]; snprintf(E, sizeof E, "(bvsub %s %s)", I, lo);
    bprintf(b, "(or (bvsgt %s #x0080000000000000) ", E); /* every template is vacuous past 2^55 steps, where the bounds could wrap */
    switch (k) {
    case 0: bprintf(b, "(bvsge %s %s)", A, ini); break;
    case 1: bprintf(b, "(bvsle %s %s)", A, ini); break;
    case 2: bprintf(b, "(bvsge %s %s)", A, ZERO); break;
    case 3: bprintf(b, "(bvsle %s (bvadd %s %s))", A, ini, E); break;
    case 4: bprintf(b, "(bvsge %s (bvsub %s %s))", A, ini, E); break;
    case 5: bprintf(b, "(bvsle %s %s)", A, ONE); break;
    case 6: bprintf(b, "(bvsle %s (bvadd %s (bvmul #x00000000000000ff %s)))", A, ini, E); break;
    case 7: bprintf(b, "(or (= %s %s) (= (let ((l%d %s) (l%d %s)) %.*s) %s))", A, ini, tpl_iv, A, tpl_acc, ini, tpl_bn, tpl_body, A); break;
    }
    bput(b, ")", 1);
}
static void tpl_all(Buf *b, int inv, const char *I, const char *A, const char *ini, const char *lo) {
    bput(b, "(and true", 9); for (int k = 0; k < NTPL; k++) if (inv >> k & 1) { bput(b, " ", 1); tpl(b, k, I, A, ini, lo); } bput(b, ")", 1);
}
static void free_locals(Node *e, u8 *seen) { if (!e) return; if (e->k == K_LOC) seen[e->a] = 1; for (int i = 0; i < e->n; i++) free_locals(e->kid[i], seen); }
/* The context assumption of an inference query: each free local of the loop that a closed binding of the loop's frame
 * fixes equals that binding, replayed from the root definition's parameters (cr0...) through every binding in scope. */
/* a claim's parameters are canonical (smt_canon): every block length in [0, 2^32], so lengths add without wrapping */
static void ctx_canon(Buf *q, int t, const char *v, int depth) {
    if (depth > 4) return;
    if (t == T_BYTES || tkind[t] == 2) { bprintf(q, "(assert (and (bvsge (lenT%d %s) %s) (bvsle (lenT%d %s) #x0000000100000000)))\n", t, v, ZERO, t, v); return; }
    if (tkind[t] == 3 && !defs[telem[t]]->nv) { Def *r = defs[telem[t]];
        for (int f = 0; f < r->nf; f++) if (r->fty[f] == T_BYTES || tkind[r->fty[f]] >= 2) { char sub[256]; snprintf(sub, sizeof sub, "(fT%d_%d %s)", t, f, v); ctx_canon(q, r->fty[f], sub, depth + 1); } }
}
static int ctx_assume(Buf *q, const u8 *seen, int nloc, int iv, int acc) {
    if (!ctx_root) return 0; u8 *in = xcalloc(nloc + 1, 1); int any = 0;
    int guards = 0; for (int i = ctx_base; i < nctx; i++) { if (!ctx[i].nb) guards = 1; if (ctx[i].frame == ctx_frame) for (int j = 0; j < ctx[i].nb; j++) if (ctx[i].b[j] < nloc) in[ctx[i].b[j]] = 1; }
    if (ctx_frame == ctx_rootframe) for (int i = 0; i < ctx_root->np && i < nloc; i++) in[i] = 1; /* the root's parameters are cr0... */
    for (int i = 0; i < nloc; i++) if (seen[i] && in[i] && i != iv && i != acc) any = 1;
    if (ctx_frame == ctx_rootframe && !guards && nctx == ctx_base) any = 0; /* nothing beyond the parameters themselves */
    if (!any) { free(in); return 0; }
    for (int i = 0; i < ctx_root->np; i++) { bprintf(q, "(declare-const cr%d ", i); smt_sort(q, ctx_root->pty[i]); bput(q, ")\n", 2);
        char t[16]; snprintf(t, sizeof t, "cr%d", i); ctx_canon(q, ctx_root->pty[i], t, 0); }
    bput(q, "(assert (let ((ctxv0 true)", 26); for (int i = 0; i < nloc; i++) if (seen[i] && in[i] && i != iv && i != acc) bprintf(q, " (ctxv%d l%d)", i + 1, i);
    bput(q, ") ", 2); int open = 1;
    if (ctx_root->np) { bput(q, "(let (", 6); for (int i = 0; i < ctx_root->np; i++) bprintf(q, "(l%d cr%d)", i, i); bput(q, ") ", 2); open++; }
    for (int i = ctx_base; i < nctx; i++) { bput(q, ctx[i].t, strlen(ctx[i].t)); open++; }
    bput(q, "(and true", 9); for (int i = 0; i < nloc; i++) if (seen[i] && in[i] && i != iv && i != acc) bprintf(q, " (= ctxv%d l%d)", i + 1, i);
    bput(q, ")", 1); for (int i = 0; i < open; i++) bput(q, ")", 1); bput(q, ")\n", 2); free(in); return 1;
}
/* the context-free invariants of each loop (as its define-fun has them): an inlined callee is kept only if some loop in it
 * gains an invariant from the context.  Otherwise the call stays a define-fun application, so every occurrence of the
 * loop in the query is clamped by the same invariants and relational claims see one function. */
typedef struct { Node *e; int m; } CfM; static CfM cfm[4096]; static int smt_gain;
static int *cfm_at(Node *e) { u64 h = (u64)(uintptr_t)e * 0x9E3779B97F4A7C15ULL; for (int i = 0; i < 4096; i++) { CfM *c = &cfm[(h >> 52) + i & 4095]; if (!c->e) { c->e = e; c->m = -1; } if (c->e == e) return &c->m; } return NULL; }
/* template 7 is tried only on a while loop whose body can yield the counter itself (an index-of: (if c i -1)) */
static int finds_index(Node *b, int iv) { if (!b) return 0; if (b->k == K_LOC) return b->a == iv; if (b->k == K_IF) return finds_index(b->kid[1], iv) || finds_index(b->kid[2], iv); if (b->k == K_LET) return finds_index(b->kid[1], iv); return 0; }
static int smt_invariants(Node *e) { /* bit k set: template k is an inductive invariant */
    int acc = (int)e->v, iv = e->a; Def *d = smt_cur; if (d->lty[acc] != T_INT) return 0;
    int nab0 = smt_nabs, abs0 = smt_abs_cur; Buf lo = { 0 }, hi = { 0 }, ini = { 0 }, cond = { 0 }, body = { 0 };
    int ok = smt(&lo, e->kid[0]) && smt(&hi, e->kid[1]) && smt(&ini, e->kid[2]);
    u64 x0 = smt_xc; smt_open++; ok = ok && (!e->kid[3] || smt(&cond, e->kid[3])) && smt(&body, e->kid[4]); smt_open--;
    /* a body (if C A B) whose test does not read the accumulator (an index-of: the test compares element data) is
     * checked with C as a free boolean: a template that holds for either branch whatever C is holds for the real C,
     * and the solver never decides C (deep byte comparisons over free arrays cost it seconds a query) */
    Node *bd = e->kid[4]; int freec = 0;
    if (ok && bd->k == K_IF) { u8 *fc = xcalloc(d->nloc + 1, 1); free_locals(bd->kid[0], fc); int ra = fc[acc]; free(fc);
        Buf t = { 0 }; smt_open++; int ok2 = !ra && (bput(&t, "(ite cqf ", 9), smt(&t, bd->kid[1])) && (bput(&t, " ", 1), smt(&t, bd->kid[2])); smt_open--;
        if (ok2) { bput(&t, ")", 1); free(body.p); body = t; freec = 1; } else free(t.p); }
    smt_abs_cur = abs0; u64 cost = smt_xc - x0 + body.n + cond.n; smt_xc = x0;
    /* each template costs solver queries over the body: past PURE_SMT_INFER_COST (expanded bytes) inference is skipped,
     * as exact iterations are past PURE_SMT_UNROLL_COST (JSON field lookups would cost seconds per loop) */
    static long imax = -1; if (imax < 0) { const char *v = getenv("PURE_SMT_INFER_COST"); imax = v ? atol(v) : 20000; }
    if (!ok || smt_nabs != nab0 || (long)cost > imax) { free(lo.p); free(hi.p); free(ini.p); free(cond.p); free(body.p); return 0; } /* nested abstraction: no inference */
    u8 *seen = xcalloc(d->nloc + 1, 1); seen[acc] = seen[iv] = 1; for (int i = 0; i < 5; i++) free_locals(e->kid[i], seen);
    Buf pre = { 0 }; bput(&pre, "(push)\n", 7); if (freec) bput(&pre, "(declare-const cqf Bool)\n", 25);
    for (int i = 0; i < d->nloc; i++) if (seen[i]) { bprintf(&pre, "(declare-const l%d ", i); smt_sort(&pre, d->lty[i]); bput(&pre, ")\n", 2); }
    /* hi is evaluated once, before the loop, from locals the loop cannot change: the step may assume I < hi for it */
    bprintf(&pre, "(define-fun hiq () (_ BitVec 64) %.*s)\n(define-fun loq () (_ BitVec 64) %.*s)\n(define-fun iniq () (_ BitVec 64) %.*s)\n", (int)hi.n, hi.p, (int)lo.n, lo.p, (int)ini.n, ini.p);
    int withctx = ctx_assume(&pre, seen, d->nloc, iv, acc);
    /* a template the solver cannot settle is dropped like a refuted one, so inference queries get 2 s of the own solver
     * and no Z3: one step of template 6 (255 E can wrap past 2^55 steps) ran 10 s, then 20 s in Z3, for nothing
     * (fold-count-at-most-all: 31 s to 1 s) */
    if (smt_own) bput(&pre, "(set-option :pure-fallback false)\n(set-option :timeout 2000)\n", 61);
    bput(&pre, "", 1); fputs(pre.p, z3in); free(pre.p); free(seen);
    tpl_body = body.p; tpl_bn = (int)body.n; tpl_iv = iv; tpl_acc = acc;
    /* in context, the loop's context-free invariants still hold (more assumptions only weaken each obligation), so only
     * the other templates are checked */
    int *cm = cfm_at(e), known = smt_inl && cm && *cm > 0 ? *cm : 0, live = known;
    for (int k = 0; k < NTPL; k++) { if ((k == 7 && (!e->kid[3] || !finds_index(e->kid[4], iv))) || known >> k & 1) continue;
        Buf q = { 0 }; bput(&q, "(push)\n(assert (not ", 20); tpl(&q, k, "loq", "iniq", "iniq", "loq"); bput(&q, "))\n(check-sat)\n", 15);
        if (!strcmp(z3_check(q.p), "unsat")) live |= 1 << k; free(q.p); fputs("(pop)\n", z3in); }
    char I[32], A[32], I1[64]; snprintf(I, sizeof I, "l%d", iv); snprintf(A, sizeof A, "l%d", acc); snprintf(I1, sizeof I1, "(bvadd l%d %s)", iv, ONE);
    for (int changed = 1; changed && (live & ~known);) { changed = 0;
        Buf h = { 0 }; bprintf(&h, "(push)\n(assert (and (bvsle loq %s) (bvslt %s hiq)", I, I);
        if (e->kid[3]) bprintf(&h, " (not (= %.*s %s))", (int)cond.n, cond.p, ZERO);
        for (int k = 0; k < NTPL; k++) if (live >> k & 1) { bput(&h, " ", 1); tpl(&h, k, I, A, "iniq", "loq"); }
        bprintf(&h, "))\n(define-fun accq () (_ BitVec 64) %.*s)\n", (int)body.n, body.p); bput(&h, "", 1); fputs(h.p, z3in); free(h.p);
        for (int k = 0; k < NTPL; k++) if ((live & ~known) >> k & 1) {
            if (k == 7) { /* split on whether the step produced the index itself: then body(I, init) = I is checked without the step's mux inside the body */
                Buf q = { 0 }; bprintf(&q, "(push)\n(assert (= accq %s))\n(assert (not ", I); tpl(&q, k, I1, I, "iniq", "loq"); bput(&q, "))\n(check-sat)\n", 15);
                int ok7 = !strcmp(z3_check(q.p), "unsat"); fputs("(pop)\n", z3in); q.n = 0;
                if (ok7) { bprintf(&q, "(push)\n(assert (not (= accq %s)))\n(assert (not (= accq iniq)))\n(check-sat)\n", I); ok7 = !strcmp(z3_check(q.p), "unsat"); fputs("(pop)\n", z3in); q.n = 0;
                    if (!ok7) { bprintf(&q, "(push)\n(assert (not (= accq %s)))\n(assert (not ", I); tpl(&q, k, I1, "accq", "iniq", "loq"); bput(&q, "))\n(check-sat)\n", 15); ok7 = !strcmp(z3_check(q.p), "unsat"); fputs("(pop)\n", z3in); } }
                free(q.p); if (!ok7) { live &= ~(1 << k); changed = 1; } continue; }
            Buf q = { 0 }; bput(&q, "(push)\n(assert (not ", 20); tpl(&q, k, I1, "accq", "iniq", "loq"); bput(&q, "))\n(check-sat)\n", 15);
            if (strcmp(z3_check(q.p), "unsat")) { live &= ~(1 << k); changed = 1; } free(q.p); fputs("(pop)\n", z3in); }
        fputs("(pop)\n", z3in);
    }
    fputs("(pop)\n", z3in); if (smt_own) fputs(smt_nofb ? "(set-option :timeout 10000)\n" : "(set-option :timeout 10000)\n(set-option :pure-fallback true)\n", z3in); fflush(z3in);
    if (cm) { if (!smt_inl) *cm = live; else if (*cm < 0 || live & ~*cm) smt_gain = 1; }
    if (getenv("PURE_SMT_DEBUG")) fprintf(stderr, "invariants of a loop in %s%s: mask %x\n", sym_name[d->sym], withctx ? " (in context)" : "", live);
    free(lo.p); free(hi.p); free(ini.p); free(cond.p); free(body.p); tpl_body = NULL; return live;
}
/* A loop without small constant bounds: the first smt_unroll_sym iterations exactly, then, if the loop is
 * still running, the result of the remaining iterations as an uninterpreted function of everything they can
 * read: the counter and accumulator at that point, the bound, and the free locals of the condition and body.
 * The real remainder is one such function, so "unsat" (proved) holds for every input at any length; and since
 * equal inputs give equal remainders, two runs of the same loop on the same data agree (relational claims), and
 * a loop inside an arr/bytes element body is a function of the element index like any other local.  The value
 * is clamped to the loop's inferred invariants at the exit (for a while loop the exit counter is a second such
 * function, kept between the cut-off point and hi).  "sat" may rest on a remainder no execution produces;
 * prove() settles it by running the machine code. */
static void bound_locals(Node *e, u8 *b) { if (!e) return; if (e->k == K_LET || e->k == K_FOR || e->k == K_ARR || e->k == K_BYTES) b[e->a] = 1; if (e->k == K_FOR) b[e->v] = 1; for (int i = 0; i < e->n; i++) bound_locals(e->kid[i], b); }
static int acc_reads(Node *e, int acc, int in) { if (!e) return 0; int n = in && e->k == K_LOC && e->a == acc, w = in || e->k == K_ARR || e->k == K_BYTES;
    for (int i = 0; i < e->n; i++) n += acc_reads(e->kid[i], acc, w); return n; }
/* a loop in e whose initial accumulator reads acc: an in-place writer (the outer accumulator's block filled by an inner loop) */
static int acc_nested(Node *e, int acc) { if (!e) return 0; if (e->k == K_FOR && acc_reads(e->kid[2], acc, 1)) return 1;
    for (int i = 0; i < e->n; i++) if (acc_nested(e->kid[i], acc)) return 1; return 0; }
static int smt_loop_abs(Buf *b, Node *e) {
    int acc = (int)e->v, iv = e->a, lp = smt_loop++, opened = 0, at = smt_cur->lty[acc]; Def *d = smt_cur;
    /* a search: a while loop whose body never reads the accumulator and whose condition reads nothing else.  Its result
     * is the body at the first index where the condition fails on the body's value (or at hi - 1 if there is none),
     * so the remainder is exact given that index.  The index is one global function of (cut, hi, the stop predicate as
     * an array), the same for every search in the query: two searches whose stop predicates agree everywhere stop at
     * the same index (compare a b against compare b a, compare against eq), which no per-loop remainder can say. */
    Buf sb = { 0 }, sc = { 0 }; int srch = 0;
    if (e->kid[3] && smt_search) { u8 *fb = xcalloc(d->nloc + 1, 1), *fc = xcalloc(d->nloc + 1, 1); free_locals(e->kid[4], fb); free_locals(e->kid[3], fc);
        int ok = !fb[acc]; for (int i = 0; i < d->nloc; i++) if (fc[i] && i != acc) ok = 0; free(fb); free(fc);
        if (ok) { int nab0 = smt_nabs, abs0 = smt_abs_cur; u64 x0 = smt_xc; smt_open++; smt_lambda++; ok = smt(&sb, e->kid[4]) && smt(&sc, e->kid[3]); smt_lambda--; smt_open--;
            if (smt_nabs != nab0) ok = 0; smt_abs_cur = abs0; smt_xc = x0; }
        srch = ok; smt_loops_seen |= ok; if (!ok) { free(sb.p); free(sc.p); sb = (Buf){ 0 }; sc = (Buf){ 0 }; } }
    int inv = srch ? 0 : smt_invariants(e); smt_nabs++; smt_abs_cur = 1;
    /* the remainder's inputs: free locals of cond and body (referenced, not bound inside them), but not the counter or accumulator */
    u8 *ref = xcalloc(d->nloc + 1, 1), *bnd = xcalloc(d->nloc + 1, 1); free_locals(e->kid[4], ref); if (e->kid[3]) free_locals(e->kid[3], ref);
    bound_locals(e->kid[4], bnd); if (e->kid[3]) bound_locals(e->kid[3], bnd); ref[acc] = ref[iv] = 0;
    int fr[256], nfr = 0; for (int i = 0; i < d->nloc; i++) if (ref[i] && !bnd[i] && nfr < 250) fr[nfr++] = i; free(ref); free(bnd);
    char N[96], X[96]; H h = d->mk; h.a ^= (u64)(uintptr_t)e * 0x9E3779B97F4A7C15ULL; h.b ^= (u64)(d->sym + 1) * 0xC2B2AE3D27D4EB4FULL;
    snprintf(N, sizeof N, "w%016llx%016llx", (unsigned long long)h.a, (unsigned long long)h.b); snprintf(X, sizeof X, "x%016llx%016llx", (unsigned long long)h.a, (unsigned long long)h.b);
    { char *ss[256]; int na = 0; ss[na++] = smt_ty(T_INT); ss[na++] = smt_ty(at); ss[na++] = smt_ty(T_INT); for (int i = 0; i < nfr; i++) ss[na++] = smt_ty(d->lty[fr[i]]);
      char *rs = smt_ty(at); smt_uf_need(N, na, ss, rs); free(rs); if (inv && e->kid[3]) smt_uf_need(X, na, ss, ss[0]); for (int i = 0; i < na; i++) free(ss[i]); }
    Buf args = { 0 }; bprintf(&args, " l%d l%d hi%d", iv, acc, lp); for (int i = 0; i < nfr; i++) bprintf(&args, " l%d", fr[i]);
    char ov[128], xv[128]; snprintf(ov, sizeof ov, "rm%d", lp); snprintf(xv, sizeof xv, "rx%d", lp);
    bprintf(b, "(let ((lo%d ", lp); if (!smt(b, e->kid[0])) return 0; bprintf(b, ") (hi%d ", lp); if (!smt(b, e->kid[1])) return 0;
    bprintf(b, ")) (let ((ini%d ", lp); if (!smt(b, e->kid[2])) return 0; bprintf(b, ")) (let ((l%d ini%d) (act%d true)) ", acc, lp, lp); opened += 3;
    /* Exact iterations multiply the body: a body that calls functions with loops of their own (JSON field lookup
     * calls key comparison calls unescaping) grows as a product over the nesting.  Such a loop is left entirely to
     * the remainder function; cheap bodies (byte scans, comparisons with literals) keep their exact iterations. */
    int nun = smt_unroll_sym; { u64 sx = smt_xc; int st = smt_tmp, sl = smt_loop; smt_xc = 0; Buf t = { 0 }; smt_open++; int ok = smt(&t, e->kid[4]) && (!e->kid[3] || smt(&t, e->kid[3])); smt_open--;
      static long cmax = -1; if (cmax < 0) { const char *v = getenv("PURE_SMT_UNROLL_COST"); cmax = v ? atol(v) : 100000; }
      /* an element body reading a block accumulator twice (prefix sums by doubling) doubles the solver's reads per
       * exact iteration once lambdas are beta-reduced: 2^8 per read, whatever the text size */
      /* and a body whose inner loop starts from the accumulator nests that loop's exact iterations inside each of these:
       * 8 x 8 stores per read path, each an ite over the last (json.quote's in-place escaping, PR 247: app-no-5xx went
       * from 17 s to hours).  Its remainder alone keeps it a function of its inputs, which is all callers' claims used. */
      long cost = (long)(t.n + smt_xc); if ((ok && cost > cmax) || acc_reads(e->kid[4], acc, 0) > 1 || acc_nested(e->kid[4], acc)) nun = 0; free(t.p); smt_xc = sx; smt_tmp = st; smt_loop = sl;
      if (getenv("PURE_SMT_DEBUG") && !nun) fprintf(stderr, "a loop in %s: body expands to %ld bytes, not unrolled\n", sym_name[d->sym], cost); }
    for (int k = 0; k < nun; k++) {
        bprintf(b, "(let ((l%d (bvadd lo%d #x%016llx))) (let ((go%d (and act%d (bvslt l%d hi%d)", iv, lp, (unsigned long long)k, lp, lp, iv, lp);
        if (e->kid[3]) { bput(b, " (not (= ", 9); smt_open++; int ok = smt(b, e->kid[3]); smt_open--; if (!ok) return 0; bprintf(b, " %s))", ZERO); }
        bprintf(b, "))) (let ((l%d (ite go%d ", acc, lp); smt_open++; int ok = smt(b, e->kid[4]); smt_open--; if (!ok) return 0; bprintf(b, " l%d)) (act%d go%d)) ", acc, lp, lp); opened += 3;
    }
    bprintf(b, "(let ((l%d (bvadd lo%d #x%016llx))) (let ((%s ", iv, lp, (unsigned long long)nun, ov);
    int cv = smt_canon_open(b, at); smt_uf_open(b, N, 1); bput(b, args.p, args.n); smt_uf_close(b, 1); if (cv) smt_canon_close(b, at, NULL, cv); bput(b, ")", 1);
    if (inv && e->kid[3]) { bprintf(b, " (%s ", xv); smt_uf_open(b, X, 1); bput(b, args.p, args.n); smt_uf_close(b, 1); bput(b, ")", 1); }
    bprintf(b, ") (ite (and act%d (bvslt l%d hi%d)) ", lp, iv, lp); opened += 1; free(args.p);
    if (srch) {
        { char *ss[3] = { "(_ BitVec 64)", "(_ BitVec 64)", "(Array (_ BitVec 64) (_ BitVec 1))" }; smt_uf_need("qfirst", 3, ss, "(_ BitVec 64)"); }
        bprintf(b, "(let ((sp%d (lambda ((sj%d (_ BitVec 64))) (let ((l%d sj%d)) (let ((l%d %.*s)) (ite (= %.*s %s) #b1 #b0)))))) ", lp, lp, iv, lp, acc, (int)sb.n, sb.p, (int)sc.n, sc.p, ZERO);
        bprintf(b, "(let ((sk%d ", lp); smt_uf_open(b, "qfirst", 3); bprintf(b, " l%d hi%d sp%d", iv, lp, lp); smt_uf_close(b, 3); bput(b, ")) ", 3);
        bprintf(b, "(let ((kc%d (ite (and (bvsle l%d sk%d) (bvsle sk%d hi%d) (or (= sk%d hi%d) (= (select sp%d sk%d) #b1))) sk%d hi%d))) ", lp, iv, lp, lp, lp, lp, lp, lp, lp, lp, lp);
        bprintf(b, "(ite (= %.*s %s) l%d (let ((l%d (ite (bvslt kc%d hi%d) kc%d (bvsub hi%d %s)))) %.*s)))))", (int)sc.n, sc.p, ZERO, acc, iv, lp, lp, lp, lp, ONE, (int)sb.n, sb.p);
        free(sb.p); free(sc.p);
    } else if (!inv) bprintf(b, "%s", ov);
    else {
        char I[64], ini[32], lo[32]; snprintf(ini, sizeof ini, "ini%d", lp); snprintf(lo, sizeof lo, "lo%d", lp);
        if (e->kid[3]) { snprintf(I, sizeof I, "ex%d", lp);
            bprintf(b, "(let ((ex%d (ite (bvslt %s l%d) l%d (ite (bvsgt %s hi%d) hi%d %s)))) ", lp, xv, iv, iv, xv, lp, lp, xv); }
        else snprintf(I, sizeof I, "hi%d", lp);
        Buf bt = { 0 }; if (inv >> 7 & 1) { smt_open++; int okb = smt(&bt, e->kid[4]); smt_open--; if (!okb) inv &= ~(1 << 7); }
        tpl_body = bt.p; tpl_bn = (int)bt.n; tpl_iv = iv; tpl_acc = acc;
        /* the value: the remainder if it satisfies every invariant at I, else init if that does, else the tightest bound it
         * violates (the invariants hold at the real exit, so the real remainder is never replaced) */
        Buf c = { 0 }; tpl_all(&c, inv, I, ov, ini, lo); bprintf(b, "(ite %.*s %s ", (int)c.n, c.p, ov); c.n = 0;
        tpl_all(&c, inv, I, ini, ini, lo); bprintf(b, "(ite %.*s %s ", (int)c.n, c.p, ini); free(c.p); tpl_body = NULL; free(bt.p);
        /* fallback: a lower bound if one survived (they are all satisfiable together at a reachable exit), else an upper */
        int lower[] = { 0, 2, 4 }, upper[] = { 1, 3, 5, 6 }, done = 0; char E[96]; snprintf(E, sizeof E, "(bvsub %s %s)", I, lo);
        Buf lb = { 0 }; int nl = 0;
        for (int j = 0; j < 3; j++) if (inv >> lower[j] & 1) { const char *v = lower[j] == 0 ? ini : lower[j] == 2 ? ZERO : NULL; Buf t = { 0 };
            if (v) bprintf(&t, "%s", v); else bprintf(&t, "(bvsub %s %s)", ini, E);
            if (!nl++) bprintf(&lb, "%.*s", (int)t.n, t.p); else { Buf m = { 0 }; bprintf(&m, "(let ((mx %.*s) (my %.*s)) (ite (bvsgt mx my) mx my))", (int)lb.n, lb.p, (int)t.n, t.p); free(lb.p); lb = m; } free(t.p); }
        if (nl) { bprintf(b, "%.*s", (int)lb.n, lb.p); done = 1; } free(lb.p);
        if (!done) { int k = -1; for (int j = 0; j < 4; j++) if (inv >> upper[j] & 1) { k = upper[j]; break; }
            if (k == 1 || k < 0) bprintf(b, "%s", ini); else if (k == 3) bprintf(b, "(bvadd %s %s)", ini, E); else if (k == 5) bprintf(b, "%s", ONE); else bprintf(b, "(bvadd %s (bvmul #x00000000000000ff %s))", ini, E); }
        bput(b, "))", 2); if (e->kid[3]) bput(b, ")", 1);
    }
    bprintf(b, " l%d))", acc);
    for (int i = 0; i < opened; i++) bput(b, ")", 1); return 1;
}
static int smt_ufcall(Buf *b, Def *c, Node *e) {
    char N[96]; smt_uf_fn(c, N, sizeof N); smt_abs_cur = 1;
    for (int i = 0; i < nsums_of[c->sym]; i++) { Def *s = defs[sums_of[c->sym][i]]; if (s && s->sum_state == 2) smt_axiom(s); }
    int cv = smt_canon_open(b, c->rty);
    smt_uf_open(b, N, e->n); for (int i = 0; i < e->n; i++) { bput(b, " ", 1); if (!smt(b, e->kid[i])) return 0; } smt_uf_close(b, e->n);
    const char *fl = 0, *nm = sym_name[c->sym]; /* natives whose results have a fixed length */
    if (c->native) fl = !strcmp(nm, "blake3") || !strcmp(nm, "mac") || !strcmp(nm, "hmac-sha256") || !strcmp(nm, "sha256") || !strcmp(nm, "sha256-end") ? "#x0000000000000020" : !strcmp(nm, "md5") || !strcmp(nm, "hmac-md5") ? "#x0000000000000010" : !strcmp(nm, "sha1") || !strcmp(nm, "hmac-sha1") || !strcmp(nm, "mac-sha1") ? "#x0000000000000014" : !strcmp(nm, "sign") ? "#x0000000000000040" : !strcmp(nm, "public-key") ? "#x0000000000000041" : 0;
    if (cv) smt_canon_close(b, c->rty, fl, cv); return 1;
}
static int smt(Buf *b, Node *e) {
    switch (e->k) {
    case K_INT: bprintf(b, "#x%016llx", (unsigned long long)e->v); return 1;
    case K_STR: if (e->v > 4096) { /* a large literal (a data table: lib/tzdata.pure) is an opaque constant of its exact length,
         * named by its content so every occurrence agrees: spelling out 200 KB as nested stores took minutes per claim */
            H h = hbytes((const char *)e->str, e->v); char N[64]; snprintf(N, sizeof N, "lit%016llx%016llx", (unsigned long long)h.a, (unsigned long long)h.b);
            Buf t = { 0 }; smt_sort(&t, T_BYTES); free(t.p); smt_uf_need(N, 0, NULL, "(Array (_ BitVec 64) (_ BitVec 8))"); smt_abs_cur = 1;
            char L[24]; snprintf(L, sizeof L, "#x%016llx", (unsigned long long)e->v); int cv = smt_canon_open(b, T_BYTES);
            bprintf(b, "(mkT%d %s %s)", T_BYTES, L, N); if (cv) smt_canon_close(b, T_BYTES, L, cv); return 1; }
        { Buf s0 = { 0 }; bprintf(&s0, "((as const (Array (_ BitVec 64) (_ BitVec 8))) #x00)");
        for (i64 i = 0; i < e->v; i++) { Buf s1 = { 0 }; bprintf(&s1, "(store %.*s #x%016llx #x%02x)", (int)s0.n, s0.p, (unsigned long long)i, e->str[i]); free(s0.p); s0 = s1; }
        Buf t = { 0 }; smt_sort(&t, T_BYTES); free(t.p);
        bprintf(b, "(mkT%d #x%016llx %.*s)", T_BYTES, (unsigned long long)e->v, (int)s0.n, s0.p); free(s0.p); return 1; }
    case K_NEW: if (e->op == 1) { Buf s0 = { 0 }; smt_sort(&s0, e->ty); free(s0.p); if (e->n == 1) { bprintf(b, "mkT%d_%d", e->ty, (int)e->kid[0]->v); return 1; }
            bprintf(b, "(mkT%d_%d", e->ty, (int)e->kid[0]->v);
            for (int i = 1; i < e->n; i++) { bput(b, " ", 1); if (!smt(b, e->kid[i])) return 0; } bput(b, ")", 1); return 1; }
    { Buf s0 = { 0 }; smt_sort(&s0, e->ty); free(s0.p); bprintf(b, "(mkT%d", e->ty);
        for (int i = 0; i < e->n; i++) { bput(b, " ", 1); if (!smt(b, e->kid[i])) return 0; } bput(b, ")", 1); return 1; }
    case K_FIELD: if (e->op == 1) { int t = e->kid[0]->ty, nv = defs[telem[t]]->nv, x = smt_tmp++; /* the tag as a number */
            bprintf(b, "(let ((s%d ", x); if (!smt(b, e->kid[0])) return 0; bput(b, ")) ", 3);
            for (int v = 0; v < nv - 1; v++) bprintf(b, "(ite ((_ is mkT%d_%d) s%d) #x%016llx ", t, v, x, (unsigned long long)v);
            bprintf(b, "#x%016llx", (unsigned long long)(nv - 1)); for (int v = 0; v < nv; v++) bput(b, ")", 1); return 1; }
        if (e->op == 2) { int t = e->kid[0]->ty, v = -1; Def *r = defs[telem[t]]; for (int j = 0; j < r->nv; j++) if (r->vname[j] == (int)e->v) v = j;
            bprintf(b, "(fT%d_%d_%d ", t, v, e->aux); if (!smt(b, e->kid[0])) return 0; bput(b, ")", 1); return 1; }
        bprintf(b, "(fT%d_%d ", e->kid[0]->ty, e->ix); if (!smt(b, e->kid[0])) return 0; bput(b, ")", 1); return 1;
    case K_LEN: bprintf(b, "(lenT%d ", e->kid[0]->ty); if (!smt(b, e->kid[0])) return 0; bput(b, ")", 1); return 1;
    case K_GET: case K_BGET: { int t = smt_tmp++, at = e->kid[0]->ty;
        bprintf(b, "(let ((g%d ", t); if (!smt(b, e->kid[0])) return 0; bprintf(b, ") (i%d ", t); if (!smt(b, e->kid[1])) return 0;
        bprintf(b, ")) (ite (bvult i%d (lenT%d g%d)) %s(select (datT%d g%d) i%d)%s ", t, at, t, e->k == K_BGET ? "((_ zero_extend 56) " : "", at, t, t, e->k == K_BGET ? ")" : "");
        if (!smt(b, e->kid[2])) return 0; bput(b, "))", 2); return 1; }
    case K_ARR: case K_BYTES: { int t = smt_tmp++, at = e->ty; Buf s0 = { 0 }; smt_sort(&s0, at); free(s0.p);
        bprintf(b, "(let ((n%d ", t); if (!smt(b, e->kid[0])) return 0;
        bprintf(b, ")) (let ((n%d (ite (bvslt n%d %s) %s n%d))) (mkT%d n%d (lambda ((l%d (_ BitVec 64))) (ite (bvult l%d n%d) ", t, t, ZERO, ZERO, t, at, t, e->a, e->a, t);
        smt_lambda++;
        if (e->k == K_BYTES) bput(b, "((_ extract 7 0) ", 17); int okl = smt(b, e->kid[1]); smt_lambda--; if (!okl) return 0; if (e->k == K_BYTES) bput(b, ")", 1);
        bput(b, " ", 1); if (e->k == K_BYTES) bput(b, "#x00", 4); else smt_dflt(b, telem[at]); bput(b, ")))))", 5); return 1; }
    case K_LOC: bprintf(b, "l%d", e->a); return 1;
    case K_CALL: { Def *c = defs[e->a]; if (c->native) return db_smt_call(b, e);
        /* through the body, unless c has summaries (then only its own summaries' claims see the body) or the body is outside the fragment */
        int see = smt_cur && smt_cur->sumof == c->sym + 1 && !smt_in_axiom;
        if (c->fix || (nsums_of[c->sym] && !see) || smt_define(c) < 0) return smt_ufcall(b, c, e);
        if (c->smt_abs) smt_abs_cur = 1; smt_xc += c->smt_x;
        if (!e->n) { fname(b, c); return 1; } /* a constant: SMT-LIB has no (f) application */
        /* inside a claim, a callee that abstracts a loop is inlined where its arguments are fixed for the whole query, so its
         * loops' invariants are inferred for those arguments (an equality check of s with itself, a count over upper s) */
        if (smt_inline_ok && c->smt_abs && ctx_root && ctx_root->kind == D_PROVE && ctx_closed() && smt_inl < 6 && c != smt_cur) {
            size_t at = b->n; bput(b, "(let (", 6); int bl[8];
            for (int i = 0; i < e->n; i++) { bprintf(b, "(l%d ", i); if (!smt(b, e->kid[i])) return 0; bput(b, ")", 1); bl[i] = i; }
            bput(b, ") ", 2); int n0 = nctx, f0 = ctx_frame; Def *sc = smt_cur; ctx_frame = ++ctx_frames; ctx_push(b->p + at, (int)(b->n - at), e->n, bl);
            int g0 = smt_gain, t0 = smt_tmp, l0 = smt_loop, nab = smt_nabs; smt_gain = 0;
            int fg = fx_gen; fx_gen = ++fx_gens; smt_cur = c; smt_inl++; int ok = smt(b, c->body); smt_inl--; smt_cur = sc; fx_gen = fg; ctx_frame = f0; ctx_pop(n0);
            if (ok && smt_gain) { smt_gain = 1; smt_inlined++; bput(b, ")", 1); return 1; }
            b->n = at; smt_gain = g0; smt_tmp = t0; smt_loop = l0; smt_nabs = nab; } /* no gain: the plain application below */
        bput(b, "(", 1); fname(b, c);
        for (int i = 0; i < e->n; i++) { bput(b, " ", 1); if (!smt(b, e->kid[i])) return 0; }
        bput(b, ")", 1); return 1; }
    /* a branch's value matters only when its guard holds, so a loop in it may assume the guard (a context entry) */
    case K_IF: { bput(b, "(ite (= ", 8); size_t c0 = b->n; if (!smt(b, e->kid[0])) return 0; size_t c1 = b->n; bprintf(b, " %s) ", ZERO);
        int cl = ctx_closed(), n0 = nctx; char *g = NULL; if (cl) { Buf t = { 0 }; bprintf(&t, "(and (= %.*s %s) ", (int)(c1 - c0), b->p + c0, ZERO); g = t.p; ctx_push(g, (int)t.n, 0, NULL); }
        int ok = smt(b, e->kid[2]); ctx_pop(n0); if (!ok) { free(g); return 0; } bput(b, " ", 1);
        if (cl) { Buf t = { 0 }; bprintf(&t, "(and (not (= %.*s %s)) ", (int)(c1 - c0), b->p + c0, ZERO); ctx_push(t.p, (int)t.n, 0, NULL); free(t.p); }
        free(g); ok = smt(b, e->kid[1]); ctx_pop(n0); if (!ok) return 0; bput(b, ")", 1); return 1; }
    case K_AND: case K_OR: { bprintf(b, "(ite (%s (= ", e->k == K_AND ? "or" : "and"); size_t c0 = b->n; if (!smt(b, e->kid[0])) return 0; size_t c1 = b->n;
        bprintf(b, " %s) (= ", ZERO); int n0 = nctx;
        if (ctx_closed()) { Buf t = { 0 }; bprintf(&t, e->k == K_AND ? "(and (not (= %.*s %s)) " : "(and (= %.*s %s) ", (int)(c1 - c0), b->p + c0, ZERO); ctx_push(t.p, (int)t.n, 0, NULL); free(t.p); }
        int ok = smt(b, e->kid[1]); ctx_pop(n0); if (!ok) return 0; }
        bprintf(b, " %s)) %s %s)", ZERO, e->k == K_AND ? ZERO : ZERO, e->k == K_AND ? ONE : ONE);
        if (e->k == K_OR) { /* (ite (and a=0 b=0) 0 1) */ }
        return 1;
    case K_LET: { size_t at = b->n; int cl = ctx_closed(), n0 = nctx; bprintf(b, "(let ((l%d ", e->a); if (!smt(b, e->kid[0])) return 0; bput(b, ")) ", 3);
        if (cl) ctx_push(b->p + at, (int)(b->n - at), 1, &e->a);
        Node *ov = 0; int og = 0, fa = e->a >= 0 && e->a < 4096; if (fa) { ov = fx_lv[e->a]; og = fx_lg[e->a]; fx_lv[e->a] = e->kid[0]; fx_lg[e->a] = fx_gen; } /* for the foreign laws (db.c) */
        int ok = smt(b, e->kid[1]); if (fa) { fx_lv[e->a] = ov; fx_lg[e->a] = og; } ctx_pop(n0); if (!ok) return 0; bput(b, ")", 1); return 1; }
    case K_FOR: {
        if (e->kid[0]->k != K_INT || e->kid[1]->k != K_INT || e->kid[1]->v - e->kid[0]->v > smt_unroll) return smt_loop_abs(b, e);
        i64 lo = e->kid[0]->v, hi = e->kid[1]->v;
        int acc = (int)e->v, iv = e->a, lp = smt_loop++, opened = 1;
        bprintf(b, "(let ((l%d ", acc); if (!smt(b, e->kid[2])) return 0; bprintf(b, ") (act%d true)) ", lp);
        for (i64 i = lo; i < hi; i++) {
            bprintf(b, "(let ((l%d #x%016llx)) ", iv, (unsigned long long)i);
            if (e->kid[3]) {
                bprintf(b, "(let ((go%d (and act%d (not (= ", lp, lp); smt_open++; int ok = smt(b, e->kid[3]); smt_open--; if (!ok) return 0; bprintf(b, " %s))))) ", ZERO);
                bprintf(b, "(let ((l%d (ite go%d ", acc, lp); smt_open++; ok = smt(b, e->kid[4]); smt_open--; if (!ok) return 0; bprintf(b, " l%d)) (act%d go%d)) ", acc, lp, lp);
                opened += 3;
            } else { bprintf(b, "(let ((l%d ", acc); smt_open++; int ok = smt(b, e->kid[4]); smt_open--; if (!ok) return 0; bput(b, ")) ", 3); opened += 2; }
        }
        bprintf(b, "l%d", acc); for (int i = 0; i < opened; i++) bput(b, ")", 1); return 1;
    }
    case K_PRIM: {
        int p = e->op; static const char *bv[] = { [P_ADD] = "bvadd", [P_SUB] = "bvsub", [P_MUL] = "bvmul", [P_BAND] = "bvand", [P_BOR] = "bvor", [P_BXOR] = "bvxor", [P_MOD] = "bvsrem" };
        if (p == P_NEG) { bput(b, "(bvneg ", 7); if (!smt(b, e->kid[0])) return 0; bput(b, ")", 1); return 1; }
        if (p >= P_CLZ) { /* no bit-count operator in QF_BV: popcount as a sum of bits, clz/ctz as a chain over bit positions */
            int t = smt_tmp++; bprintf(b, "(let ((x%d ", t); if (!smt(b, e->kid[0])) return 0; bput(b, ")) ", 3);
            if (p == P_POPC) { bput(b, "(bvadd", 6); for (int i = 0; i < 64; i++) bprintf(b, " ((_ zero_extend 63) ((_ extract %d %d) x%d))", i, i, t); bput(b, ")", 1); }
            else { for (int i = 0; i < 64; i++) { int bit = p == P_CLZ ? 63 - i : i; bprintf(b, "(ite (= ((_ extract %d %d) x%d) #b1) (_ bv%d 64) ", bit, bit, t, i); }
                bput(b, "(_ bv64 64)", 11); for (int i = 0; i < 64; i++) bput(b, ")", 1); }
            bput(b, ")", 1); return 1; }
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
static H *smt_names; static int smt_names_cap = 1 << 16, smt_names_n;
/* the solver keeps every define-fun for the whole session; a re-created Def with an old Merkle hash
 * (an edit that reverts) must reuse the existing definition, not redeclare it */
static int smt_has(H k) { /* lookup only */
    if (!smt_names) return 0;
    for (u64 i = k.a & (smt_names_cap - 1);; i = (i + 1) & (smt_names_cap - 1)) { if (heq(smt_names[i], k)) return 1; if (!(smt_names[i].a | smt_names[i].b)) return 0; }
}
static int smt_known(H k) {
    if (!smt_names || 2 * smt_names_n >= smt_names_cap) { H *o = smt_names; int oc = smt_names ? smt_names_cap : 0; if (o) smt_names_cap *= 2;
        smt_names = xcalloc(smt_names_cap, sizeof(H)); smt_names_n = 0; for (int i = 0; i < oc; i++) if (o[i].a | o[i].b) smt_known(o[i]); free(o); }
    for (u64 i = k.a & (smt_names_cap - 1);; i = (i + 1) & (smt_names_cap - 1)) {
        if (heq(smt_names[i], k)) return 1;
        if (!(smt_names[i].a | smt_names[i].b)) { smt_names[i] = k; smt_names_n++; return 0; } }
}
static int smt_define(Def *d) {
    if (d->smt_state) return d->smt_state; merkle(d);
    /* encode the body first (callees are defined mid-traversal, so save state) */
    Def *sc = smt_cur; int sl = smt_lambda, sabs = smt_abs_cur, sax = smt_in_axiom;
    u64 sx = smt_xc; smt_xc = 0;
    smt_cur = d; smt_lambda = 0; smt_abs_cur = 0; smt_in_axiom = 0; d->smt_state = -1; /* while encoding: a cycle cannot happen, but be safe */
    int cb = ctx_base, cf = ctx_frame, crf = ctx_rootframe, so = smt_open, si = smt_inl, sn = smt_nabs, sg = smt_gain; Def *cr = ctx_root; ctx_base = nctx; ctx_rootframe = ctx_frame = ++ctx_frames; ctx_root = d; smt_open = 0; smt_inl = 0;
    Buf body = { 0 }; int fg = fx_gen; fx_gen = ++fx_gens; int ok = smt(&body, d->body); fx_gen = fg; /* smt_nabs is restored: a callee defined mid-traversal is not a nested abstraction of the caller's loop */
    ctx_pop(ctx_base); ctx_base = cb; ctx_frame = cf; ctx_rootframe = crf; ctx_root = cr; smt_open = so; smt_inl = si; smt_nabs = sn; smt_gain = sg;
    d->smt_abs = smt_abs_cur; d->smt_x = smt_xc + body.n;
    smt_cur = sc; smt_lambda = sl; smt_abs_cur = sabs; smt_in_axiom = sax; smt_xc = sx;
    /* A solver expands a defined function at every application, so a body whose loops (unrolled smt_unroll_sym
     * times) call functions with loops grows as a product: JSON field lookup reached 6.6M terms and exhausted memory.
     * Past smt_xmax the function is left undefined, an uninterpreted function of its arguments like any opaque call:
     * still sound (a proof never depends on the body), and a summary can say what the caller needs of it. */
    if (!smt_xmax) { const char *v = getenv("PURE_SMT_MAX_EXPAND"); smt_xmax = v ? strtoull(v, 0, 10) : 4000000; }
    if (!ok || d->smt_x > smt_xmax) { free(body.p); return d->smt_state = -1; }
    H nk = d->mk; nk.b ^= (u64)(d->sym + 1) * 0x9E3779B97F4A7C15ULL; nk.a ^= (u64)(smt_epoch + 1) * 0xC2B2AE3D27D4EB4FULL; if (smt_inline_ok && d->kind == D_PROVE) nk.a ^= 0x5bd1e995; if (smt_search) nk.b ^= 0x27d4eb2f165667c5ULL; /* the name: hash, symbol, epoch and mode, as fname */
    H big = nk; big.b ^= 0xB16B16B16B16B16BULL; /* marks a definition left uninterpreted for its size */
    if (smt_known(nk)) { free(body.p); return d->smt_state = smt_has(big) ? -1 : 1; } /* a reverted edit: the solver already has it */
    Buf b = { 0 }; bput(&b, "(define-fun ", 12); fname(&b, d); bput(&b, " (", 2);
    for (int i = 0; i < d->np; i++) { bprintf(&b, "(l%d ", i); smt_sort(&b, d->pty[i]); bput(&b, ")", 1); }
    bput(&b, ") ", 2); smt_sort(&b, d->rty); bprintf(&b, " %.*s)\n", (int)body.n, body.p); free(body.p);
    /* the own solver expands callees as it reads the definition: what it built is the true size (the byte count above
     * only bounds what is sent); a definition past the limit stays in the solver but callers see an uninterpreted function */
    static int tmax = -1; if (tmax < 0) { const char *v = getenv("PURE_SMT_MAX_TERMS"); tmax = v ? atoi(v) : 1000000; }
    sv_deflim = d->kind == D_PROVE ? 0 : tmax + 1; /* the own solver stops building there (the definition is then unusable, and never used) */
    int t0 = sv_ntm; fputs(b.p, z3in); fflush(z3in); free(b.p); sv_deflim = 0;
    if (getenv("PURE_SMT_DEBUG") && sv_ntm - t0 > 10000) fprintf(stderr, "%s: definition built %d terms%s\n", sym_name[d->sym], sv_ntm - t0, sv_ntm - t0 > tmax ? ", left uninterpreted" : "");
    if (sv_ntm - t0 > tmax && d->kind != D_PROVE) { smt_known(big); return d->smt_state = -1; }
    return d->smt_state = 1;
}
/* A proved summary of f, as an axiom about f's uninterpreted function: at every application the solver meets (the own
 * solver instantiates it on each read of the function in the query's cone, Z3 by the pattern) the post holds of the
 * arguments and the result.  Only proved summaries are emitted, so every axiom is a true fact about f, and a claim
 * that uses one is still a claim about the real code. */
static void smt_axiom(Def *s) {
    char A[96]; snprintf(A, sizeof A, "p%016llx%016llx_%d", (unsigned long long)s->mk.a, (unsigned long long)s->mk.b, s->sym);
    if (smt_declared(A) || sum_trivial(s)) return;
    Def *f = defs[s->sumof - 1]; char N[96]; smt_uf_fn(f, N, sizeof N); Node *let = s->body; int r = let->a;
    Def *sc = smt_cur; int sl = smt_lambda, sabs = smt_abs_cur, sax = smt_in_axiom; smt_cur = s; smt_lambda = 0; smt_in_axiom = 1;
    int cb = ctx_base, cf = ctx_frame, so = smt_open, si = smt_inl; Def *cr = ctx_root; ctx_base = nctx; ctx_frame = ++ctx_frames; ctx_root = NULL; smt_open = 0; smt_inl = 0;
    Buf post = { 0 }; int ok = smt(&post, let->kid[1]);
    ctx_pop(ctx_base); ctx_base = cb; ctx_frame = cf; ctx_root = cr; smt_open = so; smt_inl = si;
    smt_cur = sc; smt_lambda = sl; smt_abs_cur = sabs; smt_in_axiom = sax;
    if (!ok) { if (getenv("PURE_SMT_DEBUG")) fprintf(stderr, "summary %s: its statement is outside the fragment, no axiom\n", sym_name[s->sym]); free(post.p); return; }
    Buf d = { 0 }; bprintf(&d, "(define-fun %s (", A);
    for (int i = 0; i < s->np; i++) { bprintf(&d, "(l%d ", i); smt_sort(&d, s->pty[i]); bput(&d, ")", 1); }
    bprintf(&d, "(l%d ", r); smt_sort(&d, f->rty); bprintf(&d, ")) Bool (not (= %.*s %s)))\n", (int)post.n, post.p, ZERO); free(post.p);
    if (!f->np) bprintf(&d, "(assert (%s %s))\n", A, N);
    else { bprintf(&d, "(assert (forall ((sx U%s)) (! (%s", N, A); for (int i = 0; i < f->np; i++) bprintf(&d, " (U%s_%d sx)", N, i);
        bprintf(&d, " (select %s sx)) :pattern ((select %s sx)))))\n", N, N); }
    bput(&d, "", 1); fputs(d.p, z3in); fflush(z3in); free(d.p);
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
    while (c != EOF && c != '\n') c = fgetc(z3out); /* the rest of the line, so the next reply starts fresh */
    out[n] = 0;
}
/* Universally quantified parameters.  Every value is built canonically from
 * free variables named by its path (a0, a1_n, a1_d, a2_f0, ...): an int is
 * free; a block is built from a free length in [0, 2^32] (longer blocks trap
 * on the machine, so no execution can observe one) and a free data array; a
 * record from its fields.  Arrays of blocks would need every element to be
 * canonical, which needs a quantifier: outside the fragment for now. */
static Buf cex_vars; static u64 smt_maxlen = 1ULL << 32; /* bounded mode lowers it */
/* term x of type t made canonical as smt_canon builds a parameter: lengths clamped to [0, max], data past the length the
 * default, records field by field, arrays of blocks element by element (a lambda per level, so no quantifier).  Sums are
 * not yet: a free tag would need a tester per variant. */
static int smt_canon_term(Buf *b, int t, const char *x) {
    static int k; if (tkind[t] == 0) { bprintf(b, "%s", x); return 1; }
    if (tkind[t] == 3 && defs[telem[t]]->nv) return 0;
    if (tkind[t] == 4) return 0;
    int n = k++;
    if (tkind[t] == 3) { Def *r = defs[telem[t]]; bprintf(b, "(let ((cc%d %s)) (mkT%d", n, x, t);
        for (int f = 0; f < r->nf; f++) { char sub[64]; snprintf(sub, sizeof sub, "(fT%d_%d cc%d)", t, f, n); bput(b, " ", 1); if (!smt_canon_term(b, r->fty[f], sub)) return 0; }
        bput(b, "))", 2); return 1; }
    bprintf(b, "(let ((cc%d %s)) (let ((cl%d (ite (bvule (lenT%d cc%d) #x%016llx) (lenT%d cc%d) %s))) (mkT%d cl%d (lambda ((ck%d (_ BitVec 64))) (ite (bvult ck%d cl%d) ",
            n, x, n, t, n, (unsigned long long)smt_maxlen, t, n, ZERO, t, n, n, n, n);
    char sub[64]; snprintf(sub, sizeof sub, "(select (datT%d cc%d) ck%d)", t, n, n);
    if (t == T_BYTES || tkind[telem[t]] == 0) bput(b, sub, strlen(sub)); else if (!smt_canon_term(b, telem[t], sub)) return 0;
    bput(b, " ", 1); if (t == T_BYTES) bput(b, "#x00", 4); else smt_dflt(b, telem[t]); bput(b, ")))))", 5); return 1;
}
static int smt_canon(Buf *decl, Buf *val, int t, const char *path) {
    if (tkind[t] == 0) { bprintf(decl, "(declare-const %s (_ BitVec 64))\n", path); bprintf(val, "%s", path); bprintf(&cex_vars, " %s", path); return 1; }
    if (tkind[t] == 3 && defs[telem[t]]->nv) { Def *r = defs[telem[t]]; /* a free tag in [0, nv) picks the variant */
        bprintf(decl, "(declare-const %s_t (_ BitVec 64))\n(assert (bvult %s_t #x%016llx))\n", path, path, (unsigned long long)r->nv); bprintf(&cex_vars, " %s_t", path);
        for (int v = 0; v < r->nv; v++) { if (v < r->nv - 1) bprintf(val, "(ite (= %s_t #x%016llx) ", path, (unsigned long long)v); bprintf(val, r->vnf[v] ? "(mkT%d_%d" : "mkT%d_%d", t, v);
            for (int i = 0; i < r->vnf[v]; i++) { char sub[256]; snprintf(sub, sizeof sub, "%s_v%d_%d", path, v, i); bput(val, " ", 1); if (!smt_canon(decl, val, r->vfty[v][i], sub)) return 0; }
            if (r->vnf[v]) bput(val, ")", 1); if (v < r->nv - 1) bput(val, " ", 1); }
        for (int v = 0; v < r->nv - 1; v++) bput(val, ")", 1); return 1; }
    if (tkind[t] == 3) { Def *r = defs[telem[t]]; bprintf(val, "(mkT%d", t);
        for (int f = 0; f < r->nf; f++) { char sub[256]; snprintf(sub, sizeof sub, "%s_f%d", path, f); bput(val, " ", 1); if (!smt_canon(decl, val, r->fty[f], sub)) return 0; }
        bput(val, ")", 1); return 1; }
    if (tkind[t] == 4) return db_smt_canon(decl, val, path);
    if (t != T_BYTES && tkind[telem[t]] != 0) { /* an array of blocks: a free array of elements, each made canonical where it is read */
        int e = telem[t]; Buf c = { 0 }; char x[300]; snprintf(x, sizeof x, "(select %s_d j%s)", path, path);
        if (!smt_canon_term(&c, e, x)) { free(c.p); return 0; }
        bprintf(decl, "(declare-const %s_n (_ BitVec 64))\n(declare-const %s_d (Array (_ BitVec 64) ", path, path); smt_sort(decl, e);
        bprintf(decl, "))\n(assert (and (bvsge %s_n %s) (bvsle %s_n #x%016llx)))\n(define-fun %s_v () ", path, ZERO, path, (unsigned long long)smt_maxlen, path); smt_sort(decl, t);
        bprintf(decl, " (mkT%d %s_n (lambda ((j%s (_ BitVec 64))) (ite (bvult j%s %s_n) %.*s ", t, path, path, path, path, (int)c.n, c.p); smt_dflt(decl, e); bput(decl, "))))\n", 5);
        bprintf(val, "%s_v", path); bprintf(&cex_vars, " %s_n %s_d", path, path); free(c.p); return 1; }
    const char *es = t == T_BYTES ? "(_ BitVec 8)" : "(_ BitVec 64)";
    bprintf(decl, "(declare-const %s_n (_ BitVec 64))\n(declare-const %s_d (Array (_ BitVec 64) %s))\n(assert (and (bvsge %s_n %s) (bvsle %s_n #x%016llx)))\n", path, path, es, path, ZERO, path, (unsigned long long)smt_maxlen);
    bprintf(val, "(mkT%d %s_n (lambda ((j (_ BitVec 64))) (ite (bvult j %s_n) (select %s_d j) %s)))", t, path, path, path, t == T_BYTES ? "#x00" : ZERO);
    bprintf(&cex_vars, " %s_n %s_d", path, path); return 1;
}
static int smt_params(Buf *b, Def *p) {
    cex_vars.n = 0;
    for (int i = 0; i < p->np; i++) { char path[16]; snprintf(path, sizeof path, "a%d", i);
        if (tkind[p->pty[i]] == 0) { if (!smt_canon(b, &(Buf){ 0 }, T_INT, path)) return 0; continue; }
        Buf v = { 0 }; char vp[16]; snprintf(vp, sizeof vp, "p%d", i); if (!smt_canon(b, &v, p->pty[i], vp)) { free(v.p); return 0; }
        bprintf(b, "(define-fun %s () ", path); smt_sort(b, p->pty[i]); bprintf(b, " %.*s)\n", (int)v.n, v.p); free(v.p); }
    return 1;
}
static void get_cex(Def *p, char *cex, int cexcap) {
    (void)p; Buf q = { 0 }; bprintf(&q, "(get-value (%.*s))\n", (int)cex_vars.n, cex_vars.p);
    fputs(q.p, z3in); fflush(z3in); free(q.p); z3_model(cex, cexcap);
}
/* ---- counterexamples are checked on the machine: the model is read back, the parameters are built
 * in the arena exactly as smt_canon describes them, and the claim's own compiled code is run.  A
 * model the machine refutes is a real counterexample; one it does not is either an artefact of loop
 * abstraction or (if no loop was abstracted) a mismatch between the encoding and the code generator,
 * which is reported as a bug instead of a verdict. */
typedef struct MX { const char *s; int n, nk; struct MX **k; } MX; /* atom (s, n) or list (k, nk) */
static const char *mx_p;
static MX *mx_read(void) {
    while (*mx_p == ' ' || *mx_p == '\n') mx_p++; MX *m = xcalloc(1, sizeof *m);
    if (*mx_p == '(') { mx_p++; for (;;) { while (*mx_p == ' ' || *mx_p == '\n') mx_p++; if (!*mx_p) return m; if (*mx_p == ')') { mx_p++; return m; }
            m->k = realloc(m->k, (m->nk + 1) * sizeof(MX *)); m->k[m->nk++] = mx_read(); } }
    m->s = mx_p; while (*mx_p && !strchr(" \n()", *mx_p)) mx_p++; m->n = mx_p - m->s; return m;
}
static int mx_is(MX *m, const char *a) { return m->s && m->n == (int)strlen(a) && !memcmp(m->s, a, m->n); }
static int mx_bv(MX *m, u64 *v) {
    if (!m->s || m->n < 3 || m->s[0] != '#') return 0; u64 x = 0;
    if (m->s[1] == 'x') { for (int i = 2; i < m->n; i++) { int c = m->s[i]; x = x << 4 | (c <= '9' ? c - '0' : (c | 32) - 'a' + 10); } }
    else if (m->s[1] == 'b') { for (int i = 2; i < m->n; i++) x = x << 1 | (m->s[i] == '1'); } else return 0;
    *v = x; return 1;
}
/* value of array term m at index j; var/val bind a lambda parameter */
static MX *mx_env[256][2]; static int mx_nenv; /* let bindings of the model term */
static int mx_eval(MX *m, u64 j, MX *var, u64 *out) {
    if (m->s) { if (var && m->n == var->n && !memcmp(m->s, var->s, m->n)) { *out = j; return 1; }
        for (int i = mx_nenv - 1; i >= 0; i--) if (m->n == mx_env[i][0]->n && !memcmp(m->s, mx_env[i][0]->s, m->n)) return mx_eval(mx_env[i][1], j, var, out);
        return mx_bv(m, out); }
    if (m->nk == 3 && mx_is(m->k[0], "let")) { int save = mx_nenv;
        for (int i = 0; i < m->k[1]->nk; i++) { MX *bd = m->k[1]->k[i]; if (bd->nk != 2 || mx_nenv == 256) { mx_nenv = save; return 0; } mx_env[mx_nenv][0] = bd->k[0]; mx_env[mx_nenv++][1] = bd->k[1]; }
        int ok = mx_eval(m->k[2], j, var, out); mx_nenv = save; return ok; }
    if (m->nk == 2 && !m->k[0]->s && m->k[0]->nk >= 2 && mx_is(m->k[0]->k[0], "as") && mx_is(m->k[0]->k[1], "const")) return mx_eval(m->k[1], j, var, out);
    if (m->nk == 4 && mx_is(m->k[0], "store")) { u64 i, v; if (!mx_eval(m->k[2], j, var, &i)) return 0; if (i == j && var == NULL) return mx_eval(m->k[3], j, var, out);
        if (var == NULL) return mx_eval(m->k[1], j, var, out); return 0; }
    if (m->nk == 3 && mx_is(m->k[0], "lambda") && !var && m->k[1]->nk == 1 && m->k[1]->k[0]->nk >= 1) return mx_eval(m->k[2], j, m->k[1]->k[0]->k[0], out);
    if (m->nk == 4 && mx_is(m->k[0], "ite")) { u64 c; if (!mx_eval(m->k[1], j, var, &c)) return 0; return mx_eval(c ? m->k[2] : m->k[3], j, var, out); }
    if (m->nk == 3 && mx_is(m->k[0], "=")) { u64 a, b; if (!mx_eval(m->k[1], j, var, &a) || !mx_eval(m->k[2], j, var, &b)) return 0; *out = a == b; return 1; }
    if (m->nk == 3 && (mx_is(m->k[0], "and") || mx_is(m->k[0], "or"))) { u64 a, b; if (!mx_eval(m->k[1], j, var, &a) || !mx_eval(m->k[2], j, var, &b)) return 0; *out = mx_is(m->k[0], "and") ? a && b : a || b; return 1; }
    if (m->nk == 2 && mx_is(m->k[0], "not")) { u64 a; if (!mx_eval(m->k[1], j, var, &a)) return 0; *out = !a; return 1; }
    if (mx_is(m, "true")) { *out = 1; return 1; } if (mx_is(m, "false")) { *out = 0; return 1; }
    return 0;
}
static MX *model_of(const char *var) { /* (get-value (var)) -> its term */
    char q[300], buf[1 << 16]; snprintf(q, sizeof q, "(get-value (%s))\n", var); fputs(q, z3in); fflush(z3in); z3_model(buf, sizeof buf);
    char *keep = strdup(buf); mx_p = keep; MX *m = mx_read(); if (m->nk == 1 && m->k[0]->nk == 2) return m->k[0]->k[1]; return NULL;
}
/* a value from the model by asking for its parts as terms (an array of blocks: smt_canon's P_v), each block small */
static int build_term(int t, const char *x, i64 *out) {
    MX *m; u64 v; char *sub = xmalloc(strlen(x) + 80); int ok = 0;
    if (tkind[t] == 0) { m = model_of(x); ok = m && mx_bv(m, &v); *out = (i64)v; free(sub); return ok; }
    if (tkind[t] == 3 && !defs[telem[t]]->nv) { Def *r = defs[telem[t]]; i64 f[256];
        for (int i = 0; i < r->nf; i++) { sprintf(sub, "(fT%d_%d %s)", t, i, x); if (!build_term(r->fty[i], sub, &f[i])) { free(sub); return 0; } }
        u64 *c = arena_ctl; i64 p = c[0]; c[0] += 8 + 8 * r->nf; *(i64 *)p = r->nf; memcpy((i64 *)p + 1, f, 8 * r->nf); *out = p; free(sub); return 1; }
    if (tkind[t] != 1 && tkind[t] != 2) { free(sub); return 0; }
    sprintf(sub, "(lenT%d %s)", t, x); m = model_of(sub); u64 n; if (!m || !mx_bv(m, &n) || n > 4096) { free(sub); return 0; }
    int byte = t == T_BYTES, blk = !byte && tkind[telem[t]] != 0; i64 *el = xmalloc((n + 1) * 8);
    for (u64 j = 0; j < n; j++) { sprintf(sub, "(select (datT%d %s) #x%016llx)", t, x, (unsigned long long)j);
        if (blk) { if (!build_term(telem[t], sub, &el[j])) { free(el); free(sub); return 0; } } else { m = model_of(sub); if (!m || !mx_bv(m, &v)) { free(el); free(sub); return 0; } el[j] = (i64)v; } }
    u64 *c = arena_ctl; i64 p = c[0]; c[0] += byte ? (n + 15) & ~7 : 8 + 8 * n; *(i64 *)p = n;
    for (u64 j = 0; j < n; j++) { if (byte) ((u8 *)p)[8 + j] = (u8)el[j]; else ((i64 *)p)[1 + j] = el[j]; }
    free(el); free(sub); *out = p; return 1;
}
static int build_val(int t, const char *path, i64 *out) {
    if (tkind[t] == 4) return 0; /* reading a database back from a model: not yet */
    if (tkind[t] == 0) { MX *m = model_of(path); u64 v; if (!m || !mx_bv(m, &v)) return 0; *out = (i64)v; return 1; }
    if (tkind[t] == 3 && defs[telem[t]]->nv) { Def *r = defs[telem[t]]; char sub[256]; snprintf(sub, sizeof sub, "%s_t", path);
        MX *m = model_of(sub); u64 v; if (!m || !mx_bv(m, &v) || v >= (u64)r->nv) return 0; i64 f[257]; f[0] = v;
        for (int i = 0; i < r->vnf[v]; i++) { snprintf(sub, sizeof sub, "%s_v%d_%d", path, (int)v, i); if (!build_val(r->vfty[v][i], sub, &f[1 + i])) return 0; }
        u64 *c = arena_ctl; i64 p = c[0]; int n = 1 + r->vnf[v]; c[0] += 8 + 8 * n; *(i64 *)p = n; memcpy((i64 *)p + 1, f, 8 * n); *out = p; return 1; }
    if (tkind[t] == 3) { Def *r = defs[telem[t]]; i64 f[256];
        for (int i = 0; i < r->nf; i++) { char sub[256]; snprintf(sub, sizeof sub, "%s_f%d", path, i); if (!build_val(r->fty[i], sub, &f[i])) return 0; }
        u64 *c = arena_ctl; i64 p = c[0]; c[0] += 8 + 8 * r->nf; *(i64 *)p = r->nf; memcpy((i64 *)p + 1, f, 8 * r->nf); *out = p; return 1; }
    if (t != T_BYTES && tkind[telem[t]] != 0) { char v[300]; snprintf(v, sizeof v, "%s_v", path); return build_term(t, v, out); }
    char sub[256]; snprintf(sub, sizeof sub, "%s_n", path); MX *mn = model_of(sub); u64 n; if (!mn || !mx_bv(mn, &n) || n > (1 << 24)) return 0;
    snprintf(sub, sizeof sub, "%s_d", path); MX *md = model_of(sub); if (!md) return 0;
    int byte = t == T_BYTES; u64 *c = arena_ctl; i64 p = c[0]; c[0] += byte ? (n + 15) & ~7 : 8 + 8 * n; *(i64 *)p = n;
    for (u64 j = 0; j < n; j++) { u64 v; if (!mx_eval(md, j, NULL, &v)) return 0; if (byte) ((u8 *)p)[8 + j] = v; else ((i64 *)p)[1 + j] = v; }
    *out = p; return 1;
}
static i64 call_fn(Def *d, i64 *a, int trc);
static int compiled_for_cex;
/* 1: the machine refutes the claim on the model; 0: it does not; -1: the model could not be rebuilt */
static int run_cex(Def *p) {
    if (!compiled_for_cex) { compiled_for_cex = 1; for (int i = 0; i < nall; i++) { Def *d = defs[all_syms[i]]; if (d->kind == D_FN) compile_def(d, 0); } }
    prod_sync(); /* production code of definitions that inlined an edited one */
    arena_reset(); i64 a[6] = { 0 };
    for (int i = 0; i < p->np; i++) { char path[16]; snprintf(path, sizeof path, tkind[p->pty[i]] == 0 ? "a%d" : "p%d", i); if (!build_val(p->pty[i], path, &a[i])) return -1; }
    /* the model may make a loop run ~2^62 times: replay in a child under a deadline; no answer = unconfirmed */
    code_for(p, 0); fflush(stdout); pid_t pid = fork(); if (pid < 0) return -1;
    if (!pid) { alarm(2); _exit(call_fn(p, a, 0) == 0 ? 10 : 11); }
    int st; if (waitpid(pid, &st, 0) < 0 || !WIFEXITED(st)) return -1;
    return WEXITSTATUS(st) == 10 ? 1 : WEXITSTATUS(st) == 11 ? 0 : -1;
}
/* proves (prove name (x...) e): e != 0 for all inputs.  -> 1 proved, 0 refuted, -1 outside, -2 unknown */
static int prove_once(Def *p, char *cex, int cexcap);
static int prove_go(Def *p, char *cex, int cexcap);
static int prove(Def *p, char *cex, int cexcap);
/* Before a claim: the summaries it may assume, each proved first (a proved one becomes an axiom), and its proof
 * key.  The key names exactly what the encoding can see: every definition the claim reaches, by name and shallow
 * hash (callees by name, and each of them is in the key too), except that a function with summaries is seen only
 * through them, so for it the key holds its signature and each summary's own definition and verdict, never its body.
 * A proved summary is thus a cached lemma: an edit to a summarized function re-proves its summaries (their key
 * expands the function's body), and when they still hold, every claim that assumed them keeps its key and its
 * verdict.  The summary's hash covers its statement and its callees by name; those callees are in the key too.
 * The one exception is a refutation, which was confirmed by running the hidden bodies: *full gets the claim's
 * whole Merkle closure as well, and refutations are kept under that. */
static void vk_ty(int t, void (*push)(int, void *), void *cx) { if (tkind[t] == 2) vk_ty(telem[t], push, cx); else if (tkind[t] == 3) push(telem[t], cx); }
typedef struct { u8 *seen; int *st, sp, cap; } VkS;
static void vk_push(int x, void *v) { VkS *s = v; if (s->seen[x]) return; s->seen[x] = 1; if (s->sp == s->cap) { s->cap = 2 * s->cap + 64; s->st = realloc(s->st, s->cap * sizeof(int)); } s->st[s->sp++] = x; }
static void vk_name(Buf *kb, int sym) { int n = strlen(sym_name[sym]); bput(kb, &n, 4); bput(kb, sym_name[sym], n); }
static H prove_deps(Def *p, H *full) {
    VkS s = { xcalloc(MAXSYM, 1), NULL, 0, 0 }; Buf kb = { 0 }; H h = def_hash(p, 0); bput(&kb, &h, 16); s.seen[p->sym] = 1;
    for (int i = 0; i < p->ncallees; i++) vk_push(p->callees[i], &s);
    while (s.sp) { int c = s.st[--s.sp]; Def *d = defs[c]; vk_name(&kb, c); if (!d) { bput(&kb, "?", 1); continue; }
        if (d->fix) { bput(&kb, "F", 1); bput(&kb, &d->sh, 16); continue; }
        if (d->native) { bput(&kb, "N", 1); continue; }
        if (d->kind != D_FN || !nsums_of[c] || c + 1 == p->sumof) { h = def_hash(d, 0); bput(&kb, &h, 16); for (int i = 0; i < d->ncallees; i++) vk_push(d->callees[i], &s); continue; }
        u8 hd[2] = { 'O', (u8)d->np }; bput(&kb, hd, 2); /* opaque: its signature, then its summaries */
        Buf sg = { 0 }; for (int i = 0; i < d->np; i++) { ser_type(&sg, d->pty[i], 0); vk_ty(d->pty[i], vk_push, &s); } ser_type(&sg, d->rty, 0); vk_ty(d->rty, vk_push, &s);
        bput(&kb, &sg.n, 4); bput(&kb, sg.p, sg.n); free(sg.p);
        for (int j = 0; j < nsums_of[c]; j++) { Def *S = defs[sums_of[c][j]]; if (!S) continue;
            if (!S->sum_state) { char cx[16]; prove(S, cx, sizeof cx); }
            vk_name(&kb, S->sym); h = def_hash(S, 0); bput(&kb, &h, 16); u8 ok = S->sum_state == 2; bput(&kb, &ok, 1);
            for (int i = 0; i < S->ncallees; i++) vk_push(S->callees[i], &s); } }
    free(s.seen); free(s.st); H k = hbytes(kb.p, kb.n);
    merkle(p); bput(&kb, &p->mk, 16); *full = hbytes(kb.p, kb.n); free(kb.p); return k;
}
typedef struct { H k; int r; char *cex; } PV; static PV *pv; static int npv, cappv;
/* Verdicts persist across runs in $PURE_CACHE/proofs under the proof key and PURE_PROVE_ID (the compiler's sources less
 * those no proof enters: the Makefile's PROVE_NO).  The key names the claim's whole closure and every summary it may assume, so a recorded
 * verdict is a fact about exactly this code: proved, bounded and refuted are kept.  Unknown and outside the fragment are
 * kept too: each is a failure wherever it is read, so a recorded one can never let a claim pass, and asking the solvers
 * again with the same closure spends their whole budget (20 s per claim on crux-app-pure's codec claims) to answer the same.
 * PURE_PROOF_RETRY=1 asks them again (after a solver change that keeps PURE_PROVE_ID, or on a faster machine).
 * record: key 16, verdict 4, model length 4, model.  PURE_PROOF_CACHE=off (any value) proves everything again. */
static int pcx_on = -1; static u64 pcx_hits, pcx_open; /* pcx_open: unknown or outside-fragment verdicts reused */
static H pcx_key(H k) { u8 b[25]; memcpy(b, &k, 16); u64 bid = PURE_PROVE_ID; memcpy(b + 16, &bid, 8); b[24] = 'P'; return hbytes(b, 25); }
static void pcx_put(H k, int r, const char *cex);
static void pcx_load(void) {
    pcx_on = pack_on && !getenv("PURE_PROOF_CACHE"); if (!pcx_on) return;
    char p[1100]; pack_path(p, "proofs"); int fd = open(p, O_RDONLY); if (fd < 0) return; struct stat st; u8 *buf = NULL; size_t n = 0;
    if (!fstat(fd, &st) && st.st_size > 0 && st.st_size < (1L << 30)) { flock(fd, LOCK_SH); buf = xmalloc(st.st_size); ssize_t got = read(fd, buf, st.st_size); flock(fd, LOCK_UN); n = got > 0 ? got : 0; }
    close(fd);
    for (size_t at = 0; at + 24 <= n;) { H k; int r; u32 cl; memcpy(&k, buf + at, 16); memcpy(&r, buf + at + 16, 4); memcpy(&cl, buf + at + 20, 4);
        if (at + 24 + cl > n || cl > 4095) break; char *c = xmalloc(cl + 1); memcpy(c, buf + at + 24, cl); c[cl] = 0;
        if (npv == cappv) { cappv = 2 * cappv + 64; pv = realloc(pv, cappv * sizeof(PV)); } pv[npv++] = (PV){ k, r | 0x100, c }; at += 24 + cl; } /* 0x100: from disk */
    free(buf);
}
static void pcx_put(H k, int r, const char *cex) {
    if (!pcx_on || (r != 1 && r != 2 && r != 0 && r != -1 && r != -2)) return; char p[1100]; pack_path(p, "proofs");
    int fd = open(p, O_WRONLY | O_CREAT | O_APPEND, 0644); if (fd < 0) return; u32 cl = strlen(cex); if (cl > 4095) cl = 4095;
    Buf b = { 0 }; bput(&b, &k, 16); bput(&b, &r, 4); bput(&b, &cl, 4); bput(&b, cex, cl);
    flock(fd, LOCK_EX); struct stat st; if (!fstat(fd, &st) && st.st_size > (64L << 20)) { if (ftruncate(fd, 0)) {} }
    if (write(fd, b.p, b.n) != (ssize_t)b.n) {} flock(fd, LOCK_UN); close(fd); free(b.p);
}
static int sum_trivial(Def *s) { Node *post = s->body->kid[1]; return post->k == K_INT && post->op == 0 && post->v != 0; }
static int prove(Def *p, char *cex, int cexcap) {
    /* a summary whose post is a nonzero constant holds of every call (every call terminates): it only makes f opaque to
     * other proofs, so its own obligation, which would encode f's whole body, is skipped, and it adds no axiom */
    if (p->sumof && sum_trivial(p)) { p->sum_state = 2; if (cex) cex[0] = 0; return 1; }
    if (p->sumof) p->sum_state = 1; /* a summary does not assume itself */
    if (pcx_on < 0) pcx_load();
    H full, k = pcx_key(prove_deps(p, &full)), kf = pcx_key(full); int r = -2, hit = 0;
    int retry = getenv("PURE_PROOF_RETRY") != 0;
    for (int i = npv - 1; i >= 0; i--) if ((heq(pv[i].k, k) || heq(pv[i].k, kf)) && !(retry && (signed char)(pv[i].r & 0xff) < 0)) { r = (signed char)(pv[i].r & 0xff); if (r < 0) pcx_open++; if (pv[i].r & 0x100) pcx_hits++; pack_mark('P', &pv[i].k); if (cex) snprintf(cex, cexcap, "%s", pv[i].cex); hit = 1; break; }
    if (!hit) { char c0[4096] = ""; r = prove_go(p, c0, sizeof c0); if (cex) snprintf(cex, cexcap, "%s", c0); if (r == 0) k = kf; /* a refutation ran the hidden bodies */
        if (npv == cappv) { cappv = 2 * cappv + 64; pv = realloc(pv, cappv * sizeof(PV)); } pv[npv++] = (PV){ k, r & 0xff, strdup(c0) }; pcx_put(k, r, c0); if (r == 1 || r == 2 || r == 0 || r == -1 || r == -2) pack_mark('P', &k); }
    if (p->sumof) { p->sum_state = r == 1 ? 2 : 3; if (r == 1) smt_axiom(p); }
    return r;
}
/* the recorded verdict for p's closure as it is now, or -9: pure prove skips its random samples for a claim already
 * proved (they could only cost time; samples are for refuting quickly what the solvers cannot settle) */
static int prove_cached(Def *p) {
    if (p->sumof && sum_trivial(p)) return 1; if (pcx_on < 0) pcx_load();
    int ss = p->sum_state; if (p->sumof) p->sum_state = 1; /* the key prove computes: a summary does not assume itself */
    H full, k = pcx_key(prove_deps(p, &full)), kf = pcx_key(full); p->sum_state = ss;
    for (int i = npv - 1; i >= 0; i--) if (heq(pv[i].k, k) || heq(pv[i].k, kf)) return (signed char)(pv[i].r & 0xff);
    return -9;
}
/* records verdict r for p's closure as it is now (pure watch: a claim whose changed callees were all proved equal to
 * their previous versions keeps the verdict it had, under its new key) */
static void prove_cache_put(Def *p, int r) {
    if (pcx_on < 0) pcx_load(); int ss = p->sum_state; if (p->sumof) p->sum_state = 1;
    H full, k = pcx_key(prove_deps(p, &full)); p->sum_state = ss;
    if (npv == cappv) { cappv = 2 * cappv + 64; pv = realloc(pv, cappv * sizeof(PV)); } pv[npv++] = (PV){ k, r & 0xff, strdup("") }; pcx_put(k, r, "");
}
static int has_blocks(Def *p) { for (int i = 0; i < p->np; i++) if (tkind[p->pty[i]] != 0) return 1; return 0; }
/* 1 proved for every input, 2 proved for every input whose blocks are at most smt_unroll_sym long
 * (no loop over a length is abstracted there, so short counterexamples are exact), 0 refuted (and
 * confirmed by running the code), -1 outside the fragment, -2 unknown, -3 encoding mismatch */
static int prove_go2(Def *p, char *cex, int cexcap);
/* A claim named bounded-* says its author expects the proof for short blocks only (it needs induction past them):
 * its full attempts ask the own solver alone, which answers or gives up within its budget, and only the bounded
 * attempt may fall back to Z3 (ui-event-kind-has-no-tab spent 20-80 s in Z3 on attempts that could not succeed) */
static int prove_go(Def *p, char *cex, int cexcap) {
    int b = smt_own && !strncmp(sym_name[p->sym], "bounded-", 8) && !getenv("PURE_SMT_BOUNDED_Z3");
    if (b) { fputs("(set-option :pure-fallback false)\n", z3in); fflush(z3in); smt_nofb = 1; }
    int r = prove_go2(p, cex, cexcap);
    if (b) { fputs("(set-option :pure-fallback true)\n", z3in); fflush(z3in); smt_nofb = 0; }
    return r;
}
static int prove_go2(Def *p, char *cex, int cexcap) {
    int r = prove_once(p, cex, cexcap);
    if (r == -2) { /* again with callees inlined where the claim's arguments give their loops more invariants */
        int st = p->smt_state; p->smt_state = 0; smt_inline_ok = 1; smt_inlined = 0;
        int ok = smt_define(p) > 0 && smt_inlined; char c1[4096] = ""; int r1 = ok ? prove_once(p, c1, sizeof c1) : -2;
        smt_inline_ok = 0; p->smt_state = st;
        if (r1 == 1) return 1; if (r1 == 0) { if (cex) snprintf(cex, cexcap, "%s", c1); return 0; } }
    if (r == -2 && !getenv("PURE_SMT_NO_SEARCH")) { /* again with searches encoded by their stop index (relational claims over two searches) */
        int *st = xmalloc((nall + 1) * sizeof(int)); for (int i = 0; i < nall; i++) { Def *d = defs[all_syms[i]]; st[i] = d ? d->smt_state : 0; if (d) d->smt_state = 0; }
        smt_search = 1; smt_loops_seen = 0; char c1[4096] = ""; int ok = smt_define(p) > 0 && smt_loops_seen, r1 = ok ? prove_once(p, c1, sizeof c1) : -2; smt_search = 0;
        for (int i = 0; i < nall; i++) { Def *d = defs[all_syms[i]]; if (d) d->smt_state = st[i]; } free(st);
        if (r1 == 1) return 1; if (r1 == 0) { if (cex) snprintf(cex, cexcap, "%s", c1); return 0; } }
    if (r != -2 || !has_blocks(p)) return r;
    if (smt_nofb) { fputs("(set-option :pure-fallback true)\n", z3in); fflush(z3in); }
    smt_maxlen = smt_unroll_sym; char c2[4096] = ""; int b = prove_once(p, c2, sizeof c2); smt_maxlen = 1ULL << 32;
    if (b == 1) return 2;
    if (b == 0 || b == -3) { if (cex) snprintf(cex, cexcap, "%s", c2); return b; }
    return r;
}
static int prove_once(Def *p, char *cex, int cexcap) {
    if (smt_define(p) < 0) return -1;
    for (int i = 0; i < p->np; i++) { Buf t = { 0 }; smt_sort(&t, p->pty[i]); free(t.p); }
    Buf b = { 0 }; bput(&b, "(push)\n", 7);
    if (!smt_params(&b, p)) { free(b.p); return -1; }
    bput(&b, "(assert (= ", 11); if (p->np) bput(&b, "(", 1); fname(&b, p); for (int i = 0; i < p->np; i++) bprintf(&b, " a%d", i); bprintf(&b, "%s %s))\n(check-sat)\n", p->np ? ")" : "", ZERO);
    const char *r = z3_check(b.p); free(b.p); int res = !strcmp(r, "unsat") ? 1 : !strcmp(r, "sat") ? 0 : -2;
    if (getenv("PURE_SMT_DEBUG")) fprintf(stderr, "claim %s: solver says %s\n", sym_name[p->sym], r);
    /* an ill-formed query is an encoding bug, never an open question: retrying it with callees inlined only grows it
     * (an ill-sorted presign took app-no-5xx past ten minutes into a crash) */
    if (!strncmp(r, "(error", 6)) { fprintf(stderr, "claim %s: the encoding is ill-formed: %s\n", sym_name[p->sym], r); fputs("(pop)\n", z3in); fflush(z3in); return -3; }
    if (res == 0 && cex) get_cex(p, cex, cexcap);
    if (res == 0) { int m = run_cex(p), abs = p->smt_abs; if (getenv("PURE_SMT_DEBUG")) fprintf(stderr, "claim %s: the model on the machine %s\n", sym_name[p->sym], m > 0 ? "refutes it" : m == 0 ? "does not refute it" : "could not be rebuilt");
        if (m == 0) res = abs ? -2 : -3;       /* spurious: from the abstraction, or an encoding bug */
        else if (m < 0 && abs) res = -2; }     /* cannot confirm a model that may rely on the abstraction */
    fputs("(pop)\n", z3in); fflush(z3in); return res;
}
/* verdicts by the pair of Merkle hashes: a Merkle hash fixes the whole call closure, so the verdict is a
 * fact about the two closures and holds whenever the pair recurs (an edit reverted and re-applied) */
typedef struct { H a, b; int r; } EqV; static EqV *eqv; static int eqv_n, eqv_cap;
static int *eqv_find(H a, H b) { for (int i = 0; i < eqv_n; i++) if (heq(eqv[i].a, a) && heq(eqv[i].b, b)) return &eqv[i].r; return NULL; }
/* are two versions of a function equal on every input? same codes as prove.  deadline (seconds, 0 none)
 * bounds the whole call, encoding included: past it the answer is -2 (unknown) */
static int prove_equiv(Def *a, Def *b, char *cex, int cexcap, double deadline) {
    if (a->np != b->np || a->rty != b->rty) return 0; for (int i = 0; i < a->np; i++) if (a->pty[i] != b->pty[i]) return 0;
    double t0 = now();
    if (smt_define(a) < 0 || smt_define(b) < 0) return -1;
    int *known = eqv_find(a->mk, b->mk); if (known) return *known;
    double left = deadline - (now() - t0); if (deadline > 0 && left <= 0) return -2; /* the definitions stay with the solver for later queries */
    for (int i = 0; i < a->np; i++) { Buf t = { 0 }; smt_sort(&t, a->pty[i]); free(t.p); }
    Buf q = { 0 }; bput(&q, "(push)\n", 7);
    if (!smt_params(&q, a)) { free(q.p); return -1; }
    const char *o = a->np ? "(" : "", *c = a->np ? ")" : "";
    bprintf(&q, "(assert (not (= %s", o); fname(&q, a); for (int i = 0; i < a->np; i++) bprintf(&q, " a%d", i);
    bprintf(&q, "%s %s", c, o); fname(&q, b); for (int i = 0; i < a->np; i++) bprintf(&q, " a%d", i); bprintf(&q, "%s)))\n", c);
    if (deadline > 0) bprintf(&q, "(set-option :timeout %d)\n", (int)(left * 1e3) + 1);
    bput(&q, "(check-sat)\n", 12);
    const char *r = z3_check(q.p); free(q.p); int res = !strcmp(r, "unsat") ? 1 : !strcmp(r, "sat") ? 0 : -2;
    if (res == 0 && cex) get_cex(a, cex, cexcap);
    fputs(deadline > 0 ? "(pop)\n(set-option :timeout 10000)\n" : "(pop)\n", z3in); fflush(z3in);
    if (res >= 0) { if (eqv_n == eqv_cap) { eqv_cap = 2 * eqv_cap + 64; eqv = realloc(eqv, eqv_cap * sizeof(EqV)); } eqv[eqv_n++] = (EqV){ a->mk, b->mk, res }; }
    return res;
}

