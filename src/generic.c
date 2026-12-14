/* ------------------------------------------------------------ generics (docs/generics.md)
 * (generic (T ...) FORM) declares a template: FORM is a def, rec or sum whose text mentions the type parameters.
 * An instance is named by a symbol NAME<A,...> anywhere a name may appear (a call, a type, new, ., make, case), with
 * each argument int, bytes, db, [X] for (arr X), or a record or sum name (itself possibly an instance).  Loading a form
 * first instantiates every instance it names that does not exist yet: the template's text with each parameter
 * replaced and the name replaced by the instance name, loaded as ordinary definitions (as a table's expansion is).
 * So instances are monomorphic definitions like any other: codegen, the type check, proofs, hashing, traces and
 * selection see nothing new, and an instance's name fixes its text, so equal names are equal definitions. */
typedef struct { int sym, np; int par[8]; char *text; size_t n; } Generic;
static Generic *gen_t; static int gen_n, gen_cap;
static void load_forms(const char *text, size_t n, const char *path); static int ld_depth;
static Generic *gen_find(const char *s, size_t n) { for (int i = 0; i < gen_n; i++) { const char *g = sym_name[gen_t[i].sym]; if (strlen(g) == n && !memcmp(g, s, n)) return &gen_t[i]; } return NULL; }
static int gen_is(SX *f) { return f->k == 2 && f->n == 3 && f->kid[0]->k == 1 && !strcmp(sym_name[f->kid[0]->sym], "generic"); }
static int gen_editing; /* a session or reload replaces a template (gen_reinstance) */
static void gen_register(SX *f) {
    SX *ps = f->kid[1], *b = f->kid[2];
    if (ps->k != 2 || !ps->n || ps->n > 8) die("(generic (T ...) FORM): one to eight type parameters");
    if (b->k != 2 || b->n < 3 || b->kid[0]->k != 1 || b->kid[1]->k != 1) die("(generic (T ...) FORM): FORM is a def, rec or sum");
    const char *h = sym_name[b->kid[0]->sym]; if (strcmp(h, "def") && strcmp(h, "rec") && strcmp(h, "sum")) die("(generic (T ...) FORM): FORM is a def, rec or sum, not %s", h);
    if (strchr(sym_name[b->kid[1]->sym], '<')) die("a generic's name cannot contain <");
    Generic *g = gen_find(sym_name[b->kid[1]->sym], strlen(sym_name[b->kid[1]->sym]));
    if (g && !gen_editing) die("%s is already defined", sym_name[b->kid[1]->sym]); if (!g && defs[b->kid[1]->sym]) die("%s is already defined", sym_name[b->kid[1]->sym]);
    if (!g) { if (gen_n == gen_cap) gen_t = realloc(gen_t, (gen_cap = gen_cap ? 2 * gen_cap : 16) * sizeof *gen_t); g = &gen_t[gen_n++]; }
    g->sym = b->kid[1]->sym; g->np = ps->n;
    for (int i = 0; i < ps->n; i++) { if (ps->kid[i]->k != 1) die("(generic (T ...) FORM): type parameters are names"); g->par[i] = ps->kid[i]->sym; }
    g->n = b->srclen; g->text = xmalloc(g->n); memcpy(g->text, b->src, g->n);
}
/* a type argument as it is spelled inside <...> (s, n) -> its source syntax: [X] is (arr X) */
static void gen_src_type(Buf *o, const char *s, size_t n) {
    if (n >= 2 && s[0] == '[' && s[n - 1] == ']') { bput(o, "(arr ", 5); gen_src_type(o, s + 1, n - 2); bput(o, ")", 1); }
    else bput(o, s, n);
}
/* split "A,B<C,D>,[E]" at top-level commas */
static int gen_args(const char *s, size_t n, const char **a, size_t *an, int max) {
    int k = 0, d = 0; size_t st = 0;
    for (size_t i = 0; i <= n; i++) { char c = i < n ? s[i] : ','; if (c == '<' || c == '[') d++; else if (c == '>' || c == ']') d--;
        else if (c == ',' && !d) { if (k == max || i == st) return -1; a[k] = s + st; an[k] = i - st; k++; st = i + 1; } if (d < 0) return -1; }
    return d ? -1 : k;
}
/* the template's text with parameters replaced: a bare parameter token by its source syntax, a parameter inside
 * an instance name's <...> by its <...> spelling; the form's own name by the instance name */
static void gen_subst(Generic *g, const char **a, size_t *an, const char *iname, Buf *o) {
    const char *p = g->text, *e = p + g->n; int named = 0;
    while (p < e) {
        if (*p == '"') { const char *q = p + 1; while (q < e && *q != '"') q += *q == '\\' ? 2 : 1; q++; bput(o, p, q - p); p = q; continue; }
        if (*p == ';') { while (p < e && *p != '\n') p++; continue; }
        if (*p == ' ' || *p == '\n' || *p == '\t' || *p == '\r' || *p == '(' || *p == ')') { bput(o, p, 1); p++; continue; }
        const char *s = p; while (p < e && !strchr(" \n\t\r();\"", *p)) p++; size_t n = p - s;
        if (!named && n == strlen(sym_name[g->sym]) && !memcmp(s, sym_name[g->sym], n)) { named = 1; bput(o, iname, strlen(iname)); continue; }
        int hit = -1; for (int i = 0; i < g->np; i++) if (n == strlen(sym_name[g->par[i]]) && !memcmp(s, sym_name[g->par[i]], n)) hit = i;
        if (hit >= 0) { gen_src_type(o, a[hit], an[hit]); continue; }
        /* inside a symbol, replace each parameter that stands alone between <, [, ], > and , */
        for (size_t i = 0; i < n;) { size_t j = i; while (j < n && !strchr("<>[],", s[j])) j++;
            int h = -1; if (j > i) for (int k = 0; k < g->np; k++) if (j - i == strlen(sym_name[g->par[k]]) && !memcmp(s + i, sym_name[g->par[k]], j - i) && i > 0 && strchr("<[,", s[i - 1])) h = k;
            if (h >= 0) bput(o, a[h], an[h]); else bput(o, s + i, j - i);
            if (j < n) bput(o, s + j, 1); i = j + 1; }
    }
}
static int gen_depth;
static void gen_instance(int sym, const char *path, int line) {
    if (defs[sym]) return;
    const char *nm = sym_name[sym]; size_t L = strlen(nm); const char *lt = strchr(nm, '<');
    if (!lt || nm[L - 1] != '>') return; Generic *g = gen_find(nm, lt - nm); if (!g) return;
    const char *a[8]; size_t an[8]; int k = gen_args(lt + 1, L - (lt - nm) - 2, a, an, 8);
    if (k != g->np) { diag_line = line; die("%s: %s takes %d type argument%s", nm, sym_name[g->sym], g->np, g->np == 1 ? "" : "s"); }
    if (++gen_depth > 32) { diag_line = line; die("%s: generic instances nest more than 32 deep", nm); }
    Buf o = { 0 }; gen_subst(g, a, an, nm, &o); bput(&o, "\n", 1);
    if (getenv("PURE_SHOW_GENERICS")) fwrite(o.p, 1, o.n, stderr);
    const char *srp = rp, *srend = rend; int ofix = rl_fixed; if (!rl_fixed) rl_fixed = line;
    ld_depth++; load_forms(o.p, o.n, path); ld_depth--; rl_fixed = ofix; rp = srp; rend = srend; gen_depth--; /* o.p stays: defs point into it */
}
/* the instances a form names, collected before any is loaded (loading reads forms and drops this form's tree) */
static void gen_collect(SX *x, int *out, int *n, int max) {
    if (x->k == 1) { const char *s = sym_name[x->sym]; const char *lt = strchr(s, '<');
        if (lt && !defs[x->sym] && gen_find(s, lt - s)) { for (int i = 0; i < *n; i++) if (out[i] == x->sym) return; if (*n < max) out[(*n)++] = x->sym; } return; }
    if (x->k == 2) for (int i = 0; i < x->n; i++) gen_collect(x->kid[i], out, n, max);
}
static int gen_pending(SX *x, const char *path) { /* instantiate what x names; 1 if anything was loaded (x is then gone) */
    if (!gen_n) return 0; int syms[256], n = 0, line = x->line; gen_collect(x, syms, &n, 256);
    int self = x->k == 2 && x->n >= 2 && x->kid[1]->k == 1 ? x->kid[1]->sym : -1; /* an instance's own form names itself */
    int k = 0; for (int i = 0; i < n; i++) if (syms[i] != self) syms[k++] = syms[i]; n = k;
    for (int i = 0; i < n; i++) gen_instance(syms[i], path, line);
    return n > 0;
}
/* A changed template: the text of every instance that exists, from the new template, as one group of ordinary edits
 * (a session's or a reload's; all or none).  Instances stay what they were, monomorphic definitions named by their
 * arguments, so the edit is exactly the edit of those definitions and selection, proofs and inlining see nothing new. */
static int *all_syms; static int nall; /* src/store.c */
static int gen_reinstance(int tsym, Buf *o) {
    Generic *g = gen_find(sym_name[tsym], strlen(sym_name[tsym])); if (!g) return 0; size_t L = strlen(sym_name[tsym]); int k = 0;
    for (int i = 0; i < nall; i++) { int s = all_syms[i]; const char *nm = sym_name[s]; size_t n = strlen(nm);
        if (!defs[s] || n <= L + 2 || memcmp(nm, sym_name[tsym], L) || nm[L] != '<' || nm[n - 1] != '>') continue;
        const char *a[8]; size_t an[8]; if (gen_args(nm + L + 1, n - L - 2, a, an, 8) != g->np) die("%s: %s now takes %d type arguments", nm, sym_name[tsym], g->np);
        gen_subst(g, a, an, nm, o); bput(o, "\n", 1); k++; }
    return k;
}
/* (zero T): the zero value of a type, as ordinary nodes: 0, "", an empty array, a record of zeros, a sum's first variant */
static Node *zero_node(int t, int depth) {
    if (depth > 32) die("(zero T): the type nests too deeply");
    if (tkind[t] == 0) { Node *e = mk(K_INT, 0); e->v = 0; e->op = t == T_F64 ? 2 : 0; return e; }
    if (tkind[t] == 1) { Node *e = mk(K_STR, 0); e->v = 0; e->str = (u8 *)""; return e; }
    if (tkind[t] == 4) die("(zero db): use (db-empty)");
    if (tkind[t] == 2) { Node *e = mk(K_ARR, 2); e->kid[0] = zero_node(T_INT, depth + 1); e->a = cur_nloc++; e->kid[1] = zero_node(telem[t], depth + 1); return e; }
    Def *r = defs[telem[t]]; if (!r || r->kind != D_REC) die("(zero %s): define it before (zero ...) uses it", sym_name[telem[t]]);
    add_dep(r->sym);
    if (!r->nv) { Node *e = mk(K_NEW, r->nf); e->a = r->sym; for (int i = 0; i < r->nf; i++) e->kid[i] = zero_node(r->fty[i], depth + 1); return e; }
    Node *e = mk(K_NEW, 1 + r->vnf[0]); e->op = 1; e->a = r->sym; Node *tag = mk(K_INT, 0); tag->op = 1; tag->a = r->sym; tag->ix = r->vname[0]; e->kid[0] = tag;
    for (int i = 0; i < r->vnf[0]; i++) e->kid[1 + i] = zero_node(r->vfty[0][i], depth + 1); return e;
}
