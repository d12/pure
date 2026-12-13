/* ------------------------------------------------------------ type check
 * Monomorphic and local: a definition checks against its own annotations and
 * its callees' signatures only, so an edit re-checks the definition and its
 * direct callers (put_def does both). Types never reach codegen. */
static const char *terr;
static int *tc_lty;
static int tc(Node *e) {
    int t = -1, a, b;
#define SUB(i) ((a = tc(e->kid[i])) < 0 ? -1 : a)
#define WANT(i, ty, msg) do { if (SUB(i) < 0) return -1; if (a != (ty)) { terr = msg; return -1; } } while (0)
    switch (e->k) {
    case K_INT: t = T_INT; break;
    case K_STR: t = T_BYTES; break;
    case K_LOC: t = tc_lty[e->a]; break;
    case K_PRIM: for (int i = 0; i < e->n; i++) WANT(i, T_INT, "arithmetic and comparison take ints"); t = T_INT; break;
    case K_AND: case K_OR: WANT(0, T_INT, "and/or take ints"); WANT(1, T_INT, "and/or take ints"); t = T_INT; break;
    case K_IF: WANT(0, T_INT, "if condition must be an int"); if (SUB(1) < 0) return -1; b = a; if (SUB(2) < 0) return -1;
        if (a != b) { terr = "if branches have different types"; return -1; } t = a; break;
    case K_LET: if (SUB(0) < 0) return -1; tc_lty[e->a] = a; if (SUB(1) < 0) return -1; t = a; break;
    case K_FOR: WANT(0, T_INT, "loop bounds must be ints"); WANT(1, T_INT, "loop bounds must be ints");
        tc_lty[e->a] = T_INT; if (SUB(2) < 0) return -1; b = a; tc_lty[(int)e->v] = b;
        if (e->kid[3]) WANT(3, T_INT, "while condition must be an int");
        if (SUB(4) < 0) return -1; if (a != b) { terr = "loop body type differs from the accumulator's"; return -1; } t = b; break;
    case K_CALL: { Def *c = defs[e->a];
        for (int i = 0; i < e->n; i++) { if (SUB(i) < 0) return -1; if (a != c->pty[i]) { terr = "argument type mismatch"; return -1; } }
        t = c->rty; break; }
    case K_LEN: if (SUB(0) < 0) return -1; if (tkind[a] == 0 || tkind[a] == 4) { terr = "len takes an array or bytes"; return -1; } t = T_INT; break;
    case K_GET: if (SUB(0) < 0) return -1; if (tkind[a] != 2) { terr = "get takes an (arr T); use bget for bytes"; return -1; }
        t = telem[a]; WANT(1, T_INT, "index must be an int"); WANT(2, t, "get default must have the element type"); break;
    case K_BGET: WANT(0, T_BYTES, "bget takes bytes"); WANT(1, T_INT, "index must be an int"); WANT(2, T_INT, "bget default must be an int"); t = T_INT; break;
    case K_NEW: { Def *r = defs[e->a];
        for (int i = 0; i < e->n; i++) { if (SUB(i) < 0) return -1; if (a != r->fty[i]) { terr = "field value type mismatch"; return -1; } }
        t = rec_of(e->a); break; }
    case K_FIELD: { Def *r = defs[e->a]; if (SUB(0) < 0) return -1; if (a != rec_of(e->a)) { terr = "field access on a value of another type"; return -1; }
        e->ix = -1; for (int i = 0; i < r->nf; i++) if (r->fname[i] == (int)e->v) e->ix = i;
        if (e->ix < 0) { terr = "no such field"; return -1; } t = r->fty[e->ix]; break; }
    case K_ARR: case K_BYTES: WANT(0, T_INT, "length must be an int"); tc_lty[e->a] = T_INT; if (SUB(1) < 0) return -1;
        if (e->k == K_BYTES && a != T_INT) { terr = "bytes elements must be ints"; return -1; }
        t = e->k == K_ARR ? arr_of(a) : T_BYTES; break;
    }
#undef SUB
#undef WANT
    return e->ty = t;
}
static int type_ok(int t) {
    if (tkind[t] == 2) return type_ok(telem[t]);
    if (tkind[t] == 3 && (!defs[telem[t]] || defs[telem[t]]->kind != D_REC)) { terr = "unknown record type"; return 0; }
    return 1;
}
static int typecheck(Def *d) {
    if (d->kind == D_REC) { for (int i = 0; i < d->nf; i++) if (!type_ok(d->fty[i])) return 0; return 1; }
    for (int i = 0; i < d->np; i++) if (!type_ok(d->pty[i])) return 0;
    if (!type_ok(d->rty)) return 0;
    if (!d->lty) d->lty = xcalloc(d->nloc + 1, sizeof(int));
    tc_lty = d->lty; for (int i = 0; i < d->np; i++) tc_lty[i] = d->pty[i];
    int t = tc(d->body); if (t < 0) return 0;
    if (t != d->rty) { terr = d->kind == D_FN ? "body type differs from the declared result type" : "tests and proofs must be ints"; return 0; }
    return 1;
}
