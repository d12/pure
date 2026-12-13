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

