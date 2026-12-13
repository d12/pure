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
/* Sorts: int is a 64-bit vector; a block type T is a datatype (mkT len data)
 * whose data array is canonical (default element outside [0, len)), so SMT
 * equality of two values is equality of what any program can observe. */
static u8 sort_declared[MAXT];
static void smt_sort(Buf *b, int t);
static void elem_sort(Buf *b, int t) { if (t == T_BYTES) bput(b, "(_ BitVec 8)", 12); else smt_sort(b, telem[t]); }
static void smt_dflt(Buf *b, int t) {
    if (tkind[t] == 0) { bput(b, ZERO, strlen(ZERO)); return; }
    if (tkind[t] == 3) { Def *r = defs[telem[t]]; bprintf(b, "(mkT%d", t); for (int i = 0; i < r->nf; i++) { bput(b, " ", 1); smt_dflt(b, r->fty[i]); } bput(b, ")", 1); return; }
    bprintf(b, "(mkT%d %s ((as const (Array (_ BitVec 64) ", t, ZERO); elem_sort(b, t); bput(b, ")) ", 3);
    if (t == T_BYTES) bput(b, "#x00", 4); else smt_dflt(b, telem[t]); bput(b, "))", 2);
}
static void smt_sort(Buf *b, int t) {
    if (tkind[t] == 0) { bput(b, "(_ BitVec 64)", 13); return; }
    if (!sort_declared[t] && tkind[t] == 3) { /* a record: a datatype with one constructor; records are acyclic */
        Def *r = defs[telem[t]]; Buf d = { 0 }; bprintf(&d, "(declare-datatypes ((T%d 0)) (((mkT%d", t, t);
        for (int i = 0; i < r->nf; i++) { bprintf(&d, " (fT%d_%d ", t, i); smt_sort(&d, r->fty[i]); bput(&d, ")", 1); }
        bput(&d, "))))\n", 6); bput(&d, "", 1); sort_declared[t] = 1; fputs(d.p, z3in); free(d.p); }
    if (!sort_declared[t]) { sort_declared[t] = 1; Buf d = { 0 };
        bprintf(&d, "(declare-datatypes ((T%d 0)) (((mkT%d (lenT%d (_ BitVec 64)) (datT%d (Array (_ BitVec 64) ", t, t, t, t);
        elem_sort(&d, t); bput(&d, "))))))\n", 7); bput(&d, "", 1); fputs(d.p, z3in); free(d.p); }
    bprintf(b, "T%d", t);
}
static void fname(Buf *b, Def *d) { bprintf(b, "d%016llx%016llx", (unsigned long long)d->mk.a, (unsigned long long)d->mk.b); }
static int smt(Buf *b, Node *e) {
    switch (e->k) {
    case K_INT: bprintf(b, "#x%016llx", (unsigned long long)e->v); return 1;
    case K_STR: { Buf s0 = { 0 }; bprintf(&s0, "((as const (Array (_ BitVec 64) (_ BitVec 8))) #x00)");
        for (i64 i = 0; i < e->v; i++) { Buf s1 = { 0 }; bprintf(&s1, "(store %.*s #x%016llx #x%02x)", (int)s0.n, s0.p, (unsigned long long)i, e->str[i]); free(s0.p); s0 = s1; }
        Buf t = { 0 }; smt_sort(&t, T_BYTES); free(t.p);
        bprintf(b, "(mkT%d #x%016llx %.*s)", T_BYTES, (unsigned long long)e->v, (int)s0.n, s0.p); free(s0.p); return 1; }
    case K_NEW: { Buf s0 = { 0 }; smt_sort(&s0, e->ty); free(s0.p); bprintf(b, "(mkT%d", e->ty);
        for (int i = 0; i < e->n; i++) { bput(b, " ", 1); if (!smt(b, e->kid[i])) return 0; } bput(b, ")", 1); return 1; }
    case K_FIELD: bprintf(b, "(fT%d_%d ", e->kid[0]->ty, e->ix); if (!smt(b, e->kid[0])) return 0; bput(b, ")", 1); return 1;
    case K_LEN: bprintf(b, "(lenT%d ", e->kid[0]->ty); if (!smt(b, e->kid[0])) return 0; bput(b, ")", 1); return 1;
    case K_GET: case K_BGET: { int t = smt_tmp++, at = e->kid[0]->ty;
        bprintf(b, "(let ((g%d ", t); if (!smt(b, e->kid[0])) return 0; bprintf(b, ") (i%d ", t); if (!smt(b, e->kid[1])) return 0;
        bprintf(b, ")) (ite (bvult i%d (lenT%d g%d)) %s(select (datT%d g%d) i%d)%s ", t, at, t, e->k == K_BGET ? "((_ zero_extend 56) " : "", at, t, t, e->k == K_BGET ? ")" : "");
        if (!smt(b, e->kid[2])) return 0; bput(b, "))", 2); return 1; }
    case K_ARR: case K_BYTES: { int t = smt_tmp++, at = e->ty; Buf s0 = { 0 }; smt_sort(&s0, at); free(s0.p);
        bprintf(b, "(let ((n%d ", t); if (!smt(b, e->kid[0])) return 0;
        bprintf(b, ")) (let ((n%d (ite (bvslt n%d %s) %s n%d))) (mkT%d n%d (lambda ((l%d (_ BitVec 64))) (ite (bvult l%d n%d) ", t, t, ZERO, ZERO, t, at, t, e->a, e->a, t);
        if (e->k == K_BYTES) bput(b, "((_ extract 7 0) ", 17); if (!smt(b, e->kid[1])) return 0; if (e->k == K_BYTES) bput(b, ")", 1);
        bput(b, " ", 1); if (e->k == K_BYTES) bput(b, "#x00", 4); else smt_dflt(b, telem[at]); bput(b, ")))))", 5); return 1; }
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
static H *smt_names; static int smt_names_cap = 1 << 16, smt_names_n;
/* the solver keeps every define-fun for the whole session; a re-created Def with an old Merkle hash
 * (an edit that reverts) must reuse the existing definition, not redeclare it */
static int smt_known(H k) {
    if (!smt_names || 2 * smt_names_n >= smt_names_cap) { H *o = smt_names; int oc = smt_names ? smt_names_cap : 0; if (o) smt_names_cap *= 2;
        smt_names = xcalloc(smt_names_cap, sizeof(H)); smt_names_n = 0; for (int i = 0; i < oc; i++) if (o[i].a | o[i].b) smt_known(o[i]); free(o); }
    for (u64 i = k.a & (smt_names_cap - 1);; i = (i + 1) & (smt_names_cap - 1)) {
        if (heq(smt_names[i], k)) return 1;
        if (!(smt_names[i].a | smt_names[i].b)) { smt_names[i] = k; smt_names_n++; return 0; } }
}
static int smt_define(Def *d) {
    if (d->smt_state) return d->smt_state; merkle(d);
    if (smt_known(d->mk)) return d->smt_state = 1;
    Buf b = { 0 }; bput(&b, "(define-fun ", 12); fname(&b, d); bput(&b, " (", 2);
    for (int i = 0; i < d->np; i++) { bprintf(&b, "(l%d ", i); smt_sort(&b, d->pty[i]); bput(&b, ")", 1); }
    bput(&b, ") ", 2); smt_sort(&b, d->rty); bput(&b, " ", 1);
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
    while (c != EOF && c != '\n') c = fgetc(z3out); /* the rest of the line, so the next reply starts fresh */
    out[n] = 0;
}
/* Universally quantified parameters.  Every value is built canonically from
 * free variables named by its path (a0, a1_n, a1_d, a2_f0, ...): an int is
 * free; a block is built from a free length in [0, 2^32] (longer blocks trap
 * on the machine, so no execution can observe one) and a free data array; a
 * record from its fields.  Arrays of blocks would need every element to be
 * canonical, which needs a quantifier: outside the fragment for now. */
static Buf cex_vars;
static int smt_canon(Buf *decl, Buf *val, int t, const char *path) {
    if (tkind[t] == 0) { bprintf(decl, "(declare-const %s (_ BitVec 64))\n", path); bprintf(val, "%s", path); bprintf(&cex_vars, " %s", path); return 1; }
    if (tkind[t] == 3) { Def *r = defs[telem[t]]; bprintf(val, "(mkT%d", t);
        for (int f = 0; f < r->nf; f++) { char sub[256]; snprintf(sub, sizeof sub, "%s_f%d", path, f); bput(val, " ", 1); if (!smt_canon(decl, val, r->fty[f], sub)) return 0; }
        bput(val, ")", 1); return 1; }
    if (t != T_BYTES && tkind[telem[t]] != 0) return 0;
    const char *es = t == T_BYTES ? "(_ BitVec 8)" : "(_ BitVec 64)";
    bprintf(decl, "(declare-const %s_n (_ BitVec 64))\n(declare-const %s_d (Array (_ BitVec 64) %s))\n(assert (and (bvsge %s_n %s) (bvsle %s_n #x0000000100000000)))\n", path, path, es, path, ZERO, path);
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
/* proves (prove name (x...) e): e != 0 for all inputs.  -> 1 proved, 0 refuted, -1 outside, -2 unknown */
static int prove(Def *p, char *cex, int cexcap) {
    if (smt_define(p) < 0) return -1;
    for (int i = 0; i < p->np; i++) { Buf t = { 0 }; smt_sort(&t, p->pty[i]); free(t.p); }
    Buf b = { 0 }; bput(&b, "(push)\n", 7);
    if (!smt_params(&b, p)) { free(b.p); return -1; }
    bput(&b, "(assert (= (", 12); fname(&b, p); for (int i = 0; i < p->np; i++) bprintf(&b, " a%d", i); bprintf(&b, ") %s))\n(check-sat)\n", ZERO);
    const char *r = z3_check(b.p); free(b.p); int res = !strcmp(r, "unsat") ? 1 : !strcmp(r, "sat") ? 0 : -2;
    if (res == 0 && cex) get_cex(p, cex, cexcap);
    fputs("(pop)\n", z3in); fflush(z3in); return res;
}
/* are two versions of a function equal on every input? same codes as prove */
static int prove_equiv(Def *a, Def *b, char *cex, int cexcap) {
    if (a->np != b->np || a->rty != b->rty) return 0; for (int i = 0; i < a->np; i++) if (a->pty[i] != b->pty[i]) return 0;
    if (smt_define(a) < 0 || smt_define(b) < 0) return -1;
    for (int i = 0; i < a->np; i++) { Buf t = { 0 }; smt_sort(&t, a->pty[i]); free(t.p); }
    Buf q = { 0 }; bput(&q, "(push)\n", 7);
    if (!smt_params(&q, a)) { free(q.p); return -1; }
    bput(&q, "(assert (not (= (", 17); fname(&q, a); for (int i = 0; i < a->np; i++) bprintf(&q, " a%d", i);
    bput(&q, ") (", 3); fname(&q, b); for (int i = 0; i < a->np; i++) bprintf(&q, " a%d", i); bput(&q, "))))\n(check-sat)\n", 17);
    const char *r = z3_check(q.p); free(q.p); int res = !strcmp(r, "unsat") ? 1 : !strcmp(r, "sat") ? 0 : -2;
    if (res == 0 && cex) get_cex(a, cex, cexcap);
    fputs("(pop)\n", z3in); fflush(z3in); return res;
}

