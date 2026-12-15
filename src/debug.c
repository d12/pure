/* ------------------------------------------------------------ pure debug: replay with every step shown (docs/tooling.md)
 * A Pure function is a function: its result depends only on its arguments and the code, never on when or where it
 * runs.  So a debugger needs no breakpoints, no stepping a live process and no reverse execution: any point of any
 * run can be recomputed on its own, as often as wanted, with the same answer.  `pure debug` takes a closed
 * expression (an expression, a test's body, or a recorded input applied to the entry point) and walks its source
 * the way evaluation went: the value of each let, the branch each if took, each call of a user function with its
 * arguments and result and then, to a depth, the call's own body with its parameters bound, the first iterations
 * of each loop with the accumulator after each one.  Every value shown is computed by compiling the subexpression
 * as a zero-parameter definition and running it: the same compiler and machine code as the real run, not an
 * interpreter that could disagree with it.  A value already computed is bound by a definition whose code returns
 * it (`dbg_const`), so frames refer to their arguments by value instead of repeating their callers' text, and the
 * arena is never reset during a session, so those values stay valid.
 * `pure serve --record DIR` and `pure run --record DIR` write each input the entry receives to a file; `pure debug
 * FILES --replay FILE` applies the entry to it again.  The database is not recorded: a replayed entry that takes
 * one gets an empty database (record a db-free entry's input, or reproduce state with a fixture). */
static const char *dbg_rec; static int dbg_nrec; static int dbg_iter = -1, dbg_depth = 3, dbg_loops = 3, dbg_max = 400, dbg_lines, dbg_nconst, dbg_neval;
/* ---- values to bytes and back, by type (no sharing kept: inputs are trees in practice) */
static void dbg_ser(Buf *b, i64 v, int t, int depth) {
    if (depth > 64) die("record: value nests too deeply");
    if (tkind[t] == 0) { bput(b, &v, 8); return; } if (tkind[t] == 4) return; /* a db is not recorded */
    i64 n = *(i64 *)v; bput(b, &n, 8);
    if (tkind[t] == 1) { bput(b, (u8 *)v + 8, n); return; }
    if (tkind[t] == 2) { for (i64 i = 0; i < n; i++) dbg_ser(b, ((i64 *)v)[1 + i], telem[t], depth + 1); return; }
    Def *r = defs[telem[t]];
    if (r->nv) { i64 tag = ((i64 *)v)[1]; bput(b, &tag, 8); for (int i = 0; i < r->vnf[tag]; i++) dbg_ser(b, ((i64 *)v)[2 + i], r->vfty[tag][i], depth + 1); }
    else for (int i = 0; i < r->nf; i++) dbg_ser(b, ((i64 *)v)[1 + i], r->fty[i], depth + 1);
}
static const u8 *dbg_p, *dbg_e;
static i64 dbg_rd(void) { if (dbg_e - dbg_p < 8) die("replay: the record is shorter than its type says (was the program's input type changed?)"); i64 v; memcpy(&v, dbg_p, 8); dbg_p += 8; return v; }
static i64 dbg_de(int t, int depth) {
    if (depth > 64) die("replay: value nests too deeply");
    if (tkind[t] == 0) return dbg_rd(); if (tkind[t] == 4) return 0; /* the empty database */
    i64 n = dbg_rd(); if (n < 0 || n > dbg_e - dbg_p + 1) die("replay: bad length in the record");
    if (tkind[t] == 1) { i64 p = arena_block(n, 1); memcpy((u8 *)p + 8, dbg_p, n); dbg_p += n; return p; }
    i64 p = arena_block(n, 0);
    if (tkind[t] == 2) { for (i64 i = 0; i < n; i++) ((i64 *)p)[1 + i] = dbg_de(telem[t], depth + 1); return p; }
    Def *r = defs[telem[t]];
    if (r->nv) { i64 tag = dbg_rd(); if (tag < 0 || tag >= r->nv || n != 1 + r->vnf[tag]) die("replay: the record does not fit %s", sym_name[r->sym]); ((i64 *)p)[1] = tag; for (int i = 0; i < r->vnf[tag]; i++) ((i64 *)p)[2 + i] = dbg_de(r->vfty[tag][i], depth + 1); }
    else { if (n != r->nf) die("replay: the record does not fit %s", sym_name[r->sym]); for (int i = 0; i < r->nf; i++) ((i64 *)p)[1 + i] = dbg_de(r->fty[i], depth + 1); }
    return p;
}
static void dbg_tystr(char *b, int n, int t) { if (t == T_F64) snprintf(b, n, "float"); else ty_str(b, n, t); }
/* one file per input: "pure-record 2", the entry, the argument's position and type, the database version the handler
 * read ("none" if it took no database), then the value */
static void dbg_record(Def *e, int ix, i64 v, u64 seq) {
    if (!dbg_rec) return; Buf b = { 0 }; char ty[256]; dbg_tystr(ty, sizeof ty, e->pty[ix]);
    bprintf(&b, "pure-record 2\n%s\n%d\n%s\n", sym_name[e->sym], ix, ty); if (seq == ~0ULL) bprintf(&b, "none\n"); else bprintf(&b, "%llu\n", (unsigned long long)seq); dbg_ser(&b, v, e->pty[ix], 0);
    char path[4096]; snprintf(path, sizeof path, "%s/%d-%06d.in", dbg_rec, (int)getpid(), dbg_nrec++);
    char tmp[4200]; snprintf(tmp, sizeof tmp, "%s.tmp", path); FILE *f = fopen(tmp, "wb");
    if (f) { fwrite(b.p, 1, b.n, f); fclose(f); rename(tmp, path); } free(b.p);
}
/* ---- evaluation of closed text */
static jmp_buf *dbg_jmp_save;
static int dbg_eval(const char *text, size_t n, i64 *out, int *ty) {
    Buf b = { 0 }; bprintf(&b, "(def %%dbg%d () ", dbg_neval++); bput(&b, text, n); bput(&b, ")", 1);
    jmp_buf j; jmp_buf *o = die_jmp; die_jmp = &j; const char *srp = rp, *srend = rend; int ok = 0;
    if (!setjmp(j)) { rp = b.p; rend = b.p + b.n; SX *x = readx(); Def *d = parse_def(x);
        d->rty = T_INT; d->lty = xcalloc(d->nloc + 1, sizeof(int)); tc_lty = d->lty; tc_sym = d->sym; tc_line = 0; int t = tc(d->body);
        if (t >= 0) { d->rty = t; if (put_def(d, 1)) { compile_def(d, 1); db_rlog_reset(); blob_reset(); *out = ((i64(*)(void))d->code[1])(); *ty = t; ok = 1; } } }
    die_jmp = o; rp = srp; rend = srend; free(b.p); return ok;
}
static int dbg_const(i64 v, int ty) { /* a definition whose code returns v: how a frame names a value it has */
    char nm[32]; int n = snprintf(nm, sizeof nm, "%%dbgc%d", dbg_nconst++); Def *d = xcalloc(1, sizeof *d); d->sym = intern(nm, n); d->kind = D_FN; d->np = 0; d->rty = ty;
    d->body = mk(K_INT, 0); d->body->v = v; d->lty = xcalloc(1, sizeof(int)); d->callees = xmalloc(sizeof(int)); d->sh = def_hash(d, 0);
    d->src = strdup(nm); if (!put_def(d, 0)) die("debug: %s", err); compile_def(d, 1); return d->sym;
}
typedef struct { Buf pre; int closes; const char *src, *path, *name; int line0, cap; WN *at; char **vn, **vv, **vc; } Frame; /* vn/vv[i]: what the i-th close binds */
/* pure dap (src/dap.c) keeps every line of the walk as a step, with the frames then live and their bindings */
typedef struct { char *name, *path; int line, nv; char **vn, **vv, **vc; } DStepFr; /* vc: the definition holding the value, for evaluate */ typedef struct { char *text; int nfr; DStepFr *fr; } DStep;
static int dbg_dap; static DStep *dsteps; static int ndsteps; static Frame *dbg_stk[256]; static int dbg_nstk;
static int dbg_fline(Frame *f) { if (!f->src || !f->at || !f->at->o) return f->line0; const char *s = f->src; size_t n = strlen(s); if (f->at->o < s || f->at->o > s + n) return f->line0;
    int l = f->line0; for (const char *c = s; c < f->at->o; c++) l += *c == '\n'; return l; }
static int dbg_eval_in(Frame *f, WN *e, i64 *v, int *ty) { Buf b = { 0 }; bput(&b, f->pre.p, f->pre.n); bput(&b, e->t, e->n); for (int i = 0; i < f->closes; i++) bput(&b, ")", 1); int ok = dbg_eval(b.p, b.n, v, ty); free(b.p); return ok; }
static void dbg_out(int ind, const char *fmt, ...) {
    va_list a; va_start(a, fmt); char *t = 0; if (vasprintf(&t, fmt, a) < 0) t = strdup(""); va_end(a);
    for (char *q; (q = strstr(t, "(%dbgc")) && strchr(q, ')'); ) { char *r = strchr(q, ')') + 1; static const char rep[] = "<recorded>"; /* a replayed value's holder reads as what it is */
        size_t tail = strlen(r) + 1; if ((size_t)(r - q) >= sizeof rep - 1) { memcpy(q, rep, sizeof rep - 1); memmove(q + sizeof rep - 1, r, tail); } else { size_t o = q - t; t = realloc(t, strlen(t) + sizeof rep); q = t + o; r = q + (strchr(q, ')') + 1 - q); memmove(q + sizeof rep - 1, r, tail); memcpy(q, rep, sizeof rep - 1); } }
    if (dbg_dap) { if (ndsteps >= dbg_max) { free(t); return; }
        dsteps = realloc(dsteps, (ndsteps + 1) * sizeof *dsteps); DStep *st = &dsteps[ndsteps++]; st->text = t; st->nfr = dbg_nstk; st->fr = xcalloc(dbg_nstk + 1, sizeof(DStepFr));
        for (int i = 0; i < dbg_nstk; i++) { Frame *f = dbg_stk[dbg_nstk - 1 - i]; DStepFr *d = &st->fr[i]; d->name = strdup(f->name ? f->name : "?"); d->path = f->path ? strdup(f->path) : 0; d->line = dbg_fline(f);
            d->nv = f->closes; d->vn = xcalloc(f->closes + 1, sizeof(char *)); d->vv = xcalloc(f->closes + 1, sizeof(char *)); d->vc = xcalloc(f->closes + 1, sizeof(char *)); for (int k = 0; k < f->closes; k++) { d->vn[k] = f->vn[k]; d->vv[k] = f->vv[k]; d->vc[k] = f->vc[k]; } }
        (void)ind; return; }
    if (dbg_lines++ >= dbg_max) { if (dbg_lines == dbg_max + 1) printf("... (more than %d lines: --max N shows more, --depth N fewer calls deep)\n", dbg_max); free(t); return; }
    for (int i = 0; i < ind; i++) fputs("  ", stdout); fputs(t, stdout); fputc('\n', stdout); free(t); }
static char *dbg_val(i64 v, int ty) { char *m = 0; size_t mn = 0; FILE *f = open_memstream(&m, &mn); print_val(f, v, ty); fclose(f); if (mn > 240) strcpy(m + 237, "..."); return m; }
static char *dbg_src(WN *e) { int n = e->n > 100 ? 97 : e->n; char *s = xmalloc(n + 4); memcpy(s, e->t, n); s[n] = 0; for (char *c = s; *c; c++) if (*c == '\n' || *c == '\t') *c = ' '; if (e->n > 100) strcat(s, "..."); return s; }
static void dbg_bind(Frame *f, WN *name, i64 v, int ty) { int c = dbg_const(v, ty); bprintf(&f->pre, "(let %.*s (%s) ", name->n, name->t, sym_name[c]);
    if (f->closes >= f->cap) { f->cap = f->cap ? 2 * f->cap : 16; f->vn = realloc(f->vn, f->cap * sizeof(char *)); f->vv = realloc(f->vv, f->cap * sizeof(char *)); f->vc = realloc(f->vc, f->cap * sizeof(char *)); }
    f->vn[f->closes] = strndup(name->t, name->n); f->vv[f->closes] = dbg_dap ? dbg_val(v, ty) : 0; f->vc[f->closes] = sym_name[c]; f->closes++; }
static void dbg_walk(WN *e, Frame *f, int ind, int depth);
static void dbg_kids(WN *e, Frame *f, int ind, int depth, int from) { for (int i = from; i < e->nk; i++) dbg_walk(e->k[i], f, ind, depth); }
static int dbg_is(WN *e, const char *s) { return e->head >= 0 && !strcmp(sym_name[e->head], s); }
static void dbg_call(WN *e, Frame *f, int ind, int depth, Def *d) {
    i64 av[6]; int at[6], ok = 1; for (int i = 1; i < e->nk; i++) { dbg_walk(e->k[i], f, ind, depth); ok &= dbg_eval_in(f, e->k[i], &av[i - 1], &at[i - 1]); }
    i64 v; int ty; char *s = dbg_src(e); f->at = e; if (!ok || !dbg_eval_in(f, e, &v, &ty)) { dbg_out(ind, "%s => (cannot be evaluated here)", s); free(s); return; }
    char *vs = dbg_val(v, ty); dbg_out(ind, "%s => %s", s, vs); free(s); free(vs);
    if (depth >= dbg_depth) return;
    const char *src = d->src; WN *def; { const char *srp = rp, *srend = rend; rp = src; rend = src + strlen(src); def = why_tree(readx()); rp = srp; rend = srend; }
    if (def->nk < 4 || def->k[2]->nk != d->np) return; /* a generated or wide definition: its value is shown, not its steps */
    Frame g = { { 0 }, 0 }; bput(&g.pre, "", 0); Buf hdr = { 0 }; bprintf(&hdr, "%s", sym_name[d->sym]);
    g.src = src; g.name = sym_name[d->sym]; g.line0 = d->line; g.path = def_file && def_file[d->sym] && ld_paths ? ld_paths[def_file[d->sym] - 1] : 0; g.at = def->k[def->nk - 1];
    if (dbg_nstk < 256) dbg_stk[dbg_nstk++] = &g;
    for (int i = 0; i < d->np; i++) { WN *p = def->k[2]->k[i]; WN *nm = p->nk == 2 ? p->k[0] : p; dbg_bind(&g, nm, av[i], at[i]); char *vs2 = dbg_val(av[i], at[i]); bprintf(&hdr, " %.*s=%s", nm->n, nm->t, vs2); free(vs2); }
    dbg_out(ind + 1, "%s", hdr.p); free(hdr.p);
    dbg_walk(def->k[def->nk - 1], &g, ind + 1, depth + 1); free(g.pre.p); if (dbg_nstk && dbg_stk[dbg_nstk - 1] == &g) dbg_nstk--;
}
static void dbg_loop(WN *e, Frame *f, int ind, int depth) { /* (for i lo hi acc init body) / (while i lo hi acc init cond body) */
    int w = dbg_is(e, "while"); if (e->nk != 7 + w) { dbg_kids(e, f, ind, depth, 1); return; }
    for (int i = 2; i <= 5; i += i == 3 ? 2 : 1) dbg_walk(e->k[i], f, ind, depth); /* lo, hi, init */
    i64 v, lo, hi; int ty, t2; char *s = dbg_src(e);
    if (!dbg_eval_in(f, e, &v, &ty) || !dbg_eval_in(f, e->k[2], &lo, &t2) || !dbg_eval_in(f, e->k[3], &hi, &t2)) { dbg_out(ind, "%s => (cannot be evaluated here)", s); free(s); return; }
    char *vs = dbg_val(v, ty); dbg_out(ind, "%s => %s  (%s %.*s from %lld below %lld)", s, vs, w ? "while" : "for", e->k[1]->n, e->k[1]->t, (long long)lo, (long long)hi); free(s); free(vs);
    i64 n = hi > lo ? hi - lo : 0, stop = -1;
    if (w) for (i64 k = 0; k < n && k < 100000; k++) { /* a while checks its condition before each step: where it stops */
        Buf u = { 0 }; bprintf(&u, "(let %.*s %lld (let %.*s (while %.*s %.*s (min %.*s (+ %.*s %lld))", e->k[1]->n, e->k[1]->t, (long long)(lo + k), e->k[4]->n, e->k[4]->t, e->k[1]->n, e->k[1]->t, e->k[2]->n, e->k[2]->t, e->k[3]->n, e->k[3]->t, e->k[2]->n, e->k[2]->t, (long long)k);
        for (int i = 4; i < e->nk; i++) bprintf(&u, " %.*s", e->k[i]->n, e->k[i]->t); bprintf(&u, ") %.*s))", e->k[6]->n, e->k[6]->t);
        WN uw = { u.p, (int)u.n, 0, -1, 0 }; i64 cv; int ct; int st = dbg_eval_in(f, &uw, &cv, &ct) && !cv; free(u.p); if (st) { stop = k; n = k; break; } }
    for (i64 k = 0; k < n; k++) { if (k == dbg_loops && n > dbg_loops + 1) { dbg_out(ind + 1, "... %lld more", (long long)(n - dbg_loops - 1)); k = n - 1; }

        Buf t = { 0 }; bprintf(&t, "(%s %.*s %.*s (min %.*s (+ %.*s %lld))", w ? "while" : "for", e->k[1]->n, e->k[1]->t, e->k[2]->n, e->k[2]->t, e->k[3]->n, e->k[3]->t, e->k[2]->n, e->k[2]->t, (long long)(k + 1));
        for (int i = 4; i < e->nk; i++) bprintf(&t, " %.*s", e->k[i]->n, e->k[i]->t); bput(&t, ")", 1);
        WN tmp = { t.p, (int)t.n, 0, -1, 0 }; i64 a; int at; size_t p1 = f->pre.n; int c1 = f->closes;
        if (dbg_eval_in(f, &tmp, &a, &at)) { if (dbg_dap) dbg_bind(f, e->k[1], lo + k, T_INT); /* the stepping view shows the iteration's variable */
            char *as = dbg_val(a, at); dbg_out(ind + 1, "%.*s=%lld: %.*s = %s", e->k[1]->n, e->k[1]->t, (long long)(lo + k), e->k[4]->n, e->k[4]->t, as); free(as); f->pre.n = p1; f->closes = c1; }
        if ((k == dbg_iter || (dbg_dap && dbg_iter < 0)) && dbg_eval_in(f, &tmp, &a, &at)) { /* pure dap steps into every iteration it shows */ /* --iter K: step into that iteration, its variable and accumulator bound */
            i64 pa = 0; int pt = at; Buf q = { 0 }; bprintf(&q, "(%s %.*s %.*s (min %.*s (+ %.*s %lld))", w ? "while" : "for", e->k[1]->n, e->k[1]->t, e->k[2]->n, e->k[2]->t, e->k[3]->n, e->k[3]->t, e->k[2]->n, e->k[2]->t, (long long)k);
            for (int i = 4; i < e->nk; i++) bprintf(&q, " %.*s", e->k[i]->n, e->k[i]->t); bput(&q, ")", 1); WN qw = { q.p, (int)q.n, 0, -1, 0 };
            if (dbg_eval_in(f, &qw, &pa, &pt)) { size_t p0 = f->pre.n; int c0 = f->closes; dbg_bind(f, e->k[1], lo + k, T_INT); dbg_bind(f, e->k[4], pa, pt);
                char *ps = dbg_val(pa, pt); dbg_out(ind + 2, "step %.*s=%lld from %.*s = %s", e->k[1]->n, e->k[1]->t, (long long)(lo + k), e->k[4]->n, e->k[4]->t, ps); free(ps);
                if (w) { i64 cv; int ct; if (dbg_eval_in(f, e->k[6], &cv, &ct)) { char *cs = dbg_src(e->k[6]); dbg_out(ind + 2, "while %s: %s", cs, cv ? "true" : "false, so the loop stops"); free(cs); } }
                dbg_walk(e->k[e->nk - 1], f, ind + 2, depth); f->pre.n = p0; f->closes = c0; } free(q.p); }
        free(t.p); }
    if (stop >= 0) { char *cs = dbg_src(e->k[6]); dbg_out(ind + 1, "%.*s=%lld: %s is false: the loop stops", e->k[1]->n, e->k[1]->t, (long long)(lo + stop), cs); free(cs); }
}
static void dbg_case(WN *e, Frame *f, int ind, int depth) { /* (case S e (V (xs) body)...): the arm taken, its binders bound */
    if (e->nk < 4) { dbg_kids(e, f, ind, depth, 1); return; } dbg_walk(e->k[2], f, ind, depth);
    i64 v; int ty; if (!dbg_eval_in(f, e->k[2], &v, &ty) || tkind[ty] != 3 || !defs[telem[ty]]->nv) { dbg_kids(e, f, ind, depth, 3); return; }
    Def *S = defs[telem[ty]]; i64 tag = ((i64 *)v)[1]; const char *vn = sym_name[S->vname[tag]]; WN *arm = 0;
    for (int i = 3; i < e->nk; i++) { WN *a = e->k[i]; if (a->nk == 3 && a->k[0]->n == (int)strlen(vn) && !memcmp(a->k[0]->t, vn, a->k[0]->n)) arm = a; }
    char *s = dbg_src(e->k[2]), *vs = dbg_val(v, ty); dbg_out(ind, "case %s = %s: arm %s", s, vs, vn); free(s); free(vs); if (!arm) return;
    size_t p0 = f->pre.n; int c0 = f->closes;
    for (int b = 0; b < arm->k[1]->nk && b < S->vnf[tag]; b++) { WN *nm = arm->k[1]->k[b]; dbg_bind(f, nm, ((i64 *)v)[2 + b], S->vfty[tag][b]); char *bs = dbg_val(((i64 *)v)[2 + b], S->vfty[tag][b]); dbg_out(ind + 1, "%.*s = %s", nm->n, nm->t, bs); free(bs); }
    dbg_walk(arm->k[2], f, ind + 1, depth); f->pre.n = p0; f->closes = c0;
}
static void dbg_walk(WN *e, Frame *f, int ind, int depth) {
    if (!e->nk || dbg_lines > dbg_max) return; i64 v; int ty; f->at = e;
    if (e->head < 0) { dbg_kids(e, f, ind, depth, 0); return; }
    const char *h = sym_name[e->head];
    if ((!strcmp(h, "let") && e->nk == 4) || (!strcmp(h, "lets") && e->nk >= 4 && e->nk % 2 == 0) || (!strcmp(h, "chain") && e->nk >= 4)) {
        int ch = !strcmp(h, "chain"), nb = ch ? e->nk - 3 : (e->nk - 2) / 2; size_t p0 = f->pre.n; int c0 = f->closes;
        for (int i = 0; i < nb; i++) { WN *nm = ch ? e->k[1] : e->k[1 + 2 * i], *ex = ch ? e->k[2 + i] : e->k[2 + 2 * i]; dbg_walk(ex, f, ind, depth);
            if (!dbg_eval_in(f, ex, &v, &ty)) { char *s = dbg_src(ex); dbg_out(ind, "%.*s = %s (cannot be evaluated here)", nm->n, nm->t, s); free(s); f->pre.n = p0; f->closes = c0; return; }
            char *vs = dbg_val(v, ty); dbg_out(ind, "%.*s = %s", nm->n, nm->t, vs); free(vs); dbg_bind(f, nm, v, ty); }
        dbg_walk(e->k[e->nk - 1], f, ind, depth); f->pre.n = p0; f->closes = c0; return; }
    if (!strcmp(h, "if") && e->nk >= 4 && e->nk % 2 == 0) { /* (if c1 e1 c2 e2 ... else): each condition until one holds */
        for (int i = 1; i + 2 < e->nk; i += 2) { dbg_walk(e->k[i], f, ind, depth); if (!dbg_eval_in(f, e->k[i], &v, &ty)) return; char *s = dbg_src(e->k[i]);
            dbg_out(ind, "if %s: %s", s, v ? "then" : "else"); free(s); if (v) { dbg_walk(e->k[i + 1], f, ind + 1, depth); return; } }
        dbg_walk(e->k[e->nk - 1], f, ind + 1, depth); return; }
    if ((!strcmp(h, "and") || !strcmp(h, "or")) && e->nk >= 3) { int a = h[0] == 'a';
        for (int i = 1; i < e->nk - 1; i++) { dbg_walk(e->k[i], f, ind, depth); if (!dbg_eval_in(f, e->k[i], &v, &ty)) return;
            if (a ? !v : v) { char *s = dbg_src(e->k[i]); dbg_out(ind, "%s: %s is %s, so the rest is not evaluated", h, s, v ? "true" : "false"); free(s); return; } }
        dbg_walk(e->k[e->nk - 1], f, ind, depth); return; }
    if (!strcmp(h, "for") || !strcmp(h, "while")) { dbg_loop(e, f, ind, depth); return; }
    if (!strcmp(h, "case")) { dbg_case(e, f, ind, depth); return; }
    if (!strcmp(h, "arr") || !strcmp(h, "bytes") || !strcmp(h, "flat")) { if (e->nk > 1) dbg_walk(e->k[1], f, ind, depth); return; } /* the element body needs its index */
    if (!strcmp(h, "db-fold") || !strcmp(h, "zero") || !strcmp(h, "test") || !strcmp(h, "def")) return;
    if (!strcmp(h, "new") || !strcmp(h, "with") || !strcmp(h, ".")) { dbg_kids(e, f, ind, depth, 2); return; }
    if (!strcmp(h, "make")) { dbg_kids(e, f, ind, depth, 3); return; }
    if (!strncmp(h, "%dbg", 4)) return; /* a value this session already has */
    Def *d = defs[e->head]; if (d && d->kind == D_FN && !d->native && d->src && d->np == e->nk - 1 && e->nk <= 7) { dbg_call(e, f, ind, depth, d); return; }
    dbg_kids(e, f, ind, depth, 1);
}
static void dbg_run_at(const char *text, size_t tn, const char *path, int line0, const char *name) {
    WN *w; { const char *srp = rp, *srend = rend; rp = text; rend = text + tn; w = why_tree(readx()); rp = srp; rend = srend; }
    Frame f = { { 0 }, 0 }; bput(&f.pre, "", 0); i64 v; int ty; char *s = dbg_src(w); f.src = text; f.path = path; f.line0 = line0; f.name = name; f.at = w; dbg_nstk = 0; dbg_stk[dbg_nstk++] = &f;
    if (!dbg_eval_in(&f, w, &v, &ty)) die("debug: %s does not compile: %s", s, die_msg);
    Def *d = w->head >= 0 ? defs[w->head] : 0; if (d && d->kind == D_FN && !d->native && d->src) { free(s); dbg_walk(w, &f, 0, 0); return; } /* a call prints its own line */
    char *vs = dbg_val(v, ty); if (dbg_dap) dbg_out(0, "%s => %s", s, vs); else printf("%s => %s\n", s, vs); free(s); free(vs); dbg_walk(w, &f, 1, 0);
}
static void dbg_run(const char *text) { dbg_run_at(text, strlen(text), 0, 1, "expression"); }
static void dbg_run_test(int s) { /* a test's body, read where it sits in its definition so steps have lines */
    Def *d = defs[s]; const char *b = d->src ? strstr(d->src, test_src[s]) : 0; if (!b) { dbg_run(test_src[s]); return; }
    int l = d->line; for (const char *c = d->src; c < b; c++) l += *c == '\n';
    dbg_run_at(b, strlen(test_src[s]), def_file && def_file[s] && ld_paths ? ld_paths[def_file[s] - 1] : 0, l, sym_name[s]); }
static char *dbg_replay_expr(const char *replay, const char *dbdir) { /* the entry applied to a recorded input, as text */
    size_t n; char *s = read_file(replay, &n); char ent[256], ty[256]; int ix, k = 0;
        int ver = n > 13 && !memcmp(s, "pure-record 2", 13) ? 2 : 1; unsigned long long seq = 0;
        { int nl = 0; for (size_t q = 0; q < n && nl < 3 + ver; q++) if (s[q] == '\n') { nl++; k = q + 1; } if (nl < 3 + ver) k = 0; } /* not sscanf: a "\n" there would also eat value bytes that look like spaces */
        char sq[32] = "none"; int got = sscanf(s + 14, "%255[^\n]\n%d\n%255[^\n]\n%31[^\n]", ent, &ix, ty, sq); int hasdb = ver == 2 && strcmp(sq, "none"); seq = strtoull(sq, 0, 10);
        if (got < 3 || !k || memcmp(s, "pure-record ", 12)) die("replay: %s is not a recording (pure serve/run --record DIR)", replay);
        Def *e = defs[intern(ent, strlen(ent))]; if (!e || e->kind != D_FN || ix >= e->np) die("replay: the program has no entry %s taking that input", ent);
        char now[256]; dbg_tystr(now, sizeof now, e->pty[ix]); if (strcmp(now, ty)) die("replay: %s's input was %s when recorded and is %s now", ent, ty, now);
        int dbc = -1; if (dbdir && hasdb && !seq) dbc = dbg_const(0, T_DB); /* version 0: the empty database */ else if (dbdir && hasdb) { i64 root = dbstore_open(dbdir, 0, 0, seq, 1); if ((u64)dbs->seq != seq) die("replay: %s holds version %llu, not %llu (a version compaction dropped: restore a backup)", dbdir, (unsigned long long)dbs->seq, seq); dbc = dbg_const(root, T_DB); }
        if (dbdir && !hasdb) die("replay: the recording read no database");
        dbg_p = (u8 *)s + k; dbg_e = (u8 *)s + n; i64 v = dbg_de(e->pty[ix], 0); int c = dbg_const(v, e->pty[ix]);
        Buf b = { 0 }; bprintf(&b, "(%s", ent); for (int i = 0; i < e->np; i++) { char t[256]; dbg_tystr(t, sizeof t, e->pty[i]);
            if (i == ix) bprintf(&b, " (%s)", sym_name[c]); else if (e->pty[i] == T_DB && dbc >= 0) bprintf(&b, " (%s)", sym_name[dbc]); else if (e->pty[i] == T_DB) bprintf(&b, " (db-empty)"); else bprintf(&b, " (zero %s)", t); } bput(&b, ")", 1);
        if (dbc >= 0) printf("(replaying %s on %s at version %llu, the version it read)\n", ent, dbdir, seq);
        else if (e->np > 1) printf("(replaying %s: %s)\n", ent, hasdb ? "give --db DIR to replay on the database version it read; the database is empty here" : "the other arguments are empty");
        return b.p; }
/* pure debug FILES (EXPR | --test NAME | --replay FILE) [--depth N] [--loops N] [--max N] */
static int dbg_main(int argc, char **argv) {
    const char *expr = 0, *test = 0, *replay = 0, *dbdir = 0;
    for (int i = 3; i < argc; i++) { if (!strcmp(argv[i], "--depth") && i + 1 < argc) dbg_depth = atoi(argv[++i]); else if (!strcmp(argv[i], "--loops") && i + 1 < argc) dbg_loops = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--iter") && i + 1 < argc) dbg_iter = atoi(argv[++i]); else if (!strcmp(argv[i], "--max") && i + 1 < argc) dbg_max = atoi(argv[++i]); else if (!strcmp(argv[i], "--test") && i + 1 < argc) test = argv[++i]; else if (!strcmp(argv[i], "--replay") && i + 1 < argc) replay = argv[++i]; else if (!strcmp(argv[i], "--db") && i + 1 < argc) dbdir = argv[++i]; else expr = argv[i]; }
    if (!!expr + !!test + !!replay != 1) die("usage: pure debug FILES (EXPR | --test NAME | --replay FILE) [--depth N] [--loops N] [--iter K] [--max N]");
    double tc; compile_all(1, &tc); arena_reset(); /* never reset again: values computed earlier stay valid */
    if (test) { int s = intern(test, strlen(test)); if (!defs[s] || defs[s]->kind != D_TEST || !test_src || !test_src[s]) die("debug: no test %s", test);
        dbg_run_test(s); i64 v; int ty; Frame f = { { 0 }, 0 }; bput(&f.pre, "", 0); WN w = { test_src[s], (int)strlen(test_src[s]), 0, -1, 0 };
        if (dbg_eval_in(&f, &w, &v, &ty) && !v) { printf("test %s FAILS. Why:\n", test); why_ind = ""; test_why(s); } else printf("test %s passes\n", test); return 0; }
    if (replay) { dbg_run(dbg_replay_expr(replay, dbdir)); return 0; }
    dbg_run(expr); return 0;
}
