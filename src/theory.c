/* ------------------------------------------------------------ structured values: datatypes, arrays, lambdas (#included by solver.c)
 * Everything above bit-vectors is eliminated before bit-blasting, so the CDCL core only ever sees QF_BV.
 *  - A datatype value is a tuple (O_TUP) [tag, every field of every constructor]; fields of the constructors
 *    it was not built with hold the sort's default, so two values are equal exactly when their tuples are.
 *    Testers compare the tag, selectors pick a slot, ite over two tuples is pushed into the slots.
 *  - An array value is a term: a lambda (O_LAM, a body over a bound variable), a constant array, a store,
 *    an ite of arrays, or a free array (O_AVAR).  A read is resolved by read-over-write: it is pushed through
 *    ite and store, substitutes the index into a lambda body (beta reduction), and becomes the element of a
 *    constant array.  A read of a free array at a closed index is a fresh variable; at check-sat every two
 *    reads of the same free array in the cone of the query get the Ackermann constraint i = j -> a[i] = a[j].
 *  - Equality of two arrays is a fresh Boolean e (extensionality).  At check-sat, not e -> a[w] != b[w] for a
 *    fresh witness w (Skolemised), and e -> a[i] = b[i] for every index i read in the cone.  Each added
 *    constraint is a consequence of the theory (or a Skolemisation), so "unsat" is sound.  "sat" is reported
 *    only when no array equality is true in the model (a false one is witnessed, so the model is a real one);
 *    otherwise the answer is "unknown".
 *  - Terms with a free parameter (define-fun) or bound variable (lambda) are kept as deferred nodes and
 *    resolved when substitution makes their operands concrete; sv_tmk re-runs these rules on every rebuild.
 * Sort ids: 0 Bool, 1..64 bit-vector widths, 65.. structured (sv_srt).  A structured term has w = 255 and
 * its sort in the high 32 bits of v. */
static int sv_sort(SV *x);
static void sv_value(Buf *o, u64 v, int w);
static u64 *sv_model; static int sv_nmodel, sv_stats;
typedef struct { int kind, sym, nc, nf, idx, elem; int *cfirst, *cnf, *csym, *fsort; } SvSrt; /* kind 1 datatype, 2 array */
static SvSrt *sv_srt; static int sv_nsrt;
#define SRT(s) (&sv_srt[(s) - 65])
static int sv_tsort(int t) { return sv_tm[t].w == 255 ? (int)(sv_tm[t].v >> 32) : sv_tm[t].w; }
static int sv_tw(int s) { return s <= 64 ? s : 255; }
static u64 sv_tv(int s) { return s <= 64 ? 0 : (u64)s << 32; }

/* interned int lists: tuple slots and sets of free bound variables (offset 0 is the empty list) */
static int *sv_l, sv_nl, sv_capl, *sv_lht, sv_lhtcap, sv_nlh;
static u64 sv_lh(const int *x, int n) { u64 h = n; for (int i = 0; i < n; i++) h = fmix(h ^ (u64)(u32)x[i] * 0x9E3779B97F4A7C15ULL); return h; }
static int sv_lput(const int *x, int n) {
    if (!sv_l) { sv_capl = 1 << 12; sv_l = xmalloc(sv_capl * sizeof(int)); sv_l[0] = 0; sv_nl = 1; }
    if (2 * (sv_nlh + 1) >= sv_lhtcap) { int oc = sv_lhtcap; int *o = sv_lht; sv_lhtcap = oc ? 2 * oc : 1 << 12; sv_lht = xcalloc(sv_lhtcap, sizeof(int));
        for (int k = 0; k < oc; k++) if (o[k]) { u64 i = sv_lh(sv_l + o[k] + 1, sv_l[o[k]]) & (sv_lhtcap - 1); while (sv_lht[i]) i = (i + 1) & (sv_lhtcap - 1); sv_lht[i] = o[k]; } free(o); }
    if (!n) return 0;
    u64 i = sv_lh(x, n) & (sv_lhtcap - 1);
    for (; sv_lht[i]; i = (i + 1) & (sv_lhtcap - 1)) { int o = sv_lht[i]; if (sv_l[o] == n && !memcmp(sv_l + o + 1, x, n * sizeof(int))) return o; }
    if (sv_nl + n + 1 > sv_capl) { while (sv_nl + n + 1 > sv_capl) sv_capl *= 2; sv_l = realloc(sv_l, sv_capl * sizeof(int)); }
    int o = sv_nl; sv_l[o] = n; memcpy(sv_l + o + 1, x, n * sizeof(int)); sv_nl += n + 1; sv_lht[i] = o; sv_nlh++; return o;
}
static int sv_fb_union(int a, int b) {
    if (!a || a == b) return b; if (!b) return a;
    int na = sv_l[a], nb = sv_l[b], *r = xmalloc((na + nb) * sizeof(int)), n = 0, i = 0, j = 0;
    while (i < na || j < nb) { int x = i < na ? sv_l[a + 1 + i] : 0x7fffffff, y = j < nb ? sv_l[b + 1 + j] : 0x7fffffff;
        if (x <= y) { r[n++] = x; i++; if (x == y) j++; } else { r[n++] = y; j++; } }
    int o = sv_lput(r, n); free(r); return o;
}
static int sv_fb_has(int s, int id) { if (!s) return 0; for (int i = 0; i < sv_l[s]; i++) if (sv_l[s + 1 + i] == id) return 1; return 0; }
static int sv_fb_del(int s, int id) {
    if (!sv_fb_has(s, id)) return s; int n = sv_l[s], *r = xmalloc(n * sizeof(int)), k = 0;
    for (int i = 0; i < n; i++) if (sv_l[s + 1 + i] != id) r[k++] = sv_l[s + 1 + i];
    int o = sv_lput(r, k); free(r); return o;
}
/* per term: the set of bound variables it mentions free (a lambda binds its own) */
static int *sv_tfb, sv_captfb;
static void sv_tmeta(int t) {
    if (t >= sv_captfb) { int nc = sv_captm > t ? sv_captm : 2 * t + 1024; sv_tfb = realloc(sv_tfb, nc * sizeof(int)); sv_captfb = nc; }
    SvTm *x = &sv_tm[t]; int fb = 0;
    if (x->op == O_BOUND) { int id = (u32)x->v; fb = sv_lput(&id, 1); }
    else if (x->op == O_TUP) { int o = (u32)x->v, n = sv_l[o], par = 0; for (int i = 0; i < n; i++) { int k = sv_l[o + 1 + i]; fb = sv_fb_union(fb, sv_tfb[k]); par |= sv_tm[k].par; } sv_tm[t].par = par; }
    else { int n = sv_arity(x->op); for (int i = 0; i < n; i++) if (sv_tm[t].a[i] >= 0) fb = sv_fb_union(fb, sv_tfb[sv_tm[t].a[i]]);
        if (sv_tm[t].op == O_LAM) fb = sv_fb_del(fb, (u32)sv_tm[t].v); }
    sv_tfb[t] = fb;
}
static int sv_closed(int t) { return !sv_tm[t].par && !sv_tfb[t]; }
static int sv_tparam(int s, int i) { return sv_traw(O_PARAM, sv_tw(s), -1, -1, -1, sv_tv(s) | (u32)i); }
static int sv_tup(int s, const int *k, int n) { return sv_traw(O_TUP, 255, -1, -1, -1, (u64)s << 32 | (u32)sv_lput(k, n)); }
static int sv_tupn(int t) { return sv_l[(u32)sv_tm[t].v]; }
static int sv_tupk(int t, int i) { return sv_l[(u32)sv_tm[t].v + 1 + i]; }
static int sv_tup_map(int t, int (*f)(int)) {
    int n = sv_tupn(t), *k = xmalloc((n + 1) * sizeof(int)); for (int i = 0; i < n; i++) k[i] = sv_tupk(t, i);
    for (int i = 0; i < n; i++) k[i] = f(k[i]);
    int r = sv_tup(sv_tsort(t), k, n); free(k); return r;
}

/* sorts */
static int *sv_symsort, *sv_symctor, *sv_symsel, sv_symcap; /* per symbol: sort, (sort << 16 | ctor) + 1, (sort << 16 | field) + 1 */
static void sv_symgrow(int sym) {
    if (sym < sv_symcap) return; int nc = 2 * sym + 1024;
    sv_symsort = realloc(sv_symsort, nc * sizeof(int)); sv_symctor = realloc(sv_symctor, nc * sizeof(int)); sv_symsel = realloc(sv_symsel, nc * sizeof(int));
    memset(sv_symsort + sv_symcap, 0, (nc - sv_symcap) * sizeof(int)); memset(sv_symctor + sv_symcap, 0, (nc - sv_symcap) * sizeof(int)); memset(sv_symsel + sv_symcap, 0, (nc - sv_symcap) * sizeof(int));
    sv_symcap = nc;
}
static int sv_newsrt(void) { sv_srt = realloc(sv_srt, (sv_nsrt + 1) * sizeof(SvSrt)); memset(&sv_srt[sv_nsrt], 0, sizeof(SvSrt)); return 65 + sv_nsrt++; }
static int sv_arrsort(int i, int e) {
    for (int k = 0; k < sv_nsrt; k++) if (sv_srt[k].kind == 2 && sv_srt[k].idx == i && sv_srt[k].elem == e) return 65 + k;
    int s = sv_newsrt(); SRT(s)->kind = 2; SRT(s)->idx = i; SRT(s)->elem = e; return s;
}
static int sv_sort_ext(SV *x) {
    if (x->n < 0) { if (x->sym < sv_symcap && sv_symsort[x->sym]) return sv_symsort[x->sym]; sv_fail("unsupported sort"); }
    if (x->n == 3 && sv_is(x->kid[0], "Array")) { int i = sv_sort(x->kid[1]), e = sv_sort(x->kid[2]); if (!i) sv_fail("Bool index"); return sv_arrsort(i, e); }
    sv_fail("unsupported sort"); return 0;
}
static void sv_psort(Buf *o, int s) {
    if (!s) { bprintf(o, "Bool"); return; } if (s <= 64) { bprintf(o, "(_ BitVec %d)", s); return; }
    if (SRT(s)->kind == 1) { bprintf(o, "%s", sv_name[SRT(s)->sym]); return; }
    bprintf(o, "(Array "); sv_psort(o, SRT(s)->idx); bput(o, " ", 1); sv_psort(o, SRT(s)->elem); bput(o, ")", 1);
}
/* (declare-datatypes ((T 0) ...) ((ctor | (ctor (sel sort) ...)) ...) ...); non-recursive datatypes only */
static void sv_datatypes(SV *x) {
    if (x->n != 3 || x->kid[1]->n < 0 || x->kid[2]->n != x->kid[1]->n) sv_fail("declare-datatypes");
    int base = sv_nsrt;
    for (int d = 0; d < x->kid[1]->n; d++) { SV *nm = x->kid[1]->kid[d]; if (nm->n != 2 || !sv_is(nm->kid[1], "0")) sv_fail("parametric datatype");
        int s = sv_newsrt(); SRT(s)->kind = 1; SRT(s)->sym = nm->kid[0]->sym; sv_symgrow(SRT(s)->sym); sv_symsort[SRT(s)->sym] = s; }
    for (int d = 0; d < x->kid[1]->n; d++) {
        int s = 65 + base + d; SV *cs = x->kid[2]->kid[d]; if (cs->n < 1 || cs->n > 255) sv_fail("constructors");
        SvSrt r = *SRT(s); r.nc = cs->n; r.cfirst = xmalloc(r.nc * sizeof(int)); r.cnf = xmalloc(r.nc * sizeof(int)); r.csym = xmalloc(r.nc * sizeof(int));
        int nf = 0; for (int c = 0; c < r.nc; c++) nf += cs->kid[c]->n > 0 ? cs->kid[c]->n - 1 : 0;
        r.fsort = xmalloc((nf + 1) * sizeof(int)); r.nf = 0;
        for (int c = 0; c < r.nc; c++) { SV *k = cs->kid[c]; int csym = k->n < 0 ? k->sym : k->kid[0]->sym; r.csym[c] = csym; r.cfirst[c] = r.nf; r.cnf[c] = k->n > 0 ? k->n - 1 : 0;
            sv_symgrow(csym); sv_symctor[csym] = (s << 16 | c) + 1;
            for (int f = 0; f < r.cnf[c]; f++) { SV *fd = k->kid[1 + f]; if (fd->n != 2) sv_fail("selector");
                int fs = sv_sort(fd->kid[1]); if (fs > 64 && fs >= 65 + base && SRT(fs)->kind == 1) sv_fail("recursive datatype");
                sv_symgrow(fd->kid[0]->sym); sv_symsel[fd->kid[0]->sym] = (s << 16 | r.nf) + 1; r.fsort[r.nf++] = fs; } }
        *SRT(s) = r;
    }
}

/* fresh variables and their side information (reads of free arrays, tag ranges, array equalities) */
typedef struct { int read, side, aa, ab, wit; } SvVI;
static SvVI *sv_vi; static int sv_nvi;
typedef struct { int arr, idx, res; } SvRd;
static SvRd *sv_rd; static int sv_nrd, sv_navar, sv_nbound, *sv_avrd, sv_capavrd; /* sv_avrd: the read a free array is a field of, + 1 */
static int *sv_t2x, sv_capt2x; /* key term (closed O_ASEL / O_AEQ) -> read + 1 / var term + 1 */
static int sv_t2x_get(int t) { return t < sv_capt2x ? sv_t2x[t] : 0; }
static void sv_t2x_set(int t, int v) { if (t >= sv_capt2x) { int nc = 2 * t + 1024; sv_t2x = realloc(sv_t2x, nc * sizeof(int)); memset(sv_t2x + sv_capt2x, 0, (nc - sv_capt2x) * sizeof(int)); sv_capt2x = nc; } sv_t2x[t] = v; }
static int sv_newvar(int w) {
    if (sv_nsvars == sv_capvars) { sv_capvars = 2 * sv_capvars + 64; sv_svars = realloc(sv_svars, sv_capvars * sizeof(int)); }
    int t = sv_traw(O_VAR, w, -1, -1, -1, sv_nsvars); sv_svars[sv_nsvars] = t;
    if (sv_nsvars >= sv_nvi) { int nc = 2 * sv_nsvars + 64; sv_vi = realloc(sv_vi, nc * sizeof(SvVI)); for (int i = sv_nvi; i < nc; i++) sv_vi[i] = (SvVI){ -1, -1, -1, -1, -1 }; sv_nvi = nc; }
    sv_nsvars++; return t;
}
static SvVI *sv_vinfo(int t) { u64 v = sv_tm[t].v; return v < (u64)sv_nvi ? &sv_vi[v] : NULL; }
static int sv_vdflt(int s) {
    if (s <= 64) return sv_tconst(s, 0);
    SvSrt *r = SRT(s);
    if (r->kind == 2) return sv_traw(O_ACONST, 255, sv_vdflt(r->elem), -1, -1, (u64)s << 32);
    int n = r->nf + 1, *k = xmalloc(n * sizeof(int)); k[0] = sv_tconst(8, 0);
    for (int f = 0; f < r->nf; f++) k[1 + f] = sv_vdflt(SRT(s)->fsort[f]);
    int t = sv_tup(s, k, n); free(k); return t;
}
static int sv_vfresh(int s, int read) {
    if (s <= 64) { int t = sv_newvar(s); sv_vinfo(t)->read = read; return t; }
    if (SRT(s)->kind == 2) { if (sv_navar >= sv_capavrd) { int nc = 2 * sv_capavrd + 64; sv_avrd = realloc(sv_avrd, nc * sizeof(int)); memset(sv_avrd + sv_capavrd, 0, (nc - sv_capavrd) * sizeof(int)); sv_capavrd = nc; }
        sv_avrd[sv_navar] = read + 1; return sv_traw(O_AVAR, 255, -1, -1, -1, (u64)s << 32 | (u32)sv_navar++); }
    int nc = SRT(s)->nc, nf = SRT(s)->nf, *k = xmalloc((nf + 1) * sizeof(int)), tag;
    if (nc == 1) tag = sv_tconst(8, 0);
    else { tag = sv_newvar(8); SvVI *vi = sv_vinfo(tag); vi->read = read; vi->side = sv_tmk(O_ULT, 0, tag, sv_tconst(8, nc), -1, 0); }
    k[0] = tag;
    for (int c = 0; c < nc; c++) for (int f = SRT(s)->cfirst[c]; f < SRT(s)->cfirst[c] + SRT(s)->cnf[c]; f++) {
        int fs = SRT(s)->fsort[f], v = sv_vfresh(fs, read);
        k[1 + f] = nc == 1 ? v : sv_tite(sv_teq(tag, sv_tconst(8, c)), v, sv_vdflt(fs)); }
    int t = sv_tup(s, k, nf + 1); free(k); return t;
}
static int sv_ctor(int s, int c, const int *args) {
    SvSrt *r = SRT(s); int n = r->nf + 1, *k = xmalloc(n * sizeof(int)); k[0] = sv_tconst(8, c);
    for (int f = 0; f < r->nf; f++) k[1 + f] = sv_vdflt(SRT(s)->fsort[f]);
    for (int f = 0; f < SRT(s)->cnf[c]; f++) k[1 + SRT(s)->cfirst[c] + f] = args[f];
    int t = sv_tup(s, k, n); free(k); return t;
}
static int sv_fsel(int x, int f) { int fs = SRT(sv_tsort(x))->fsort[f]; return sv_tmk(O_FSEL, sv_tw(fs), x, -1, -1, sv_tv(fs) | (u32)f); }
static int sv_asel(int a, int i) { int e = SRT(sv_tsort(a))->elem; return sv_tmk(O_ASEL, sv_tw(e), a, i, -1, sv_tv(e)); }
static int sv_veq(int a, int b);

/* substitution of a bound variable (beta reduction); re-entrant, memoised per call */
typedef struct { int *k, *v, cap, n; } SvMemo;
static int sv_bsub_go(int t, int id, int r, SvMemo *m) {
    if (!sv_fb_has(sv_tfb[t], id)) return t;
    if (sv_tm[t].op == O_BOUND) return r;
    u64 h = fmix((u64)t) & (m->cap - 1);
    for (; m->k[h] >= 0; h = (h + 1) & (m->cap - 1)) if (m->k[h] == t) return m->v[h];
    SvTm x = sv_tm[t]; int res;
    if (x.op == O_TUP) { int n = sv_tupn(t), *k = xmalloc((n + 1) * sizeof(int)); for (int i = 0; i < n; i++) k[i] = sv_tupk(t, i);
        for (int i = 0; i < n; i++) k[i] = sv_bsub_go(k[i], id, r, m); res = sv_tup(sv_tsort(t), k, n); free(k); }
    else { int n = sv_arity(x.op), k[3] = { -1, -1, -1 }; for (int i = 0; i < n; i++) k[i] = sv_bsub_go(x.a[i], id, r, m); res = sv_tmk(x.op, x.w, k[0], k[1], k[2], x.v); }
    if (2 * (m->n + 1) >= m->cap) { SvMemo o = *m; m->cap *= 2; m->n = 0; m->k = xmalloc(m->cap * sizeof(int)); m->v = xmalloc(m->cap * sizeof(int)); memset(m->k, -1, m->cap * sizeof(int));
        for (int i = 0; i < o.cap; i++) if (o.k[i] >= 0) { u64 g = fmix((u64)o.k[i]) & (m->cap - 1); while (m->k[g] >= 0) g = (g + 1) & (m->cap - 1); m->k[g] = o.k[i]; m->v[g] = o.v[i]; m->n++; }
        free(o.k); free(o.v); }
    h = fmix((u64)t) & (m->cap - 1); while (m->k[h] >= 0) h = (h + 1) & (m->cap - 1); m->k[h] = t; m->v[h] = res; m->n++; return res;
}
static int sv_bsub(int t, int id, int r) {
    SvMemo m = { xmalloc(64 * sizeof(int)), xmalloc(64 * sizeof(int)), 64, 0 }; memset(m.k, -1, 64 * sizeof(int));
    int res = sv_bsub_go(t, id, r, &m); free(m.k); free(m.v); return res;
}

/* the smart constructor for structured terms (sv_tmk hands over every structured op and every w = 255 term) */
static int sv_smk_go(int op, int w, int a, int b, int c, u64 v);
/* Reads and selectors are pushed through ite and store, so an unrolled loop's accumulator (each step an ite over the
 * last step and a store into it) is a DAG whose paths double per step: without this memo a read walked every path
 * (PR 247's json.quote: 3^8 walks per read, the feed's app-no-5xx stuck for hours). Keyed by the raw term, which is
 * hash-consed, so each (array, index) pair is reduced once for the whole session. */
static int *sv_red, sv_capred;
static int sv_smk(int op, int w, int a, int b, int c, u64 v) {
    if (op != O_ASEL && op != O_FSEL && op != O_ISC) return sv_smk_go(op, w, a, b, c, v);
    if (sv_cx_tmp || sv_cx_depth) return sv_smk_go(op, w, a, b, c, v); /* a reduction under a temporary range or fact holds only there */
    int key = sv_traw(op, w, a, b, c, v); if (key < sv_capred && sv_red[key]) return sv_red[key] - 1;
    int r = sv_smk_go(op, w, a, b, c, v);
    if (key >= sv_capred) { int nc = 2 * key + 1024; sv_red = realloc(sv_red, nc * sizeof(int)); memset(sv_red + sv_capred, 0, (nc - sv_capred) * sizeof(int)); sv_capred = nc; }
    sv_red[key] = r + 1; return r;
}
static int sv_smk_go(int op, int w, int a, int b, int c, u64 v) {
    SvTm *A = a >= 0 ? &sv_tm[a] : NULL;
    switch (op) {
    case O_ITE: {
        if (TC(a)) return sv_tm[a].v ? b : c;
        if (b == c) return b;
        if (sv_tm[a].op == O_NOT) { int t = b; b = c; c = t; a = sv_tm[a].a[0]; }
        if (sv_tm[b].op == O_TUP && sv_tm[c].op == O_TUP) {
            int n = sv_tupn(b), *k = xmalloc(n * sizeof(int)), *kb = xmalloc(n * sizeof(int)), *kc = xmalloc(n * sizeof(int));
            for (int i = 0; i < n; i++) { kb[i] = sv_tupk(b, i); kc[i] = sv_tupk(c, i); }
            for (int i = 0; i < n; i++) k[i] = sv_tite(a, kb[i], kc[i]);
            int r = sv_tup(sv_tsort(b), k, n); free(k); free(kb); free(kc); return r; }
        return sv_traw(O_ITE, 255, a, b, c, (u64)sv_tsort(b) << 32); }
    case O_FSEL:
        if (A->op == O_TUP) return sv_tupk(a, 1 + (u32)v);
        if (A->op == O_ITE) { int ic = A->a[0], x = A->a[1], y = A->a[2]; return sv_tite(ic, sv_tmk(op, w, x, -1, -1, v), sv_tmk(op, w, y, -1, -1, v)); }
        break;
    case O_ISC:
        if (A->op == O_TUP) return sv_teq(sv_tupk(a, 0), sv_tconst(8, v));
        if (A->op == O_ITE) { int ic = A->a[0], x = A->a[1], y = A->a[2]; return sv_tite(ic, sv_tmk(op, w, x, -1, -1, v), sv_tmk(op, w, y, -1, -1, v)); }
        break;
    case O_ASEL:
        switch (A->op) {
        case O_ACONST: return A->a[0];
        case O_ASTORE: { int base = A->a[0], j = A->a[1], x = A->a[2]; return sv_tite(sv_veq(b, j), x, sv_tmk(op, w, base, b, -1, v)); }
        case O_ITE: { int ic = A->a[0], x = A->a[1], y = A->a[2]; return sv_tite(ic, sv_tmk(op, w, x, b, -1, v), sv_tmk(op, w, y, b, -1, v)); }
        case O_LAM: return sv_bsub(A->a[0], (u32)A->v, b);
        case O_AVAR: if (sv_closed(b)) {
                int key = sv_traw(O_ASEL, w, a, b, -1, v), r = sv_t2x_get(key); if (r) return sv_rd[r - 1].res;
                sv_rd = realloc(sv_rd, (sv_nrd + 1) * sizeof(SvRd)); int ri = sv_nrd++; sv_rd[ri].arr = a; sv_rd[ri].idx = b;
                int res = sv_vfresh(SRT(sv_tsort(a))->elem, ri); sv_rd[ri].res = res; sv_t2x_set(key, ri + 1); return res; }
        }
        break;
    case O_VEQ: { int r = sv_veq(a, b); if (sv_tm[r].op != O_VEQ) return r; break; }
    }
    return sv_traw(op, w, a, b, c, v);
}
/* the constants an ite tree of constants can take (at most 8), or -1 if a leaf is not a constant */
static int sv_leaves(int t, u64 *v, int n) {
    if (n < 0) return n;
    if (TC(t)) { for (int i = 0; i < n; i++) if (v[i] == sv_tm[t].v) return n; return n < 8 ? (v[n] = sv_tm[t].v, n + 1) : -1; }
    if (sv_tm[t].op == O_ITE && sv_tm[t].w != 255) return sv_leaves(sv_tm[t].a[2], v, sv_leaves(sv_tm[t].a[1], v, n));
    return -1;
}
/* The witness of an array equality a = b (sv_veq) is false when a root fact says not (and (= x_i c_i)) and each x_i is
 * a's element at some index j where b holds c_i (or the other way round): equal arrays would make every x_i = c_i.
 * A key k that does not start with the table's prefix is so told apart from every key a save writes, without a search
 * for the index (users.save-stays-inside: unknown after 10 s over 2M AIG nodes). */
static int sv_wit_fact(int t) {
    SvVI *vi = sv_vinfo(t); if (!vi || vi->aa < 0 || vi->ab < 0 || vi->read >= 0) return -1;
    int s = sv_tsort(vi->aa); if (s <= 64 || SRT(s)->kind != 2) return -1; int ia = SRT(s)->idx; if (ia > 64) return -1;
    for (int side = 0; side < 2; side++) { int f = side ? vi->ab : vi->aa, g = side ? vi->aa : vi->ab, imp[256], ni = 0;
        /* what f = g says at each index where g holds a constant y: f's element is y, and if that element is
         * ite(G, R, z) with z != y (a canonical block: zero past its length), G holds and R is y */
        for (int j = 0; j < 64 && ni < 250; j++) { int y = sv_asel(g, sv_tconst(ia, j)); if (!TC(y)) break; int e = sv_asel(f, sv_tconst(ia, j));
            for (int d = 0; d < 3 && ni < 250; d++) { imp[ni++] = sv_teq(e, y);
                if (sv_tm[e].op != O_ITE || !TC(sv_tm[e].a[2]) || sv_tm[sv_tm[e].a[2]].v == sv_tm[y].v) break; imp[ni++] = sv_tm[e].a[0]; e = sv_tm[e].a[1]; } }
        if (!ni) continue;
        for (int k = 0; k < sv_nnf; k++) { int all = 1;
            for (int i = 0; i < sv_nf_n[k] && all; i++) { int u = sv_nf_x[k][i]; all = 0;
                if (sv_tm[u].op == O_EQ && sv_tm[sv_tm[u].a[0]].op == O_ZEXT && TC(sv_tm[u].a[1])) { /* (= (zext x) c), c within x's width: (= x c) */
                    int x = sv_tm[sv_tm[u].a[0]].a[0], xw = sv_tm[x].w; u64 cv = sv_tm[sv_tm[u].a[1]].v; if (xw < 64 && !(cv >> xw)) u = sv_teq(x, sv_tconst(xw, cv)); }
                for (int q = 0; q < ni && !all; q++) all = imp[q] == u; }
            if (all) return sv_tfalse(); } }
    return -1;
}
static int sv_veq(int a, int b) {
    if (a == b) return sv_ttrue();
    int s = sv_tsort(a); if (s <= 64) return sv_teq(a, b);
    if (a > b) { int t = a; a = b; b = t; }
    if (sv_tm[a].op == O_TUP && sv_tm[b].op == O_TUP) {
        int n = sv_tupn(a), r = sv_ttrue(); /* bit-vector slots first: a difference there makes the array slots' equalities unnecessary */
        for (int pass = 0; pass < 2; pass++) for (int i = 0; i < n && !(TC(r) && !sv_tm[r].v); i++) { int x = sv_tupk(a, i), y = sv_tupk(b, i);
            if ((sv_tm[x].w == 255) == !pass) continue; r = sv_tand(r, sv_veq(x, y)); }
        return r; }
    if (SRT(s)->kind == 2 && sv_tm[a].op == O_ACONST && sv_tm[b].op == O_ACONST) return sv_veq(sv_tm[a].a[0], sv_tm[b].a[0]);
    if (SRT(s)->kind == 2 && sv_closed(a) && sv_closed(b)) {
        int key = sv_traw(O_AEQ, 0, a, b, -1, 0), e = sv_t2x_get(key); if (e) return e - 1;
        /* two built arrays that hold different constants at one of the first few indices differ: keys with distinct
         * literal prefixes ("u/" ++ id against "e/" ++ id) are told apart here instead of by an extensionality witness.
         * Past the first 4 indices the probe goes on while both hold the same constant: keys of one table share a long
         * literal prefix ("climb_list_climbs" then a byte naming the index), and the index that tells them apart (18)
         * is no read of the query, so extensionality left them equal in the model (unknown; Z3 answered in auto mode
         * alone, and not after a long session, whose replay ran past Z3's 20 s) */
        int ia = SRT(s)->idx, oa = sv_tm[a].op, ob = sv_tm[b].op;
        if (ia <= 64 && oa != O_AVAR && ob != O_AVAR) for (int j = 0; j < 64; j++) { int x = sv_asel(a, sv_tconst(ia, j)), y = sv_asel(b, sv_tconst(ia, j));
            u64 vx[8], vy[8]; int nx = sv_leaves(x, vx, 0), ny = nx > 0 ? sv_leaves(y, vy, 0) : -1, meet = 0;
            for (int p = 0; p < nx && !meet; p++) for (int q = 0; q < ny && !meet; q++) meet = vx[p] == vy[q];
            if (nx > 0 && ny > 0 && !meet) return sv_tconst(0, 0);
            if (j >= 3 && !(nx == 1 && ny == 1)) break; }
        e = sv_newvar(0); SvVI *vi = sv_vinfo(e); vi->aa = a; vi->ab = b; sv_t2x_set(key, e + 1); return e; }
    return sv_traw(O_VEQ, 0, a, b, -1, 0);
}

/* SMT-LIB front end for the structured fragment: -1 if x is not one of its forms */
static int sv_term(SV *x);
static int sv_term_ext_atom(SV *x) {
    if (x->sym < sv_symcap && sv_symctor[x->sym]) { int s = sv_symctor[x->sym] - 1 >> 16, c = sv_symctor[x->sym] - 1 & 0xffff; if (SRT(s)->cnf[c]) sv_fail("constructor arity"); return sv_ctor(s, c, NULL); }
    return -1;
}
static int sv_term_ext(SV *x) {
    SV *h = x->kid[0];
    if (h->n == 3 && sv_is(h->kid[0], "_") && sv_is(h->kid[1], "is") && x->n == 2) { /* ((_ is C) v) */
        int cs = h->kid[2]->sym; if (cs >= sv_symcap || !sv_symctor[cs]) sv_fail("unknown constructor");
        int s = sv_symctor[cs] - 1 >> 16, c = sv_symctor[cs] - 1 & 0xffff, v = sv_term(x->kid[1]); if (sv_tsort(v) != s) sv_fail("sort mismatch");
        return sv_tmk(O_ISC, 0, v, -1, -1, c); }
    if (h->n == 3 && sv_is(h->kid[0], "as") && sv_is(h->kid[1], "const") && x->n == 2) { /* ((as const (Array I E)) e) */
        int s = sv_sort(h->kid[2]); if (s <= 64 || SRT(s)->kind != 2) sv_fail("as const"); int e = sv_term(x->kid[1]); if (sv_tsort(e) != SRT(s)->elem) sv_fail("sort mismatch");
        return sv_tmk(O_ACONST, 255, e, -1, -1, (u64)s << 32); }
    if (h->n >= 0) return -1;
    const char *s = sv_name[h->sym];
    if (!strcmp(s, "select")) { if (x->n != 3) sv_fail("sv_arity"); int a = sv_term(x->kid[1]), i = sv_term(x->kid[2]), as = sv_tsort(a);
        if (as <= 64 || SRT(as)->kind != 2 || sv_tsort(i) != SRT(as)->idx) sv_fail("sort mismatch"); return sv_asel(a, i); }
    if (!strcmp(s, "store")) { if (x->n != 4) sv_fail("sv_arity"); int a = sv_term(x->kid[1]), i = sv_term(x->kid[2]), e = sv_term(x->kid[3]), as = sv_tsort(a);
        if (as <= 64 || SRT(as)->kind != 2 || sv_tsort(i) != SRT(as)->idx || sv_tsort(e) != SRT(as)->elem) sv_fail("sort mismatch");
        return sv_tmk(O_ASTORE, 255, a, i, e, (u64)as << 32); }
    if (!strcmp(s, "lambda")) { if (x->n != 3 || x->kid[1]->n != 1 || x->kid[1]->kid[0]->n != 2) sv_fail("lambda");
        SV *p = x->kid[1]->kid[0]; int is = sv_sort(p->kid[1]), id = sv_nbound++, bt = sv_traw(O_BOUND, sv_tw(is), -1, -1, -1, sv_tv(is) | (u32)id);
        if (sv_nlet == (int)(sizeof sv_let_sym / sizeof *sv_let_sym)) sv_fail("let nesting too deep");
        int base = sv_nlet; sv_let_sym[sv_nlet] = p->kid[0]->sym; sv_let_t[sv_nlet++] = bt;
        int body = sv_term(x->kid[2]); sv_nlet = base;
        return sv_tmk(O_LAM, 255, body, -1, -1, (u64)sv_arrsort(is, sv_tsort(body)) << 32 | (u32)id); }
    if (h->sym < sv_symcap && sv_symctor[h->sym]) { int st = sv_symctor[h->sym] - 1 >> 16, c = sv_symctor[h->sym] - 1 & 0xffff, args[256];
        if (x->n - 1 != SRT(st)->cnf[c]) sv_fail("constructor arity");
        for (int f = 0; f < SRT(st)->cnf[c]; f++) { args[f] = sv_term(x->kid[1 + f]); if (sv_tsort(args[f]) != SRT(st)->fsort[SRT(st)->cfirst[c] + f]) sv_fail("sort mismatch"); }
        return sv_ctor(st, c, args); }
    if (h->sym < sv_symcap && sv_symsel[h->sym]) { int st = sv_symsel[h->sym] - 1 >> 16, f = sv_symsel[h->sym] - 1 & 0xffff;
        if (x->n != 2) sv_fail("sv_arity"); int v = sv_term(x->kid[1]); if (sv_tsort(v) != st) sv_fail("sort mismatch"); return sv_fsel(v, f); }
    return -1;
}

/* ---- check-sat: the cone of the query, closed under Ackermann and extensionality constraints */
static int *sv_cs, sv_capcs, sv_csgen, *sv_rdin, sv_caprdin, sv_th_bad, sv_th_incomplete;
static int *sv_inrd, sv_ninrd, *sv_inae, sv_ninae, *sv_extra, sv_nextra, sv_capx;
static int *sv_lastrd, sv_nlastrd, *sv_lastae, sv_nlastae;
static void sv_push(int **a, int *n, int v) { if (!(*n & (*n - 1)) || !*n) *a = realloc(*a, (2 * *n + 16) * sizeof(int)); (*a)[(*n)++] = v; }
static void sv_cvisit(int t);
static int *sv_aw, sv_capaw, sv_deep, *sv_hid, sv_nhid; /* sv_deep: follow array values into the cone (a last attempt); else note what they hide */
static void sv_cvisit_rd(int rd);
static int *sv_ax, sv_nax, sv_nainst;
/* deep 1: only reads of functions with summaries (their instances are what a claim through a summary needs); 2: all */
static int sv_deep_ok(int rd) { if (sv_deep > 1) return 1; if (!sv_deep) return 0; int s = sv_tsort(sv_rd[rd].idx); for (int k = 0; k < sv_nax; k++) if (sv_ax[3 * k + 1] == s) return 1; return 0; }
/* An array value's own variables: a read only inside a lambda (a key built from an id read out of a function's
 * result) or a free array that is a field of a read's result must still bring that read into the cone, or the
 * read's Ackermann constraints and axiom instances are missing and a "sat" is not a model of the theory. */
static void sv_cvisit_arr(int t) {
    if (t >= sv_capaw) { int nc = 2 * sv_ntm + 1024; sv_aw = realloc(sv_aw, nc * sizeof(int)); memset(sv_aw + sv_capaw, 0, (nc - sv_capaw) * sizeof(int)); sv_capaw = nc; }
    if (sv_aw[t] == sv_csgen) return; sv_aw[t] = sv_csgen; SvTm x = sv_tm[t];
    if (x.op == O_VAR) { SvVI *vi = sv_vinfo(t); if (vi && vi->read >= 0) { if (sv_deep_ok(vi->read)) sv_cvisit(t); else sv_push(&sv_hid, &sv_nhid, vi->read); } return; }
    if (x.op == O_AVAR) { int a = (u32)x.v; if (a < sv_capavrd && sv_avrd[a] > 0) { if (sv_deep_ok(sv_avrd[a] - 1)) sv_cvisit_rd(sv_avrd[a] - 1); else sv_push(&sv_hid, &sv_nhid, sv_avrd[a] - 1); } return; }
    if (x.op == O_TUP) { for (int i = 0; i < sv_tupn(t); i++) sv_cvisit_arr(sv_tupk(t, i)); return; }
    for (int i = 0, n = sv_arity(x.op); i < n; i++) if (x.a[i] >= 0) sv_cvisit_arr(x.a[i]);
}
static void sv_cvisit_val(int t) { /* the bit-vector parts of a value, and the variables inside its arrays */
    if (sv_tm[t].op == O_TUP) { for (int i = 0; i < sv_tupn(t); i++) sv_cvisit_val(sv_tupk(t, i)); return; }
    if (sv_tm[t].w != 255) sv_cvisit(t); else sv_cvisit_arr(t);
}
static void sv_cvisit(int t) {
    if (t >= sv_capcs) { int nc = 2 * sv_ntm + 1024; sv_cs = realloc(sv_cs, nc * sizeof(int)); memset(sv_cs + sv_capcs, 0, (nc - sv_capcs) * sizeof(int)); sv_capcs = nc; }
    if (sv_cs[t] == sv_csgen) return; sv_cs[t] = sv_csgen;
    int op = sv_tm[t].op;
    if (op >= O_TUP || op == O_PARAM) { sv_th_bad = 1; return; }
    if (op == O_VAR) { SvVI *vi = sv_vinfo(t); if (!vi) return; int rd = vi->read, side = vi->side, aa = vi->aa;
        if (rd >= 0) { if (rd >= sv_caprdin) { int nc = 2 * sv_nrd + 64; sv_rdin = realloc(sv_rdin, nc * sizeof(int)); memset(sv_rdin + sv_caprdin, 0, (nc - sv_caprdin) * sizeof(int)); sv_caprdin = nc; }
            sv_cvisit_rd(rd); }
        if (side >= 0) { sv_push(&sv_extra, &sv_nextra, side); sv_cvisit(side); }
        if (aa >= 0) sv_push(&sv_inae, &sv_ninae, t);
        return; }
    for (int i = 0, n = sv_arity(op); i < n; i++) sv_cvisit(sv_tm[t].a[i]);
}
static void sv_cvisit_rd(int rd) {
    if (rd >= sv_caprdin) { int nc = 2 * sv_nrd + 64; sv_rdin = realloc(sv_rdin, nc * sizeof(int)); memset(sv_rdin + sv_caprdin, 0, (nc - sv_caprdin) * sizeof(int)); sv_caprdin = nc; }
    if (sv_rdin[rd] != sv_csgen) { sv_rdin[rd] = sv_csgen; sv_push(&sv_inrd, &sv_ninrd, rd); sv_cvisit_val(sv_rd[rd].idx); sv_cvisit_val(sv_rd[rd].res); sv_cvisit_arr(sv_rd[rd].arr); }
}
static void sv_cadd(int c) { sv_push(&sv_extra, &sv_nextra, c); sv_cvisit(c); }
/* (e, i) pairs already instantiated in this check */
static u64 *sv_pairs; static int sv_npairs, sv_cappairs;
static int sv_pair_new(int e, int i) {
    if (2 * (sv_npairs + 1) >= sv_cappairs) { u64 *o = sv_pairs; int oc = sv_cappairs; sv_cappairs = oc ? 2 * oc : 1024; sv_pairs = xcalloc(sv_cappairs, sizeof(u64)); sv_npairs = 0;
        for (int k = 0; k < oc; k++) if (o[k]) { u64 g = fmix(o[k]) & (sv_cappairs - 1); while (sv_pairs[g]) g = (g + 1) & (sv_cappairs - 1); sv_pairs[g] = o[k]; sv_npairs++; } free(o); }
    u64 key = ((u64)(u32)e << 32 | (u32)i) + 1, g = fmix(key) & (sv_cappairs - 1);
    for (; sv_pairs[g]; g = (g + 1) & (sv_cappairs - 1)) if (sv_pairs[g] == key) return 0;
    sv_pairs[g] = key; sv_npairs++; return 1;
}
#define SV_TH_CAP 200000
#define SV_TH_TERMS (8 << 20) /* terms the closure may add (~256 MB): past it the query is unknown, so auto hands it to Z3 instead of running out of memory */
static int sv_xconst; /* instances only at constant read indices (a cheap attempt before all of them) */
static int sv_xr, sv_retry, sv_shift, sv_hidden, sv_ext_inc; /* sv_ext_inc: the last unknown rests on extensionality (more rounds may help) */ /* sv_shift: also instance at the offsets lambdas read at (a last attempt) */ /* extensionality rounds for this attempt; whether its unknown may go away with more */
/* sv_ax: axioms, (bound variable, its sort, Bool body) triples */
/* Offsets a lambda reads its arrays at: (j - o) or (j + o) in the body of (lambda j ...), o closed.  A concatenation's
 * data reads its right part at j - len a, so an equality of two concatenations must be instanced at i + len a for the
 * indices i its parts are read at (a witness that the right parts differ); instances at the read indices alone never
 * reach it, and "u/" ++ x = "u/" ++ y stayed unknown with x != y.  Up to 8 per array. */
static int sv_lam_offs(int arr, int *off) {
    if (sv_tm[arr].op != O_LAM) return 0; int b = (u32)sv_tm[arr].v, n = 0, st[256], sp = 0; st[sp++] = sv_tm[arr].a[0];
    u8 seen[4096] = { 0 };
    while (sp && n < 8) { int t = st[--sp]; if (t < 0) continue; u32 h = (u32)t * 2654435761u >> 20; if (seen[h & 4095] == 1 + (t & 127)) continue; seen[h & 4095] = 1 + (t & 127);
        SvTm x = sv_tm[t]; if (t < sv_captfb && !sv_fb_has(sv_tfb[t], b)) continue; /* no bound variable below */
        if ((x.op == O_SUB || x.op == O_ADD) && x.w == 64) for (int k = 0; k < 2; k++) { int v = x.a[k], o = x.a[1 - k];
            if (sv_tm[v].op == O_BOUND && (u32)sv_tm[v].v == (u32)b && (o >= sv_captfb || !sv_tfb[o]) && (k == 0 || x.op == O_ADD)) {
                int sh = x.op == O_SUB ? o : sv_tmk(O_NEG, 64, o, -1, -1, 0); int dup = 0; for (int q = 0; q < n; q++) dup |= off[q] == sh; if (!dup && n < 8) off[n++] = sh; } }
        int na = sv_arity(x.op); if (x.op == O_TUP) continue; for (int k = 0; k < na && sp < 254; k++) st[sp++] = x.a[k]; }
    return n;
}
static int sv_th_close(int root) {
    sv_csgen++; sv_th_bad = sv_th_incomplete = sv_ext_inc = sv_hidden = 0; sv_ninrd = sv_ninae = sv_nextra = sv_nhid = 0;
    if (sv_cappairs) memset(sv_pairs, 0, sv_cappairs * sizeof(u64)); sv_npairs = 0;
    sv_cvisit(root);
    if (!sv_ninrd && !sv_ninae && !sv_nextra && !sv_nhid) { sv_nlastrd = sv_nlastae = 0; return sv_th_bad ? -1 : root; }
    int rdone = 0, adone = 0; int *wit = NULL, nwit = 0, ntm0 = sv_ntm;
    if (sv_stats) fprintf(stderr, "own solver: closure starts with %d reads, %d array equalities, %d side constraints, %d terms\n", sv_ninrd, sv_ninae, sv_nextra, sv_ntm);
    /* extensionality at a read index can read new indices through lambdas, and those feed it again: past sv_xr rounds
     * the rest is left out (sound for unsat; a sat answer is then only "unknown", and check-sat may retry with more) */
    int xrounds = sv_xr;
    for (int changed = 1, round = 0; changed && !sv_th_bad; round++) { changed = 0;
        if (sv_nextra > SV_TH_CAP) { sv_th_incomplete = sv_ext_inc = 1; break; }
        for (; rdone < sv_ninrd; rdone++) { changed = 1; SvRd r = sv_rd[sv_inrd[rdone]]; /* Ackermann against every earlier read of the same array */
            if (sv_ntm - ntm0 > SV_TH_TERMS) { sv_th_bad = 1; break; }
            for (int j = 0; j < rdone && sv_nextra <= SV_TH_CAP && !(sv_th_bad = sv_ntm - ntm0 > SV_TH_TERMS); j++) { SvRd q = sv_rd[sv_inrd[j]]; if (q.arr != r.arr) continue;
                int c = sv_tor(sv_tnot(sv_veq(r.idx, q.idx)), sv_veq(r.res, q.res)); if (!(TC(c) && sv_tm[c].v)) sv_cadd(c); } }
        for (int k = 0; k < sv_nax && !sv_th_bad; k++) for (int m = 0; m < sv_ninrd && sv_nextra <= SV_TH_CAP; m++) { /* axiom instances at every read of their sort */
            int i = sv_rd[sv_inrd[m]].idx; if (sv_tsort(i) != sv_ax[3 * k + 1] || !sv_pair_new(-(k + 1), i)) continue; changed = 1;
            if ((sv_th_bad = sv_ntm - ntm0 > SV_TH_TERMS)) break;
            int c = sv_bsub(sv_ax[3 * k + 2], sv_ax[3 * k], i); sv_nainst++; if (!(TC(c) && sv_tm[c].v)) sv_cadd(c); }
        for (; adone < sv_ninae; adone++) { changed = 1; int e = sv_inae[adone]; SvVI vi = *sv_vinfo(e); /* extensionality: a witness of a difference */
            if (vi.wit < 0) { vi.wit = sv_vfresh(SRT(sv_tsort(vi.aa))->idx, -1); sv_vinfo(e)->wit = vi.wit; }
            sv_push(&wit, &nwit, vi.wit); sv_cvisit_val(vi.wit);
            sv_cadd(sv_tor(e, sv_tnot(sv_veq(sv_asel(vi.aa, vi.wit), sv_asel(vi.ab, vi.wit))))); }
        if (round >= xrounds) { for (int k = 0; k < sv_ninae; k++) { int is = SRT(sv_tsort(sv_vinfo(sv_inae[k])->aa))->idx;
                for (int m = 0; m < sv_ninrd + nwit; m++) { int i = m < sv_ninrd ? sv_rd[sv_inrd[m]].idx : wit[m - sv_ninrd]; if (sv_tsort(i) == is && sv_pair_new(sv_inae[k], i)) { sv_th_incomplete = sv_ext_inc = 1; break; } } } continue; }
        int nrd0 = sv_ninrd; /* the reads this round started with: instances made now do not feed themselves */
        for (int k = 0; k < sv_ninae && sv_nextra <= SV_TH_CAP; k++) { int e = sv_inae[k]; SvVI vi = *sv_vinfo(e); int is = SRT(sv_tsort(vi.aa))->idx;
            if (sv_ntm - ntm0 > SV_TH_TERMS) { sv_th_bad = 1; break; }
            int off[16], noff = is == 64 && sv_shift ? sv_lam_offs(vi.aa, off) : 0; if (is == 64 && sv_shift) noff += sv_lam_offs(vi.ab, off + noff);
            for (int m = 0; m < nrd0 + nwit && !(sv_th_bad = sv_ntm - ntm0 > SV_TH_TERMS); m++) { int i0 = m < nrd0 ? sv_rd[sv_inrd[m]].idx : wit[m - nrd0];
                if (sv_tsort(i0) != is) continue;
                if (sv_xconst && !TC(i0)) { sv_th_incomplete = sv_ext_inc = 1; continue; }
                for (int q = -1; q < noff; q++) { int i = q < 0 ? i0 : sv_tmk(O_ADD, 64, i0, off[q], -1, 0); if (!sv_pair_new(e, i)) continue; changed = 1;
                    int c = sv_tor(sv_tnot(e), sv_veq(sv_asel(vi.aa, i), sv_asel(vi.ab, i))); if (!(TC(c) && sv_tm[c].v)) sv_cadd(c); } } }
    }
    free(wit);
    if (sv_th_bad) return -1;
    for (int k = 0; k < sv_nhid; k++) if (sv_hid[k] >= sv_caprdin || sv_rdin[sv_hid[k]] != sv_csgen) { sv_th_incomplete = sv_hidden = 1; break; } /* a read only an array value mentions */
    if (sv_stats) fprintf(stderr, "own solver: closure ends with %d reads, %d array equalities, %d constraints, %d axioms, %d instances%s\n", sv_ninrd, sv_ninae, sv_nextra, sv_nax, sv_nainst, sv_th_incomplete ? " (incomplete)" : "");
    for (int i = 0; i < sv_nextra; i++) root = sv_tand(root, sv_extra[i]);
    sv_nlastrd = sv_ninrd; sv_lastrd = realloc(sv_lastrd, (sv_ninrd + 1) * sizeof(int)); memcpy(sv_lastrd, sv_inrd, sv_ninrd * sizeof(int));
    sv_nlastae = sv_ninae; sv_lastae = realloc(sv_lastae, (sv_ninae + 1) * sizeof(int)); memcpy(sv_lastae, sv_inae, sv_ninae * sizeof(int));
    return root;
}
/* a model is real unless it rests on an array equality (only its negation is witnessed) or a capped closure */
static int sv_th_model_ok(void) {
    if (sv_th_incomplete) return 0;
    for (int i = 0; i < sv_nlastae; i++) { u64 v = sv_tm[sv_lastae[i]].v; if (v < (u64)sv_nmodel && sv_model[v]) return !(sv_ext_inc = 1); }
    return 1;
}
/* get-value of a structured term: datatypes as constructor applications, free arrays as stores over the reads in the last query */
static u64 sv_teval(int t);
static void sv_vprint(Buf *o, int t) {
    int s = sv_tsort(t);
    if (s <= 64) { sv_value(o, sv_teval(t), s); return; }
    SvSrt *r = SRT(s);
    if (sv_tm[t].op == O_TUP) { int c = (int)sv_teval(sv_tupk(t, 0)); if (c >= r->nc) c = r->nc - 1;
        if (!r->cnf[c]) { bprintf(o, "%s", sv_name[r->csym[c]]); return; }
        bprintf(o, "(%s", sv_name[r->csym[c]]); for (int f = 0; f < r->cnf[c]; f++) { bput(o, " ", 1); sv_vprint(o, sv_tupk(t, 1 + r->cfirst[c] + f)); } bput(o, ")", 1); return; }
    if (sv_tm[t].op == O_AVAR && r->idx <= 64 && r->elem <= 64) {
        int n = 0; for (int i = 0; i < sv_nlastrd; i++) n += sv_rd[sv_lastrd[i]].arr == t;
        for (int i = 0; i < n; i++) bprintf(o, "(store ");
        bprintf(o, "((as const "); sv_psort(o, s); bprintf(o, ") "); sv_value(o, 0, r->elem); bput(o, ")", 1);
        for (int i = 0; i < sv_nlastrd; i++) { SvRd q = sv_rd[sv_lastrd[i]]; if (q.arr != t) continue;
            bput(o, " ", 1); sv_value(o, sv_teval(q.idx), r->idx); bput(o, " ", 1); sv_value(o, sv_teval(q.res), r->elem); bput(o, ")", 1); }
        return; }
    if (sv_tm[t].op == O_LAM || sv_tm[t].op == O_ITE || sv_tm[t].op == O_ASTORE) { bprintf(o, "?"); return; }
    bprintf(o, "?");
}

/* ---- width reduction of order-only values.  A class of 64-bit terms joined by ite branches and by =, <s, <u
 * (and nothing else: no arithmetic, no bit access) is compared only by order and equality.  If its variables
 * take N distinct values and its constants lie in [-M, M], any model maps order-isomorphically (fixing the
 * constants, keeping signs, so both orders hold) into k bits with 2^(k-1) >= M + N + 1, and a k-bit model
 * sign-extends back.  So each such variable becomes the sign extension of a fresh k-bit one: the query is
 * equisatisfiable and the comparator chains of sorting and min/max shrink from 64 to a few bits.  The 64-bit
 * model is rebuilt by sign extension and re-checked against the original assertions. */
static int *sv_uf, *sv_ufst, sv_capuf, sv_ufgen, *sv_ufbad; static u64 *sv_ufmax;
static int *sv_wrold, *sv_wrnew, sv_nwr;
static void sv_uf_touch(int t) {
    if (t >= sv_capuf) { int nc = 2 * sv_ntm + 1024; sv_uf = realloc(sv_uf, nc * sizeof(int)); sv_ufst = realloc(sv_ufst, nc * sizeof(int)); sv_ufbad = realloc(sv_ufbad, nc * sizeof(int));
        sv_ufmax = realloc(sv_ufmax, nc * sizeof(u64)); memset(sv_ufst + sv_capuf, 0, (nc - sv_capuf) * sizeof(int)); sv_capuf = nc; }
    if (sv_ufst[t] != sv_ufgen) { sv_ufst[t] = sv_ufgen; sv_uf[t] = t; sv_ufbad[t] = 0; sv_ufmax[t] = 0; }
}
static int sv_uf_find(int t) { sv_uf_touch(t); while (sv_uf[t] != t) { sv_uf[t] = sv_uf[sv_uf[t]]; t = sv_uf[t]; } return t; }
static u64 sv_absc(int t) { i64 v = sv_sx(sv_tm[t].v, sv_tm[t].w); return v < 0 ? -(u64)v : (u64)v; }
static void sv_uf_data(int x, int y) { /* x and y are compared or merged as values */
    if (TC(x) && TC(y)) return;
    if (TC(x)) { int r = sv_uf_find(y); u64 m = sv_absc(x); if (m > sv_ufmax[r]) sv_ufmax[r] = m; return; }
    if (TC(y)) { sv_uf_data(y, x); return; }
    int a = sv_uf_find(x), b = sv_uf_find(y); if (a == b) return;
    sv_uf[b] = a; sv_ufbad[a] |= sv_ufbad[b]; if (sv_ufmax[b] > sv_ufmax[a]) sv_ufmax[a] = sv_ufmax[b];
}
static void sv_uf_bad(int x) { if (!TC(x)) sv_ufbad[sv_uf_find(x)] = 1; }
static int *sv_tcone, sv_ntcone;
static void sv_cone_go(int t) {
    sv_uf_touch(t); if (sv_ufbad[t] == 2 || sv_uf[t] != t) return; /* visited marker: bad = 2 before classes start */
    sv_ufbad[t] = 2; for (int i = 0, n = sv_arity(sv_tm[t].op); i < n; i++) sv_cone_go(sv_tm[t].a[i]);
    sv_push(&sv_tcone, &sv_ntcone, t);
}
static int *sv_wrmap, *sv_wrst, sv_capwr, sv_wrgen;
static int sv_wr_go(int t) {
    if (t < sv_capwr && sv_wrst[t] == sv_wrgen) return sv_wrmap[t];
    SvTm x = sv_tm[t]; int r = t;
    if (x.op != O_VAR && x.op != O_CONST) { int n = sv_arity(x.op), k[3] = { -1, -1, -1 }, ch = 0;
        for (int i = 0; i < n; i++) { k[i] = sv_wr_go(x.a[i]); ch |= k[i] != x.a[i]; }
        if (ch) r = sv_tmk(x.op, x.w, k[0], k[1], k[2], x.v); }
    if (t >= sv_capwr) { int nc = 2 * sv_ntm + 1024; sv_wrmap = realloc(sv_wrmap, nc * sizeof(int)); sv_wrst = realloc(sv_wrst, nc * sizeof(int)); memset(sv_wrst + sv_capwr, 0, (nc - sv_capwr) * sizeof(int)); sv_capwr = nc; }
    sv_wrst[t] = sv_wrgen; sv_wrmap[t] = r; return r;
}
static int sv_th_shrink(int root) {
    sv_nwr = 0; if (getenv("PURE_SOLVER_NOSHRINK")) return root;
    sv_ufgen++; sv_ntcone = 0; sv_cone_go(root);
    for (int i = 0; i < sv_ntcone; i++) sv_ufbad[sv_tcone[i]] = 0;
    for (int i = 0; i < sv_ntcone; i++) { int t = sv_tcone[i]; SvTm x = sv_tm[t]; int n = sv_arity(x.op);
        if (x.op == O_ITE && x.w) { sv_uf_data(t, x.a[1]); sv_uf_data(t, x.a[2]); continue; }
        if ((x.op == O_EQ || x.op == O_SLT || x.op == O_ULT) && sv_tm[x.a[0]].w) { sv_uf_data(x.a[0], x.a[1]); continue; }
        for (int j = 0; j < n; j++) if (sv_tm[x.a[j]].w) sv_uf_bad(x.a[j]);
        if (x.w && x.op != O_VAR && x.op != O_CONST) sv_uf_bad(t); }
    int *nv = xcalloc(sv_ntcone, sizeof(int)); /* per class root (by cone position): variable count */
    int *pos = xmalloc(sv_ntcone * sizeof(int)); (void)pos;
    /* count variables per class: index classes by their root term through a small hash */
    int hc = 1; while (hc < 2 * sv_ntcone + 2) hc *= 2; int *hk = xmalloc(hc * sizeof(int)), *hv = xcalloc(hc, sizeof(int)); memset(hk, -1, hc * sizeof(int));
    for (int i = 0; i < sv_ntcone; i++) { int t = sv_tcone[i]; if (sv_tm[t].op != O_VAR || !sv_tm[t].w) continue; int r = sv_uf_find(t);
        u64 h = fmix((u64)r) & (hc - 1); while (hk[h] >= 0 && hk[h] != r) h = (h + 1) & (hc - 1); hk[h] = r; hv[h]++; }
    sv_wrgen++; int any = 0;
    for (int i = 0; i < sv_ntcone; i++) { int t = sv_tcone[i]; if (sv_tm[t].op != O_VAR || !sv_tm[t].w) continue; int r = sv_uf_find(t);
        if (sv_ufbad[r]) continue; u64 h = fmix((u64)r) & (hc - 1); while (hk[h] != r) h = (h + 1) & (hc - 1);
        int w = sv_tm[t].w, k = 2; u64 need = sv_ufmax[r] + (u64)hv[h] + 1; if (sv_ufmax[r] >= (1ULL << 40)) continue;
        while (k < 64 && (1ULL << (k - 1)) < need) k++;
        if (k + 8 > w) continue;
        int nvv = sv_newvar(k), e = sv_tmk(O_SEXT, w, nvv, -1, -1, 0);
        if (t >= sv_capwr) { int nc = 2 * sv_ntm + 1024; sv_wrmap = realloc(sv_wrmap, nc * sizeof(int)); sv_wrst = realloc(sv_wrst, nc * sizeof(int)); memset(sv_wrst + sv_capwr, 0, (nc - sv_capwr) * sizeof(int)); sv_capwr = nc; }
        sv_wrst[t] = sv_wrgen; sv_wrmap[t] = e; any = 1;
        sv_push(&sv_wrold, &sv_nwr, t); sv_nwr--; sv_push(&sv_wrnew, &sv_nwr, nvv); }
    if (sv_stats) { int nvar = 0, maxk = 0; for (int i = 0; i < sv_ntcone; i++) nvar += sv_tm[sv_tcone[i]].op == O_VAR && sv_tm[sv_tcone[i]].w;
        for (int i = 0; i < sv_nwr; i++) if (sv_tm[sv_wrnew[i]].w > maxk) maxk = sv_tm[sv_wrnew[i]].w;
        fprintf(stderr, "own solver: %d of %d bit-vector variables reduced to <= %d bits\n", sv_nwr, nvar, maxk); }
    free(nv); free(pos); free(hk); free(hv);
    return any ? sv_wr_go(root) : root;
}
/* the original variables' values in a model of the reduced query */
static void sv_th_model_fix(void) {
    for (int i = 0; i < sv_nwr; i++) { SvTm o = sv_tm[sv_wrold[i]], n = sv_tm[sv_wrnew[i]];
        if (o.v < (u64)sv_nmodel && n.v < (u64)sv_nmodel) sv_model[o.v] = (u64)sv_sx(sv_model[n.v], n.w) & sv_mask(o.w); }
}
