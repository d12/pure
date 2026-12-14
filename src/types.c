/* ------------------------------------------------------------ type check
 * Monomorphic and local: a definition checks against its own annotations and
 * its callees' signatures only, so an edit re-checks the definition and its
 * direct callers (put_def does both). Types never reach codegen. */
static const char *terr; static char terr_buf[512];
static int *tc_lty, tc_sym;
/* Sealed fields: a field whose name starts with '_' can be read, and its record built with new, only by
 * definitions in the record's module (the record's name up to its first '.', followed by '.') that are defined in
 * the record's own file.  So a module such as html can promise that every value of its type came from its own
 * constructors (escaped text): another file cannot add an html.* definition that builds one from raw bytes.
 * def_file (store.c) and rl_own (a reload's new owners, reload.c) say where a definition comes from; 0 means no
 * file (an expression, a session edit), which a file's record does not trust either. */
static u16 *def_file, *rl_own; static char **ld_paths;
static int tc_file(int s) { return rl_own && rl_own[s] ? rl_own[s] : def_file ? def_file[s] : 0; }
static int tc_sealed_ok(int rs) {
    const char *r = sym_name[rs], *d = sym_name[tc_sym], *dot = strchr(r, '.'); size_t m = dot ? (size_t)(dot - r) : strlen(r);
    return !strncmp(r, d, m) && d[m] == '.' && tc_file(rs) == tc_file(tc_sym);
}
static int tc_seal_err(int rs, const char *what) {
    const char *r = sym_name[rs], *dot = strchr(r, '.'); int m = dot ? (int)(dot - r) : (int)strlen(r), f = tc_file(rs);
    snprintf(terr_buf, sizeof terr_buf, "%s has sealed fields; only %.*s.* definitions%s%s may %s", r, m, r,
        f && ld_paths ? " in " : "", f && ld_paths ? ld_paths[f - 1] : "", what); terr = terr_buf; return -1;
}
static int ty_str(char *b, int n, int t) { /* a type as source text, for error messages */
    int k = tkind[t]; if (k != 2) return snprintf(b, n, "%s", k == 0 ? "int" : k == 1 ? "bytes" : k == 4 ? "db" : sym_name[telem[t]]);
    int m = snprintf(b, n, "(arr "); m += ty_str(b + m, n > m ? n - m : 0, telem[t]); return m + snprintf(b + m, n > m ? n - m : 0, ")");
}
static int tc_mis(const char *what, int want, int got) { /* "what: expected X, got Y" */
    char x[128], y[128]; ty_str(x, sizeof x, want); ty_str(y, sizeof y, got);
    snprintf(terr_buf, sizeof terr_buf, "%s: expected %s, got %s", what, x, y); terr = terr_buf; return -1; }
/* names defined in the store close to s (near_name), of definition kind k (-1: functions; D_REC: records and sums), for "did you mean" */
static int near_defs(const char *s, int k, char *out, int n) {
    int m = 0, c = 0; out[0] = 0;
    for (int i = 0; i < nsym && c < 4; i++) { Def *d = defs[i]; if (!d || d->native || (k < 0 ? d->kind != D_FN : d->kind != k)) continue;
        if (near_name(s, sym_name[i]) && m < n - 80) { m += snprintf(out + m, n - m, "%s%s", c ? ", " : "", sym_name[i]); c++; } }
    return c; }
static Def *tc_d; /* the definition being checked */
/* a type error on a parameter written without a type: it is an int because nothing said otherwise */
static void tc_unann(Node *k, int want) {
    if (!terr || !k || k->k != K_LOC || !tc_d || k->a >= tc_d->np || !(tc_d->unann >> k->a & 1) || want == T_INT) return;
    char t[128]; if (want >= 0) ty_str(t, sizeof t, want); else snprintf(t, sizeof t, "bytes");
    char b[512]; snprintf(b, sizeof b, "%s (parameter %d of %s is written without a type, so it is an int: write it as (name %s))", terr, k->a + 1, sym_name[tc_d->sym], t);
    snprintf(terr_buf, sizeof terr_buf, "%s", b); terr = terr_buf; }
static int tc_line; /* the innermost expression whose check failed: its line goes with the error */
static int tc_go(Node *e);
static int tc(Node *e) { int r = tc_go(e); if (r < 0 && !tc_line) tc_line = e->line; return r; }
static int tc_go(Node *e) {
    int t = -1, a, b;
#define SUB(i) ((a = tc(e->kid[i])) < 0 ? -1 : a)
#define WANT(i, ty, msg) do { if (SUB(i) < 0) return -1; if (a != (ty)) return tc_mis(msg, ty, a); } while (0)
    switch (e->k) {
    case K_INT: if (e->op == 1) { Def *r = defs[e->a]; e->v = -1; for (int v = 0; v < r->nv; v++) if (r->vname[v] == e->ix) e->v = v;
            if (e->v < 0) { terr = "no such variant"; return -1; } } t = e->op == 2 ? T_F64 : T_INT; break;
    case K_STR: t = T_BYTES; break;
    case K_LOC: t = tc_lty[e->a]; break;
    case K_PRIM: for (int i = 0; i < e->n; i++) { if (SUB(i) < 0) return -1; if (a != T_INT) { char w[200]; snprintf(w, sizeof w, "argument %d of %s (primitives take ints%s)", i + 1, prim_names[e->op],
                a == T_BYTES && (e->op == P_EQ || e->op == P_NE) ? "; compare bytes with (bytes-same a b) or bytes.eq" : ""); return tc_mis(w, T_INT, a); } } t = T_INT; break;
    case K_AND: case K_OR: WANT(0, T_INT, "and/or take ints"); WANT(1, T_INT, "and/or take ints"); t = T_INT; break;
    case K_IF: WANT(0, T_INT, "if condition must be an int"); if (SUB(1) < 0) return -1; b = a; if (SUB(2) < 0) return -1;
        if (a != b) return tc_mis("the else branch must have the then branch's type", b, a); t = a; break;
    case K_LET: if (SUB(0) < 0) return -1;
        if (e->aux) { /* a desugared case: the scrutinee is the sum, and the arms cover each variant exactly once */
            int S = telem[a]; Def *r = tkind[a] == 3 ? defs[S] : NULL; if (!r || !r->nv) { terr = "case on a value that is not a sum"; return -1; }
            int bad = e->aux != r->nv; for (int v = 0; v < r->nv; v++) { int hit = 0; for (int k = 0; k < e->aux; k++) hit += e->arms[k] == r->vname[v]; bad |= hit != 1; }
            if (bad) { /* name what is missing, doubled or not a variant, with arms ready to paste */
                int m = snprintf(terr_buf, sizeof terr_buf, "case on %s must have exactly one arm per variant", sym_name[S]);
                for (int v = 0; v < r->nv && m < (int)sizeof terr_buf - 120; v++) { int hit = 0; for (int k = 0; k < e->aux; k++) hit += e->arms[k] == r->vname[v];
                    if (hit > 1) m += snprintf(terr_buf + m, sizeof terr_buf - m, "; %s has %d arms", sym_name[r->vname[v]], hit);
                    if (!hit) { m += snprintf(terr_buf + m, sizeof terr_buf - m, "; missing (%s (", sym_name[r->vname[v]]);
                        for (int i = 0; i < r->vnf[v] && m < (int)sizeof terr_buf - 80; i++) m += snprintf(terr_buf + m, sizeof terr_buf - m, "%s%s", i ? " " : "", sym_name[r->vfname[v][i]]);
                        m += snprintf(terr_buf + m, sizeof terr_buf - m, ") ...)"); } }
                for (int k = 0; k < e->aux && m < (int)sizeof terr_buf - 80; k++) { int ok = 0; for (int v = 0; v < r->nv; v++) ok |= e->arms[k] == r->vname[v];
                    if (!ok) m += snprintf(terr_buf + m, sizeof terr_buf - m, "; %s is not a variant of %s", sym_name[e->arms[k]], sym_name[S]); }
                terr = terr_buf; return -1; } } tc_lty[e->a] = a; if (SUB(1) < 0) return -1; t = a; break;
    case K_FOR: WANT(0, T_INT, "loop bounds must be ints"); WANT(1, T_INT, "loop bounds must be ints");
        tc_lty[e->a] = T_INT; if (SUB(2) < 0) return -1; b = a; tc_lty[(int)e->v] = b;
        if (e->kid[3]) WANT(3, T_INT, "while condition must be an int");
        if (SUB(4) < 0) return -1; if (a != b) return tc_mis("the loop body must have the accumulator's type", b, a); t = b; break;
    case K_CALL: { Def *c = defs[e->a];
        static int Sp[3]; if (!Sp[0]) { Sp[0] = intern("set", 3); Sp[1] = intern("set in place", 12); Sp[2] = intern("copy arr", 8); }
        if (c->native && (c->sym == Sp[0] || c->sym == Sp[1] || c->sym == Sp[2])) { /* polymorphic over (arr T) */
            if (SUB(0) < 0) return -1; int at = a; if (tkind[at] != 2) { terr = "set takes an (arr T); use bset for bytes"; return -1; }
            if (e->n == 3) { WANT(1, T_INT, "set index must be an int"); WANT(2, telem[at], "set value must have the element type"); }
            t = at; break; }
        for (int i = 0; i < e->n; i++) { if (SUB(i) < 0) return -1; if (a != c->pty[i]) { char x[128], y[128]; ty_str(x, sizeof x, c->pty[i]); ty_str(y, sizeof y, a);
            static int Sfl; if (!Sfl) Sfl = intern("flat link", 9);
            if (c->sym == Sfl) snprintf(terr_buf, sizeof terr_buf, "a piece of (flat ...) must be bytes, got %s%s", y, a == T_INT ? " (write an int as text with bytes.format-int, lib/bytes.pure)" : "");
            else snprintf(terr_buf, sizeof terr_buf, "argument %d of %s: expected %s, got %s", i + 1, sym_name[c->sym], x, y); terr = terr_buf; tc_unann(e->kid[i], c->pty[i]); return -1; } }
        t = c->rty; break; }
    case K_LEN: if (SUB(0) < 0) return -1; if (tkind[a] == 0 || tkind[a] == 4) { terr = "len takes an array or bytes"; tc_unann(e->kid[0], -1); return -1; } t = T_INT; break;
    case K_GET: if (SUB(0) < 0) return -1; if (tkind[a] != 2) { terr = a == T_BYTES ? "get takes an (arr T); use bget for bytes" : "get takes an (arr T)"; tc_unann(e->kid[0], -1); return -1; }
        t = telem[a]; WANT(1, T_INT, "index must be an int"); WANT(2, t, "get default must have the element type"); break;
    case K_BGET: if (SUB(0) < 0) return -1; if (a != T_BYTES) { tc_mis(a != T_INT && tkind[a] == 2 ? "bget takes bytes (use get for an array)" : "bget takes bytes", T_BYTES, a); tc_unann(e->kid[0], T_BYTES); return -1; } WANT(1, T_INT, "index must be an int"); WANT(2, T_INT, "bget default must be an int"); t = T_INT; break;
    case K_NEW: if (e->op == 1) { Def *r = defs[e->a]; if (!r->nv) { terr = "make takes a sum type; records use new"; return -1; }
            if (SUB(0) < 0) return -1; int v = (int)e->kid[0]->v;
            if (e->n - 1 != r->vnf[v]) { terr = "make: wrong number of fields for the variant"; return -1; }
            for (int i = 1; i < e->n; i++) { if (SUB(i) < 0) return -1; if (a != r->vfty[v][i - 1]) { char w[200]; snprintf(w, sizeof w, "field %s of variant %s.%s", sym_name[r->vfname[v][i - 1]], sym_name[r->sym], sym_name[r->vname[v]]); return tc_mis(w, r->vfty[v][i - 1], a); } }
            t = rec_of(e->a); break; }
    { Def *r = defs[e->a]; if (r->nv) { terr = "new takes a record; sums use make"; return -1; }
        if (e->aux && (e->aux > r->nf || r->fname[e->aux - 1] != (int)e->v)) { terr = "a loop updates a field of this record in place by position, and the record's fields moved: reload the definitions that build it"; return -1; }
        for (int i = 0; i < r->nf; i++) if (sym_name[r->fname[i]][0] == '_' && !tc_sealed_ok(r->sym)) return tc_seal_err(r->sym, "build it");
        for (int i = 0; i < e->n; i++) { if (SUB(i) < 0) return -1; if (a != r->fty[i]) { char w[200]; const char *rn = sym_name[r->sym]; size_t L = strlen(rn);
                if (L > 5 && !strcmp(rn + L - 5, "%args")) snprintf(w, sizeof w, "argument %d (%s) of %.*s", i + 6, sym_name[r->fname[i]], (int)(L - 5), rn);
                else snprintf(w, sizeof w, "(new %s ...): field %d (%s)", rn, i + 1, sym_name[r->fname[i]]); return tc_mis(w, r->fty[i], a); } }
        t = rec_of(e->a); break; }
    case K_FIELD: { Def *r = defs[e->a]; if (SUB(0) < 0) return -1; if (a != rec_of(e->a)) { char w[200]; snprintf(w, sizeof w, "(. %s %s e): e", sym_name[e->a], sym_name[(int)e->v]); tc_mis(w, rec_of(e->a), a); tc_unann(e->kid[0], rec_of(e->a)); return -1; }
        if (e->op == 1) { e->ix = 0; t = T_INT; break; } /* the tag word */
        if (e->op == 2) { int v = -1; for (int j = 0; j < r->nv; j++) if (r->vname[j] == (int)e->v) v = j;
            if (v < 0) { terr = "no such variant"; return -1; } if (e->aux >= r->vnf[v]) { terr = "case arm binds more fields than the variant has"; return -1; }
            e->op = 2; e->ix = 1 + e->aux; e->ty = 0; t = r->vfty[v][e->aux]; break; }
        if (r->nv) { terr = "a sum's fields are read with case"; return -1; }
        e->ix = -1; for (int i = 0; i < r->nf; i++) if (r->fname[i] == (int)e->v) e->ix = i;
        if (e->ix < 0) { int m = snprintf(terr_buf, sizeof terr_buf, "%s has no field %s; its fields:", sym_name[r->sym], sym_name[(int)e->v]); for (int i = 0; i < r->nf && m < (int)sizeof terr_buf - 64; i++) m += snprintf(terr_buf + m, sizeof terr_buf - m, " %s", sym_name[r->fname[i]]); terr = terr_buf; return -1; }
        if (sym_name[(int)e->v][0] == '_' && !tc_sealed_ok(r->sym)) return tc_seal_err(r->sym, "read its sealed fields"); t = r->fty[e->ix]; break; }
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
    if (tkind[t] == 3 && (!defs[telem[t]] || defs[telem[t]]->kind != D_REC)) { const char *s = sym_name[telem[t]], *w = word_hint(s); char nr[300];
        if (w) snprintf(terr_buf, sizeof terr_buf, "unknown type %s: %s", s, w);
        else if (near_defs(s, D_REC, nr, sizeof nr)) snprintf(terr_buf, sizeof terr_buf, "unknown type %s (did you mean %s?)", s, nr);
        else snprintf(terr_buf, sizeof terr_buf, "unknown type %s: the types are int, float, bytes, db, (arr T) and the records and sums defined with rec and sum (defined in a file loaded with this one)", s);
        terr = terr_buf; return 0; }
    return 1;
}
/* A contract (docs/effects.md) ties an outgoing request record to the closed set of outcomes the program
 * may observe, and to the mold: a total Pure function from the raw response (a record the runtime fills by
 * field name) to that set.  The outcome sum must have a `nonconforming` variant, so a response the contract
 * does not describe is still a value every caller handles, and the runtime can see that it happened. */
static int typecheck_contract(Def *d) {
    Def *rq = defs[d->callees[0]], *o = defs[d->callees[1]], *m = defs[d->callees[2]];
    if (!rq || rq->kind != D_REC || rq->nv) { terr = "contract: the request must be a record"; return 0; }
    if (!o || o->kind != D_REC || !o->nv) { terr = "contract: the outcome must be a sum"; return 0; }
    int nc = 0; for (int v = 0; v < o->nv; v++) nc |= !strcmp(sym_name[o->vname[v]], "nonconforming");
    if (!nc) { terr = "contract: the outcome sum needs a nonconforming variant"; return 0; }
    if (!m || m->kind != D_FN || m->np != 1 || tkind[m->pty[0]] != 3 || !defs[telem[m->pty[0]]] || defs[telem[m->pty[0]]]->nv || m->rty != rec_of(o->sym)) { terr = "contract: the mold must be (def m ((r RAW)) OUT ...) with a record RAW"; return 0; }
    return 1;
}
static int typecheck(Def *d) {
    if (d->kind == D_CONTRACT) return typecheck_contract(d);
    if (d->kind == D_REC) { for (int i = 0; i < d->nf; i++) if (!type_ok(d->fty[i])) return 0;
        for (int v = 0; v < d->nv; v++) for (int i = 0; i < d->vnf[v]; i++) if (!type_ok(d->vfty[v][i])) return 0; return 1; }
    for (int i = 0; i < d->np; i++) if (!type_ok(d->pty[i])) return 0;
    if (!type_ok(d->rty)) return 0;
    if (!d->lty) d->lty = xcalloc(d->nloc + 1, sizeof(int));
    tc_lty = d->lty; tc_sym = d->sym; tc_line = 0; tc_d = d; for (int i = 0; i < d->np; i++) tc_lty[i] = d->pty[i];
    int t = tc(d->body); if (t < 0) return 0;
    if (t != d->rty) { char x[128], y[128]; ty_str(x, sizeof x, d->rty); ty_str(y, sizeof y, t);
        snprintf(terr_buf, sizeof terr_buf, d->kind == D_FN ? "the body is %s but the declared result type is %s%s" : "a test or claim must be an int, not %s%s", y, d->kind == D_FN ? x : "",
            d->kind == D_FN && d->rty == T_INT ? " (a result type left out defaults to int)" : ""); terr = terr_buf; return 0; }
    return 1;
}
