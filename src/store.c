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
/* does a call path lead from `from` to `target`?  epoch marks keep this O(reached), not O(symbols) */
static u32 *rc_mark, rc_epoch; static int *rc_stack;
static int reaches(int from, int target) {
    if (!rc_mark) { rc_mark = xcalloc(MAXSYM, 4); rc_stack = xmalloc(MAXSYM * sizeof(int)); }
    if (++rc_epoch == 0) { memset(rc_mark, 0, MAXSYM * 4); rc_epoch = 1; }
    int sp = 0; rc_stack[sp++] = from; rc_mark[from] = rc_epoch;
    while (sp) { int s = rc_stack[--sp]; if (s == target) return 1; Def *d = defs[s]; if (!d) continue;
        for (int i = 0; i < d->ncallees; i++) { int c = d->callees[i]; if (rc_mark[c] != rc_epoch) { rc_mark[c] = rc_epoch; rc_stack[sp++] = c; } } }
    return 0;
}
static char **ld_paths; static int ld_n; static H *ld_fh; static struct stat *ld_st;
static const char *err; static int err_line; static int err_sym = -1; /* put_group: the definition whose check failed */
static int check_calls(Node *e) {
    if (e->k == K_CALL) { Def *c = defs[e->a];
        static char eb[512];
        if (e->line) err_line = e->line;
        Generic *gt = c ? 0 : gen_find(sym_name[e->a], strlen(sym_name[e->a]));
        if (gt) { /* a template is not a function: the call names an instance, with every type spelled (no inference) */
            Buf p = { 0 }; for (int i = 0; i < gt->np; i++) bprintf(&p, "%s%s", i ? "," : "", sym_name[gt->par[i]]);
            snprintf(eb, sizeof eb, "call to %s, a generic template (%s): call an instance with each type spelled, as in (%s<%s> ...) where %s is int, bytes, [X] or a record or sum (docs/generics.md)",
                sym_name[e->a], p.p, sym_name[e->a], p.p, gt->np > 1 ? "each" : p.p); free(p.p); err = eb; return 0; }
        if (!c) { const char *w = word_hint(sym_name[e->a]); char nr[300]; int k = near_defs(sym_name[e->a], -1, nr, sizeof nr);
            snprintf(eb, sizeof eb, "call to undefined function %s%s%s%s", sym_name[e->a], k ? " (did you mean " : w ? ": " : " (is the file that defines it loaded? list it on the command line, or in an example's ; load: line)", k ? nr : w ? w : "", k ? "?)" : ""); err = eb; return 0; }
        if (c->kind != D_FN) { err = c->kind == D_REC ? "call to a record; construct with (new R ...)" : c->kind == D_CONTRACT ? "a contract is not called: return it from a flow step (docs/effects.md)" : "call to a test or proof"; return 0; }
        if (c->np == 6 || e->n == 6) { /* count a wide def's NAME%args record (table.c, wide_def) as the parameters it carries */
            char nb[512]; snprintf(nb, sizeof nb, "%s%%args", sym_name[e->a]); int R = intern(nb, strlen(nb)), want = c->np, given = e->n;
            if (c->np == 6 && defs[R] && defs[R]->kind == D_REC && tkind[c->pty[5]] == 3 && telem[c->pty[5]] == R) want = 5 + defs[R]->nf;
            if (e->n == 6 && e->kid[5]->k == K_NEW && e->kid[5]->a == R) given = 5 + e->kid[5]->n;
            if (want != given) { snprintf(eb, sizeof eb, "arity mismatch: %s takes %d arguments, given %d", sym_name[e->a], want, given); err = eb; return 0; } }
        if (c->np != e->n) { snprintf(eb, sizeof eb, "arity mismatch: %s takes %d arguments, given %d", sym_name[e->a], c->np, e->n); err = eb; return 0; } }
    if (e->k == K_NEW || e->k == K_FIELD) { Def *r = defs[e->a]; if (e->line) err_line = e->line;
        if (!r || r->kind != D_REC) { static char rb[256]; snprintf(rb, sizeof rb, "unknown record or sum %s", sym_name[e->a]); err = rb; return 0; }
        if (e->k == K_NEW && !r->nv && r->nf != e->n) { static char nb[512]; int m = snprintf(nb, sizeof nb, "(new %s ...) takes %d values, one per field in order (", sym_name[e->a], r->nf);
            for (int i = 0; i < r->nf && m < (int)sizeof nb - 80; i++) m += snprintf(nb + m, sizeof nb - m, "%s%s", i ? " " : "", sym_name[r->fname[i]]);
            snprintf(nb + m, sizeof nb - m, "), given %d; to change a few fields of an existing one, (with %s r (field value) ...)", e->n, sym_name[e->a]); err = nb; return 0; } }
    for (int i = 0; i < e->n; i++) if (e->kid[i] && !check_calls(e->kid[i])) return 0;
    return 1;
}
static int check_def(Def *d) { err_line = d->line; if (d->fix) return 1; if (d->body && !check_calls(d->body)) return 0; if (!typecheck(d)) { err = terr; if (tc_line) err_line = tc_line; return 0; } return 1; }
static void invalidate_merkle(int s) { Def *d = defs[s]; if (!d || d->mk_state == 0) return; d->mk_state = 0; d->smt_state = 0; d->sum_state = 0; /* a summary is proved again for the new closure */ for (int i = 0; i < nrdeps[s]; i++) invalidate_merkle(rdeps[s][i]); }
/* install d (replacing any previous version), atomically: returns 0 and leaves the store unchanged on error */
static int put_def(Def *d, int check) {
    Def *old = defs[d->sym];
    if (old && old->native) { err = "a primitive cannot be redefined"; return 0; }
    if (check) {
        defs[d->sym] = d;
        int ok = check_def(d);
        /* callers only need rechecking (and type restoring on rejection) if d's signature changed; a record's
         * users always do, since the check also resolves their field offsets */
        int sig = old && (old->kind != d->kind || old->np != d->np || old->rty != d->rty || d->kind == D_REC); for (int i = 0; old && !sig && i < d->np; i++) sig = old->pty[i] != d->pty[i];
        if (ok && sig) for (int i = 0; ok && i < nrdeps[d->sym]; i++) ok = check_def(defs[rdeps[d->sym][i]]);
        if (ok && (d->kind == D_FN || d->kind == D_REC)) for (int i = 0; ok && i < d->ncallees; i++) if (reaches(d->callees[i], d->sym)) { ok = 0; err = d->kind == D_REC ? "records may not contain themselves" : "recursion is not allowed"; }
        if (!ok) { defs[d->sym] = old; if (sig) for (int i = 0; i < nrdeps[d->sym]; i++) typecheck(defs[rdeps[d->sym][i]]); return 0; } /* restore callers' node types */
    }
    /* callers' Merkle hashes and solver definitions name old's hash; drop them (old itself is kept as d->prev) */
    if (old) { for (int i = 0; i < old->ncallees; i++) del_rdep(old->callees[i], d->sym); for (int i = 0; i < nrdeps[d->sym]; i++) invalidate_merkle(rdeps[d->sym][i]); d->prev = old; }
    else { if (nall == capall) { capall = capall ? capall * 2 : 1024; all_syms = realloc(all_syms, capall * sizeof(int)); } all_syms[nall++] = d->sym; }
    defs[d->sym] = d; d->mk_state = 0;
    for (int i = 0; i < d->ncallees; i++) add_rdep(d->callees[i], d->sym);
    if ((old ? old->sumof : 0) != d->sumof) { /* which functions are summarised changed: every solver definition may call through differently */
        if (old && old->sumof) { int f = old->sumof - 1; for (int i = 0; i < nsums_of[f]; i++) if (sums_of[f][i] == d->sym) { sums_of[f][i] = sums_of[f][--nsums_of[f]]; break; } }
        if (d->sumof) { int f = d->sumof - 1; sums_of[f] = realloc(sums_of[f], (nsums_of[f] + 1) * sizeof(int)); sums_of[f][nsums_of[f]++] = d->sym; }
        smt_epoch++; for (int i = 0; i < nall; i++) if (defs[all_syms[i]]) defs[all_syms[i]]->smt_state = 0; }
    inl_replaced(d, old); /* inliner sizes and expansion hashes read other definitions' bodies */
    return 1;
}
/* install several definitions as one edit (what a (table ...) form expands to): all or none.  They may refer
 * to each other in any order, so all are put in place first and then checked together, with every existing
 * user of any of them; on any error the previous definitions go back (and users' node types are restored by
 * checking them again), so the store is as it was.  Only then is each installed by put_def without a check. */
static int put_group(Def **ds, int n) {
    Def **old = xmalloc(n * sizeof(Def *)); int ok = 1;
    for (int i = 0; i < n; i++) { old[i] = defs[ds[i]->sym];
        for (int j = 0; j < i; j++) if (ds[j]->sym == ds[i]->sym) { err = "a definition appears twice in one edit"; ok = 0; }
        if (old[i] && old[i]->native) { err = "a primitive cannot be redefined"; ok = 0; }
        if (old[i] && old[i]->kind != ds[i]->kind) { err = "an edit cannot change a definition's kind"; ok = 0; } }
    if (!ok) { free(old); return 0; }
    for (int i = 0; i < n; i++) defs[ds[i]->sym] = ds[i];
    u8 *in = xcalloc(MAXSYM, 1); for (int i = 0; i < n; i++) in[ds[i]->sym] = 1;
    for (int i = 0; ok && i < n; i++) if (!(ok = check_def(ds[i]))) err_sym = ds[i]->sym;
    for (int i = 0; ok && i < n; i++) for (int k = 0; ok && i < n && k < nrdeps[ds[i]->sym]; k++) { int u = rdeps[ds[i]->sym][k]; if (!in[u] && defs[u] && !(ok = check_def(defs[u]))) err_sym = u; }
    for (int i = 0; ok && i < n; i++) { Def *d = ds[i]; if (d->kind == D_FN || d->kind == D_REC) for (int c = 0; ok && c < d->ncallees; c++) if (reaches(d->callees[c], d->sym)) { ok = 0; err = d->kind == D_REC ? "records may not contain themselves" : "recursion is not allowed"; } }
    for (int i = 0; i < n; i++) defs[ds[i]->sym] = old[i];
    if (!ok) { for (int i = 0; i < n; i++) for (int k = 0; k < nrdeps[ds[i]->sym]; k++) { int u = rdeps[ds[i]->sym][k]; if (!in[u] && defs[u]) typecheck(defs[u]); } }
    else for (int i = 0; i < n; i++) put_def(ds[i], 0);
    free(in); free(old); return ok;
}
static const char *fix_dir;
static void set_fix_dir(const char *path) { static char b[4096]; const char *s = path ? strrchr(path, '/') : NULL; if (!s) { fix_dir = NULL; return; } snprintf(b, sizeof b, "%.*s", (int)(s - path), path); fix_dir = b; }
/* What pure serve --reload (src/reload.c) needs to tell what a saved file changed: the file that defined each
 * definition, and the text of each top-level form that expands (table, codec, migration, cached) with the
 * definitions it expanded to, since those forms register state outside the store and load only once. */
static int ld_fi = -1, ld_depth; /* def_file (types.c): file index + 1; 0: not from a file */
static int trap_where(u64 pc, char *b, int n) { /* in a signal handler: no allocation */
    for (int s = 0; s < nsym; s++) { Def *d = defs[s]; if (!d) continue;
        for (int t = 0; t < 2; t++) if (d->code[t] && pc >= (u64)d->code[t] && pc < (u64)d->code[t] + d->codelen[t]) {
            int f = def_file ? def_file[s] : 0;
            if (f && ld_paths) return snprintf(b, n, " in %s (%s:%d)", sym_name[s], ld_paths[f - 1], d->line);
            return snprintf(b, n, " in %s", sym_name[s]); } }
    return snprintf(b, n, " in a primitive");
}
/* Where each top-level form of each file sits in the text that is loaded, and what it made: a definition (its symbol),
 * a template (-1), or an expanding form (-2 - its ld_forms index).  A reload diffs the saved text against this one and
 * parses only the forms in the bytes that changed (src/reload.c): a form with the same text makes the same definition. */
typedef struct { u32 off, n; int sym; } LdIx; typedef struct { const char *t; size_t n; LdIx *f; int nf, cap; } LdFile; static LdFile *ld_file;
static void ldf_add(LdFile *L, u32 off, u32 n, int sym) { if (L->nf == L->cap) { L->cap = L->cap ? 2 * L->cap : 64; L->f = realloc(L->f, L->cap * sizeof *L->f); if (!L->f) die("oom"); } L->f[L->nf++] = (LdIx){ off, n, sym }; }
typedef struct { int fi; const char *s; size_t n; int *syms, nsyms, seen; } LdForm; static LdForm *ld_forms; static int ld_nforms, ld_capforms;
static void ld_note(int fi, const char *s, size_t n, const int *syms, int ns) {
    if (ld_nforms == ld_capforms) { ld_capforms = ld_capforms ? 2 * ld_capforms : 16; ld_forms = realloc(ld_forms, ld_capforms * sizeof *ld_forms); }
    LdForm *f = &ld_forms[ld_nforms++]; f->fi = fi; f->s = s; f->n = n; f->nsyms = ns; f->seen = 0; f->syms = xmalloc((ns + 1) * sizeof(int)); memcpy(f->syms, syms, ns * sizeof(int));
}
static void mod_check(int fi, int sym);
static void load_forms(const char *text, size_t n, const char *path) {
    set_fix_dir(path); rp = text; rend = text + n;
    const char *o_base = rl_base, *o_end = rl_end, *o_ptr = rl_ptr, *o_path = rl_path; int o_line = rl_line;
    if (path && !ld_depth) { rl_base = rl_ptr = text; rl_end = text + n; rl_line = 1; rl_path = path; } /* a table's expansion keeps its form's line (rl_fixed) */
    const char *o_lo = rd_lo, *o_hi = rd_hi; if (path && !ld_depth) rd_lo = text, rd_hi = text + n;
    for (;;) { skipws(); if (rp >= rend) break; const char *s0 = rp; SX *x = readx(); size_t sn = rp - s0;
        if (gen_is(x)) { gen_register(x); if (!ld_depth && ld_fi >= 0 && ld_file) ldf_add(&ld_file[ld_fi], s0 - text, sn, -1); continue; } /* a template: instances load when a form names them (src/generic.c) */
        if (gen_pending(x, path)) { rp = s0; x = readx(); } /* instances loaded first; their reading dropped this form's tree */
        { Buf g = { 0 }; int a = nall; if (expand_form(x, &g)) { /* a table or migration: load the definitions it expands to */
            if (getenv("PURE_SHOW_TABLES")) fputs(g.p, stderr);
            const char *srp = rp, *srend = rend; int ofix = rl_fixed; if (!rl_fixed) rl_fixed = x->line; ld_depth++; load_forms(g.p, g.n, path); ld_depth--; rl_fixed = ofix; rp = srp; rend = srend;
            if (!ld_depth) for (int k = a; k < nall; k++) { diag_line = x->line; mod_check(ld_fi, all_syms[k]); }
            if (!ld_depth && ld_fi >= 0) { ld_note(ld_fi, s0, sn, all_syms + a, nall - a); if (ld_file) ldf_add(&ld_file[ld_fi], s0 - text, sn, -2 - (ld_nforms - 1)); }
            continue; } } /* g.p stays: defs point into it */
        Def *d = parse_def(x);
        if (path && defs[d->sym] && defs[d->sym]->native) { diag_line = d->line; die("%s is a primitive (docs/design.md): choose another name, or give yours a prefix (app.%s)", sym_name[d->sym], sym_name[d->sym]); }
        if (path && defs[d->sym]) { diag_line = d->line; die("%s is already defined%s%s (names are global across the files loaded)", sym_name[d->sym],
            def_file && def_file[d->sym] && ld_paths ? " in " : "", def_file && def_file[d->sym] && ld_paths ? ld_paths[def_file[d->sym] - 1] : ""); }
        if (!ld_depth) { diag_line = d->line; mod_check(ld_fi, d->sym); }
        if (!put_def(d, 0)) { diag_line = err_line; die("%s: %s", sym_name[d->sym], err); }
        if (def_file && ld_fi >= 0) def_file[d->sym] = ld_fi + 1;
        if (!ld_depth && ld_fi >= 0 && ld_file) ldf_add(&ld_file[ld_fi], s0 - text, sn, d->sym); }
    if (path && !ld_depth) { rl_base = o_base; rl_end = o_end; rl_ptr = o_ptr; rl_line = o_line; rl_path = o_path; } rd_lo = o_lo; rd_hi = o_hi;
}
/* Merkle hashes are only needed by the solver (definition names, proof caches), so they are computed
 * lazily by merkle(); load only has to reject cycles, which merkle() used to find.  Colour DFS over the
 * dependency graph, iterative so a long call chain cannot overflow the stack. */
static void load_acyclic(void) {
    u8 *col = xcalloc(MAXSYM, 1); int *st = xmalloc(2 * MAXSYM * sizeof(int));
    for (int i = 0; i < nall; i++) { int r = all_syms[i]; if (col[r]) continue; int sp = 0; st[0] = r; st[1] = 0; sp = 1; col[r] = 1;
        while (sp) { int s = st[2 * sp - 2], *k = &st[2 * sp - 1]; Def *d = defs[s];
            if (d && *k < d->ncallees) { int c = d->callees[(*k)++];
                if (col[c] == 1) { if (def_file && def_file[c] && ld_paths && defs[c]) { rl_path = ld_paths[def_file[c] - 1]; diag_line = defs[c]->line; }
                    die("recursion through %s (Pure has no recursion: every program terminates; use a bounded for/while loop)", sym_name[c]); }
                if (!col[c]) { col[c] = 1; st[2 * sp] = c; st[2 * sp + 1] = 0; sp++; } }
            else { col[s] = 2; sp--; } } }
    free(col); free(st);
}
static void load_finish(void) {
    for (int i = 0; i < nall; i++) { Def *d = defs[all_syms[i]]; if (!check_def(d)) {
        if (def_file && def_file[d->sym] && ld_paths) { rl_path = ld_paths[def_file[d->sym] - 1]; diag_line = err_line; } die("%s: %s", sym_name[d->sym], err); } }
    rl_path = NULL; diag_line = 0;
    load_acyclic();
}
/* reloads replace definitions in place (bench/scale.c re-reads the whole program into the live store) */
static void load_text(const char *text, size_t n) { load_forms(text, n, NULL); load_finish(); }
static char *(*read_file_hook)(const char *path, size_t *n); /* src/lsp.c: an editor's unsaved text */
static char *read_file(const char *path, size_t *n) {
    if (read_file_hook) { char *s = read_file_hook(path, n); if (s) return s; }
    FILE *f = fopen(path, "rb"); if (!f) die("cannot open %s", path); fseek(f, 0, SEEK_END); *n = ftell(f); fseek(f, 0, SEEK_SET);
    char *s = xmalloc(*n + 1); if (fread(s, 1, *n, f) != *n) die("read"); s[*n] = 0; fclose(f); return s;
}
/* Several files load into one flat store.  Names are global and calls resolve by name, so a definition's
 * shallow hash, Merkle hash, code key and traces are the same whichever file it came from and in whatever
 * order the files are given; a file is only a way to ship definitions.  Hence no (use "path") form: it
 * would make a definition's meaning depend on the file system at load time.  The only rule is that a
 * name is defined once across all the files, checked here, so no file silently replaces another's code. */
/* the app version: a hash over the content hashes of the files, in the order given (what `pure version FILES`
 * prints and pure serve reports); the files' names, times and anything else on disk play no part */
static H files_version(const H *fh, int n) { return hbytes(fh, (size_t)n * sizeof(H)); }
static void hex_h(H h, char *o) { snprintf(o, 33, "%016llx%016llx", (unsigned long long)h.a, (unsigned long long)h.b); }
/* (module P) as a file's first form: in that file a name written .x means P.x, wherever a name goes (a definition, a
 * call, a type, a generic argument after < or ,), and every top-level definition must be in P.  It is spelling only:
 * the text is rewritten once as it is read, before anything parses it, so the store, hashes, code and traces are
 * exactly those of the file written out with P. in full, and no name's meaning depends on load order or on the file
 * system.  Strings and comments are left alone; the (module P) form becomes spaces, so lines stay where they were. */
static char **ld_mod; /* per file: its module prefix "P." or 0 */
static int mod_sym(u8 c) { return c > ' ' && c != '(' && c != ')' && c != ';' && c != '"' && c != 127; }
static char *mod_rewrite(char *t, size_t *n, char **mod) {
    size_t i = 0; *mod = 0;
    for (;;) { while (i < *n && (t[i] == ' ' || t[i] == '\n' || t[i] == '\t' || t[i] == '\r')) i++; if (i < *n && t[i] == ';') { while (i < *n && t[i] != '\n') i++; continue; } break; }
    if (*n - i < 9 || memcmp(t + i, "(module", 7) || mod_sym((u8)t[i + 7])) return t;
    size_t a = i + 7; while (a < *n && (t[a] == ' ' || t[a] == '\t')) a++; size_t b = a; while (b < *n && mod_sym((u8)t[b])) b++;
    size_t e = b; while (e < *n && (t[e] == ' ' || t[e] == '\t')) e++;
    if (b == a || e >= *n || t[e] != ')' || t[a] == '.' || t[b - 1] == '.') { diag_line = 0; die("(module P) takes one name, without a leading or trailing dot"); }
    char *P = xmalloc(b - a + 2); memcpy(P, t + a, b - a); P[b - a] = '.'; P[b - a + 1] = 0; *mod = P; size_t pl = b - a;
    for (size_t k = i; k <= e; k++) t[k] = ' ';
    Buf o = { 0 }; size_t last = 0; int str = 0;
    for (size_t k = 0; k < *n; k++) { char c = t[k];
        if (str) { if (c == '\\') k++; else if (c == '"') str = 0; continue; }
        if (c == '"') { str = 1; continue; } if (c == ';') { while (k < *n && t[k] != '\n') k++; continue; }
        if (c != '.' || k + 1 >= *n || !mod_sym((u8)t[k + 1]) || t[k + 1] == '.' || (t[k + 1] >= '0' && t[k + 1] <= '9')) continue;
        char p = k ? t[k - 1] : ' '; if (mod_sym((u8)p) && p != '<' && p != ',') continue; /* only at the start of a name */
        bput(&o, t + last, k - last); bput(&o, P, pl); last = k; } /* the dot stays: .x becomes P.x */
    bput(&o, t + last, *n - last); bput(&o, "", 1); free(t); *n = o.n - 1; return o.p;
}
static void mod_check(int fi, int sym) { /* a module file defines only names in its module */
    if (!ld_mod || fi < 0 || !ld_mod[fi] || !strncmp(sym_name[sym], ld_mod[fi], strlen(ld_mod[fi]))) return;
    die("%s: a file in (module %.*s) defines only names in it: write .%s", sym_name[sym], (int)strlen(ld_mod[fi]) - 1, ld_mod[fi], sym_name[sym]);
}
static void load_files(char **paths, int nfiles) {
    ld_paths = paths; ld_n = nfiles; ld_fh = xcalloc(nfiles, sizeof(H)); ld_st = xcalloc(nfiles, sizeof(struct stat)); if (!def_file) def_file = xcalloc(MAXSYM, sizeof *def_file);
    if (nfiles > 65534) die("at most 65534 files"); ld_file = xcalloc(nfiles, sizeof *ld_file); ld_mod = xcalloc(nfiles, sizeof *ld_mod);
    for (int i = 0; i < nfiles; i++) { size_t n; stat(paths[i], &ld_st[i]); /* before the read: a save after it shows as a later change */
        char *src = read_file(paths[i], &n); ld_fh[i] = hbytes(src, n); ld_fi = i; src = mod_rewrite(src, &n, &ld_mod[i]); ld_file[i].t = src; ld_file[i].n = n; load_forms(src, n, paths[i]); ld_fi = -1; }
    load_finish();
}

