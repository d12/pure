/* ------------------------------------------------------------ pure serve --reload: hot reload for development (docs/reload.md)
 * Every worker watches the files it loaded (kernel file events where there are any, os_watch_*, with a look at every
 * file once a second; otherwise a stat every --reload-ms, default 20) and, when their content changes, applies the
 * change the way `pure session` applies an edit: only the forms in the bytes that differ from the loaded text are
 * parsed (store.c keeps where each form sits, LdFile), only definitions
 * whose shallow hash changed are installed (one put_group: all or none, checked with every user), only those are
 * compiled, inlining callers are rebuilt, and each slot is one pointer store.  A worker is one thread and reloads
 * between calls, so every request, tick and push after the reload runs the new code and none runs a mixture.
 * A rejected reload (a syntax or type error, a call to a removed definition, a changed table layout, a change to a
 * record the host binds) leaves the store, the code and the slots as they were: the old version keeps serving.
 *
 * The app version is the hash of the files' contents (files_version, `pure version FILES`).  The framer may name the
 * version a message needs, `want` (a hex prefix of at least 8 digits, or "latest": whatever the files hold now).
 * The host checks the files at once, so a save that finished before the message arrived is always seen; a version
 * not on disk yet parks the message until a reload makes it live.  A message never waits for a version that cannot
 * come: one that was rejected, or that was live and has been passed (the files moved on: the later version runs),
 * is decided at once from a history the workers share, and an unknown one waits at most --reload-wait-ms.  A message
 * that cannot run is answered by --trap with the input's `stale` field saying why. */
static int rl_on, rl_poll = 20, rl_wait = 2000; static double rl_last; /* rl_on: 1 --reload (follow the files), 2 --swap (production: look only when told, SIGHUP) */
static volatile sig_atomic_t rl_hup; static void rl_hup_sig(int sig) { (void)sig; rl_hup = 1; }
static H rl_live, rl_tried; static char rl_hex[33], rl_dhex[33]; static int rl_bad; static char rl_err[480];
static u64 rl_reloads, rl_rejects; static double rl_last_ms;
static H *rl_dfh; static char **rl_dtxt; static size_t *rl_dlen; static struct stat *rl_seen; /* the disk as last read */
typedef struct { char hex[33]; int st; char err[480]; } RlEnt; /* st: 1 was live, 2 rejected */
typedef struct { u32 n; RlEnt e[256]; } RlHist; static RlHist *rl_hist; /* shared by the workers: one may see a version another missed */
static u8 *rl_bnd; /* 1: a record the host binds by field name; 2: a function the host calls */
static Conn **rl_park; static int rl_npark, rl_cpark;
/* kernel file events (os_watch_*): only files named by an event are looked at; every file is still looked at once
 * a second, which covers what events cannot see (a file reached through a symlink, a network file system) */
static int rl_wfd = -1, *rl_wd, rl_ndirty; static u8 *rl_dirty; static const char **rl_bname; static double rl_full; static Conn rl_wc;
static void rl_event(int wd, const char *name) {
    for (int i = 0; i < ld_n; i++) if (!rl_dirty[i] && (wd < 0 || (rl_wd[i] == wd && !strcmp(rl_bname[i], name)))) { rl_dirty[i] = 1; rl_ndirty++; }
}
static void rl_watch(int ep) { /* in each worker (after the fork: an inotify queue is drained by one reader) */
    if (rl_on != 1) return; rl_wfd = os_watch_open(); if (rl_wfd < 0) return;
    rl_wd = xmalloc(ld_n * sizeof(int)); rl_dirty = xcalloc(ld_n, 1); rl_bname = xmalloc(ld_n * sizeof(char *));
    for (int i = 0; i < ld_n; i++) { const char *p = ld_paths[i], *sl = strrchr(p, '/'); char d[4096];
        if (sl) snprintf(d, sizeof d, "%.*s", (int)(sl - p) ? (int)(sl - p) : 1, p); else snprintf(d, sizeof d, ".");
        rl_bname[i] = sl ? sl + 1 : p; rl_wd[i] = os_watch_dir(rl_wfd, d);
        if (rl_wd[i] < 0) { close(rl_wfd); rl_wfd = -1; return; } } /* cannot watch: poll as before */
    rl_event(-1, 0); /* a save between the load and the watch: look at everything once */
    if (ep >= 0) ev_add(ep, rl_wfd, OS_IN, &rl_wc);
}
static RlEnt *rl_find(const char *w, size_t n) {
    if (!rl_hist) return 0; u32 m = __atomic_load_n(&rl_hist->n, __ATOMIC_ACQUIRE); if (m > 256) m = 256;
    for (u32 i = 0; i < m; i++) { RlEnt *e = &rl_hist->e[i]; if (__atomic_load_n(&e->st, __ATOMIC_ACQUIRE) && !strncmp(e->hex, w, n)) return e; }
    return 0;
}
static void rl_note(const char *hex, int st, const char *why) {
    if (!rl_hist || rl_find(hex, 32)) return; RlEnt *e = &rl_hist->e[__atomic_fetch_add(&rl_hist->n, 1, __ATOMIC_ACQ_REL) % 256];
    __atomic_store_n(&e->st, 0, __ATOMIC_RELEASE); memcpy(e->hex, hex, 33); snprintf(e->err, sizeof e->err, "%s", why); __atomic_store_n(&e->st, st, __ATOMIC_RELEASE);
}
static void rl_bmark(Def *d, int k) { if (d) rl_bnd[d->sym] = k; }
static void rl_setup(void) {
    rl_bnd = xcalloc(MAXSYM, 1);
    Def *rs[] = { hst_in.r, hst_o.r, hst_to.r, hst_fo.r, hst_po.r, hst_cfr, tk_in.r, fl_ev, fl_nx }; for (size_t i = 0; i < sizeof rs / sizeof *rs; i++) rl_bmark(rs[i], 1);
    for (int i = 0; i < fl_nk; i++) { rl_bmark(fl_k[i].c, 1); rl_bmark(fl_k[i].req, 1); rl_bmark(fl_k[i].raw, 1); rl_bmark(fl_k[i].out, 1); if (fl_k[i].xin) rl_bmark(fl_k[i].xin->r, 1); }
    for (int i = 0; i < tk_nk; i++) { rl_bmark(tk_k[i].c, 1); rl_bmark(tk_k[i].req, 1); rl_bmark(tk_k[i].raw, 1); rl_bmark(tk_k[i].out, 1); if (tk_k[i].xin) rl_bmark(tk_k[i].xin->r, 1); }
    if (tk_h) { Def *R = defs[telem[tk_h->rty]]; rl_bmark(defs[telem[tk_h->pty[1]]], 1); rl_bmark(R, 1); if (tk_next >= 0) rl_bmark(defs[telem[R->fty[tk_next]]], 1); }
    Def *fs[] = { hst_h, hst_t, hst_f, tk_h, hst_p }; for (size_t i = 0; i < sizeof fs / sizeof *fs; i++) rl_bmark(fs[i], 2);
    rl_live = rl_tried = files_version(ld_fh, ld_n); hex_h(rl_live, rl_hex); memcpy(rl_dhex, rl_hex, 33);
    rl_hist = mmap(0, sizeof(RlHist), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0); if (rl_hist == MAP_FAILED) die("serve: cannot map the version history");
    rl_note(rl_hex, 1, "");
    if (!rl_on) return;
    rl_dfh = xmalloc(ld_n * sizeof(H)); memcpy(rl_dfh, ld_fh, ld_n * sizeof(H)); rl_seen = xmalloc(ld_n * sizeof(struct stat)); memcpy(rl_seen, ld_st, ld_n * sizeof(struct stat));
    rl_dtxt = xcalloc(ld_n, sizeof(char *)); rl_dlen = xcalloc(ld_n, sizeof(size_t));
}
static const char *rl_head(const char *s, size_t n, char *o) { size_t i = 0, k = 0; while (i < n && (s[i] == '(' || s[i] == ' ')) i++; while (i < n && k < 31 && s[i] != ' ' && s[i] != '\n' && s[i] != ')') o[k++] = s[i++]; o[k] = 0; return o; }
/* one reload: every file whose content differs from what is loaded, applied as one edit; 1 if it was installed */
static u8 *rl_chg; /* rl_own: types.c */ static int *rl_marks, rl_nmarks; static Def **rl_ds; static int rl_nd, rl_cd;
static Table rl_tb[16]; static int rl_ntb; static int rl_pf[256]; static const char *rl_pfs[256]; static size_t rl_pfn[256]; static int rl_pffi[256], *rl_pfsym[256], rl_pfns[256], rl_npf;
static Generic rl_gs[16]; static int rl_ngs, rl_gn0; /* templates a save replaced, and how many there were: put back if it is refused */
static jmp_buf rl_jb; static char rl_why[480];
#define RL_FAIL(...) do { snprintf(rl_why, sizeof rl_why, __VA_ARGS__); longjmp(rl_jb, 2); } while (0)
static void rl_add(Def *d, int fi, const u8 *isch) {
    if (rl_own[d->sym]) RL_FAIL("%s is defined twice", sym_name[d->sym]);
    int f = def_file[d->sym]; if (f && !isch[f - 1]) RL_FAIL("%s is already defined in %s (names are global across the files loaded)", sym_name[d->sym], ld_paths[f - 1]);
    rl_own[d->sym] = fi + 1; rl_marks[rl_nmarks++] = d->sym;
    if (rl_nd == rl_cd) { rl_cd = rl_cd ? 2 * rl_cd : 256; rl_ds = realloc(rl_ds, rl_cd * sizeof(Def *)); } rl_ds[rl_nd++] = d;
}
/* a form whose text is as loaded: its definition (or an expanding form's) stays, now owned by file fi at its new place */
static void rl_keep(int sym, const char *s0, size_t sn, int fi) {
    if (sym == -1) return;
    if (sym >= 0) { if (!defs[sym]) return; if (rl_own[sym]) RL_FAIL("%s is defined twice", sym_name[sym]); rl_own[sym] = fi + 1; rl_marks[rl_nmarks++] = sym; return; }
    int m = -2 - sym; LdForm *f = &ld_forms[m]; if (f->seen) RL_FAIL("a (%s ...) form appears twice", "table");
    if (rl_npf == 256) RL_FAIL("more than 256 table, codec, migration or cached forms changed at once"); f->seen = 1;
    for (int i = 0; i < f->nsyms; i++) if (defs[f->syms[i]]) { if (rl_own[f->syms[i]]) RL_FAIL("%s is defined twice", sym_name[f->syms[i]]); rl_own[f->syms[i]] = fi + 1; rl_marks[rl_nmarks++] = f->syms[i]; }
    rl_pf[rl_npf] = m; rl_pfs[rl_npf] = s0; rl_pfn[rl_npf] = sn; rl_pffi[rl_npf] = fi; rl_pfsym[rl_npf] = 0; rl_npf++;
}
/* the new index of each changed file, installed with the reload */
static LdFile *rl_nix; static u64 rl_parsed; static int *rl_dln, *rl_tail; static void (*rl_after)(int nc); static const char *rl_who = "pure serve";
static int *rl_mv, rl_nmv, rl_cmv; /* kept forms that moved within the changed span: symbol, new line (set on commit) */
static void rl_mvl(int sym, int line) { if (rl_nmv + 2 > rl_cmv) { rl_cmv = rl_cmv ? 2 * rl_cmv : 256; rl_mv = realloc(rl_mv, rl_cmv * sizeof(int)); } rl_mv[rl_nmv++] = sym; rl_mv[rl_nmv++] = line; }
static u64 rl_fh(const char *p, size_t n) { u64 h = 0xcbf29ce484222325ULL; for (size_t i = 0; i < n; i++) h = (h ^ (u8)p[i]) * 0x100000001b3ULL; return fmix(h); }
static void rl_ix(int fi, u64 off, size_t n, int sym) { ldf_add(&rl_nix[fi], (u32)off, (u32)n, sym); }
static int *rl_rm; static Def **rl_rmd; static int rl_nrm;
static void rl_detach(int s) { Def *d = defs[s]; for (int i = 0; i < d->ncallees; i++) del_rdep(d->callees[i], s);
    for (int i = 0; i < nall; i++) if (all_syms[i] == s) { all_syms[i] = all_syms[--nall]; break; } defs[s] = 0; }
static void rl_attach(int s, Def *d) { defs[s] = d; all_syms[nall++] = s; for (int i = 0; i < d->ncallees; i++) add_rdep(d->callees[i], s); }
static int rl_apply(int *nchanged, int *nremoved, int *nrebuilt) {
    if (!rl_own) { rl_own = xcalloc(MAXSYM, sizeof *rl_own); rl_chg = xcalloc(MAXSYM, 1); rl_nix = xcalloc(ld_n, sizeof *rl_nix); rl_dln = xcalloc(ld_n, sizeof(int)); rl_tail = xcalloc(ld_n, sizeof(int)); rl_marks = xmalloc(MAXSYM * sizeof(int)); rl_rm = xmalloc(MAXSYM * sizeof(int)); rl_rmd = xmalloc(MAXSYM * sizeof(Def *)); }
    static u8 *isch; if (!isch) isch = xcalloc(ld_n, 1); for (int i = 0; i < ld_n; i++) { isch[i] = !heq(rl_dfh[i], ld_fh[i]); rl_nix[i].nf = 0; rl_dln[i] = 0; }
    rl_ngs = 0; rl_gn0 = gen_n;
    rl_nmarks = rl_nd = rl_ntb = rl_npf = rl_nrm = 0; rl_parsed = 0; rl_nmv = 0; for (int k = 0; k < ld_nforms; k++) ld_forms[k].seen = 0;
    const char *srp = rp, *srend = rend; jmp_buf dj; volatile int ok = 0, nc = 0, attached = 1;
    int why = setjmp(rl_jb); /* 2: RL_FAIL */
    if (!why) why = setjmp(dj) ? 1 : 0; /* 1: die() while parsing */
    if (why) { die_jmp = 0; rl_base = rl_ptr = rl_end = 0; rl_path = 0; tb_editing = 0; tb_pending = -1; rp = srp; rend = srend; if (why == 1) snprintf(rl_err, sizeof rl_err, "%s", die_msg); else snprintf(rl_err, sizeof rl_err, "%s", rl_why); goto done; }
    die_jmp = &dj;
    /* parse what the changed files hold now: only the forms in the bytes that differ from the loaded text.  A form
     * before the first changed byte, or after the last one (shifted), has the text it had, so it makes the definition
     * it made: it is kept as it is, as a full parse would find (same shallow hash, nothing to install). */
    for (int fi = 0; fi < ld_n; fi++) { if (!isch[fi]) continue; set_fix_dir(ld_paths[fi]); const char *s = rl_dtxt[fi]; size_t m = rl_dlen[fi];
        LdFile *L = &ld_file[fi]; size_t n = L->n, lim = n < m ? n : m, p = 0, q = 0;
        while (p < lim && L->t[p] == s[p]) p++;
        while (q < lim - p && L->t[n - 1 - q] == s[m - 1 - q]) q++;
        int i0 = 0; while (i0 < L->nf && L->f[i0].off + L->f[i0].n <= p && L->t[L->f[i0].off + L->f[i0].n - 1] == ')') i0++;
        int j0 = i0; while (j0 < L->nf && L->f[j0].off < n - q) j0++; /* j0..: entirely in the unchanged tail */
        i64 dl = (i64)m - (i64)n; int nn = 0;
        for (int k = 0; k < i0; k++) { rl_keep(L->f[k].sym, s + L->f[k].off, L->f[k].n, fi); rl_ix(fi, L->f[k].off, L->f[k].n, L->f[k].sym); }
        size_t st0 = i0 ? L->f[i0 - 1].off + L->f[i0 - 1].n : 0; rp = s + st0; rend = s + m; int j = j0;
        rl_base = rl_ptr = s; rl_end = s + m; rl_line = 1; rl_path = ld_paths[fi]; /* diagnostics name the file and line */
        /* the definitions between the first and the last changed byte, by text: a save with edits far apart (a rename and
         * its uses) leaves most of them as they were, and those need no parse */
        static int *mid; static u32 mcap; u32 nm = 0; if (j0 - i0 > 8) { nm = 16; while (nm < 2 * (u32)(j0 - i0)) nm *= 2;
            if (nm > mcap) { mcap = nm; mid = realloc(mid, mcap * sizeof(int)); } for (u32 q = 0; q < nm; q++) mid[q] = -1;
            for (int k = i0; k < j0; k++) if (L->f[k].sym >= 0 && L->f[k].n >= 24 && L->t[L->f[k].off] == '(' && L->t[L->f[k].off + L->f[k].n - 1] == ')') { u32 q = rl_fh(L->t + L->f[k].off, 24) & (nm - 1); while (mid[q] >= 0) q = (q + 1) & (nm - 1); mid[q] = k; } }
        for (;;) { skipws(); if (rp >= rend) break; i64 pos = rp - s;
            while (j < L->nf && (i64)L->f[j].off + dl < pos) j++;
            if (j < L->nf && (i64)L->f[j].off + dl == pos) break; /* the rest of the file is as loaded */
            if (nm && *rp == '(' && rend - rp >= 24) { u64 h = rl_fh(rp, 24); for (u32 q = h & (nm - 1); mid[q] >= 0; q = (q + 1) & (nm - 1)) { LdIx *o = &L->f[mid[q]];
                    /* a balanced form ends at its own closing paren, so text equal to a loaded form is that form: kept unread */
                    if (o->n <= (size_t)(rend - rp) && !memcmp(L->t + o->off, rp, o->n)) { rl_keep(o->sym, rp, o->n, fi); rl_mvl(o->sym, src_line(rp)); rl_ix(fi, rp - s, o->n, o->sym); rp += o->n; goto next; } } }
            const char *s0 = rp; SX *x = readx(); size_t sn = rp - s0; nn++;
            const char *xh = x->k == 2 && x->n >= 1 && x->kid[0]->k == 1 ? sym_name[x->kid[0]->sym] : "";
            if (!strcmp(xh, "generic")) { int same = 0; for (int k = i0; k < j0 && !same; k++) same = L->f[k].sym == -1 && L->f[k].n == sn && !memcmp(L->t + L->f[k].off, s0, sn);
                if (!same) { /* a new or changed template: replaced (undone at done: if the save is refused), its existing instances re-made from it */
                    SX *b = x->n == 3 ? x->kid[2] : NULL; int nm = b && b->k == 2 && b->n >= 2 && b->kid[1]->k == 1 ? b->kid[1]->sym : -1;
                    if (nm < 0) RL_FAIL("%s:%d: (generic (T ...) FORM)", ld_paths[fi], src_line(s0));
                    Generic *G = gen_find(sym_name[nm], strlen(sym_name[nm])); if (G) { if (rl_ngs == 16) RL_FAIL("more than 16 templates changed at once"); rl_gs[rl_ngs++] = *G; }
                    gen_editing = 1; gen_register(x); gen_editing = 0;
                    Buf g = { 0 }; gen_reinstance(nm, &g); const char *r2 = rp, *e2 = rend; rp = g.p; rend = g.p + g.n; /* g.p stays: defs point into it */
                    for (;;) { skipws(); if (rp >= rend) break; Def *d = parse_def(readx()); /* an instance keeps the file that first named it */
                        if (rl_own[d->sym]) RL_FAIL("%s is defined twice", sym_name[d->sym]); rl_own[d->sym] = def_file[d->sym] ? def_file[d->sym] : fi + 1; rl_marks[rl_nmarks++] = d->sym;
                        if (rl_nd == rl_cd) { rl_cd = rl_cd ? 2 * rl_cd : 256; rl_ds = realloc(rl_ds, rl_cd * sizeof(Def *)); } rl_ds[rl_nd++] = d; }
                    rp = r2; rend = e2; }
                rl_ix(fi, s0 - s, sn, -1); continue; }
            if (!wide_def(x) && strcmp(xh, "table") && strcmp(xh, "codec") && strcmp(xh, "migration") && strcmp(xh, "cached")) { Def *d = parse_def(x); mod_check(fi, d->sym); rl_add(d, fi, isch); rl_ix(fi, s0 - s, sn, d->sym); continue; }
            int m2 = -1; for (int k = 0; k < ld_nforms && m2 < 0; k++) if (!ld_forms[k].seen && isch[ld_forms[k].fi] && ld_forms[k].n == sn && !memcmp(ld_forms[k].s, s0, sn)) m2 = k;
            if (m2 >= 0) { rl_keep(-2 - m2, s0, sn, fi); rl_ix(fi, s0 - s, sn, -2 - m2); continue; } /* unchanged: its definitions stay as they are, wherever it moved */
            if (strcmp(xh, "table")) RL_FAIL("a (%s ...) form changed: it is loaded once, so restart pure serve", xh);
            if (rl_npf == 256) RL_FAIL("more than 256 table, codec, migration or cached forms changed at once");
            /* a changed table: its definitions are reinstalled if the rows it stores keep their layout (validations, say) */
            tb_editing = 1; tb_pending = -1; Buf g = { 0 }; expand_form(x, &g); tb_editing = 0; Table t = tbls[tb_pending]; tb_pending = -1; /* g.p stays: defs point into it */
            Table *o = table_named(t.sym);
            if (!o) RL_FAIL("table %s is new: run pure migrate, then restart pure serve (docs/tables.md)", sym_name[t.sym]);
            if (!heq(o->layout, t.layout)) RL_FAIL("table %s changed its layout (fields, key or indexes): run pure migrate, then restart pure serve (docs/tables.md)", sym_name[t.sym]);
            if (rl_ntb == 16) RL_FAIL("more than 16 tables changed at once"); rl_tb[rl_ntb++] = t;
            int mt = -1; for (int k = 0; k < ld_nforms && mt < 0; k++) if (!ld_forms[k].seen && isch[ld_forms[k].fi]) for (int i = 0; i < ld_forms[k].nsyms; i++) if (ld_forms[k].syms[i] == t.sym) { mt = k; break; }
            if (mt < 0) RL_FAIL("table %s moved between files and changed in one save: restart pure serve", sym_name[t.sym]);
            ld_forms[mt].seen = 1; const char *r2 = rp, *e2 = rend; rp = g.p; rend = g.p + g.n; int a = rl_nd;
            for (;;) { skipws(); if (rp >= rend) break; SX *y = readx(); const char *yh = y->k == 2 && y->n >= 1 && y->kid[0]->k == 1 ? sym_name[y->kid[0]->sym] : "";
                if (!strcmp(yh, "codec") || !strcmp(yh, "table")) RL_FAIL("table %s expands to a (%s ...) form, which loads once: restart pure serve", sym_name[t.sym], yh);
                rl_add(parse_def(y), fi, isch); }
            rp = r2; rend = e2;
            int *ss = xmalloc((rl_nd - a + 1) * sizeof(int)); for (int i = a; i < rl_nd; i++) ss[i - a] = rl_ds[i]->sym;
            rl_pf[rl_npf] = mt; rl_pfs[rl_npf] = s0; rl_pfn[rl_npf] = sn; rl_pffi[rl_npf] = fi; rl_pfsym[rl_npf] = ss; rl_pfns[rl_npf] = rl_nd - a; rl_npf++;
            rl_ix(fi, s0 - s, sn, -2 - mt);
            next:; }
        { size_t oe = j < L->nf ? L->f[j].off : n, ne = j < L->nf ? (size_t)(L->f[j].off + dl) : m; int lo = 0, ln = 0; /* lines the kept tail moved by */
            for (size_t k = st0; k < oe; k++) lo += L->t[k] == '\n'; for (size_t k = st0; k < ne; k++) ln += s[k] == '\n'; rl_dln[fi] = ln - lo; rl_tail[fi] = j; }
        for (int k = j; k < L->nf; k++) { rl_keep(L->f[k].sym, s + L->f[k].off + dl, L->f[k].n, fi); rl_ix(fi, L->f[k].off + dl, L->f[k].n, L->f[k].sym); }
        rl_base = rl_ptr = rl_end = 0; rl_path = 0;
        rl_parsed += nn; }
    die_jmp = 0; rp = srp; rend = srend;
    for (int k = 0; k < ld_nforms; k++) if (isch[ld_forms[k].fi] && !ld_forms[k].seen) { char h[32]; RL_FAIL("a (%s ...) form was removed: it was loaded once, so restart pure serve", rl_head(ld_forms[k].s, ld_forms[k].n, h)); }
    /* what changed: definitions whose shallow hash differs (or that are new) */
    for (int i = 0; i < rl_nd; i++) { Def *d = rl_ds[i], *o = defs[d->sym];
        if (o && o->kind == d->kind && heq(o->sh, d->sh)) continue;
        if (o && rl_bnd[d->sym] == 1) RL_FAIL("%s changed, but the host binds it by field name: restart pure serve to change it", sym_name[d->sym]);
        if (o && rl_bnd[d->sym] == 2) { int same = o->kind == d->kind && o->np == d->np && o->rty == d->rty; for (int k = 0; same && k < d->np; k++) same = o->pty[k] == d->pty[k];
            if (!same) RL_FAIL("%s is called by the host: its parameters and result cannot change without a restart", sym_name[d->sym]); }
        rl_chg[d->sym] = 1; rl_ds[nc++] = d; }
    /* (zero T) and (with T ...) become T's fields when their form is parsed, and parsing saw the loaded T: with the changed records in
     * place, every form that names one is parsed again (a kept form joins what changed) */
    { int nz = nc, *rs = xmalloc((nz + 1) * sizeof(int)), nr = 0; Def **old = xmalloc((nz + 1) * sizeof(Def *));
      for (int i = 0; i < nz; i++) if (rl_ds[i]->kind == D_REC) { rs[nr] = rl_ds[i]->sym; old[nr] = defs[rs[nr]]; defs[rs[nr]] = rl_ds[i]; nr++; }
      for (int r = 0; r < nr; r++) { char nd[300], nw[300]; int ndn = snprintf(nd, sizeof nd, "(zero %s)", sym_name[rs[r]]), nwn = snprintf(nw, sizeof nw, "(with %s ", sym_name[rs[r]]); if (nwn >= (int)sizeof nw) continue;
        for (int fi = 0; fi < ld_n; fi++) { const char *t = isch[fi] ? rl_dtxt[fi] : ld_file[fi].t; LdFile *X = isch[fi] ? &rl_nix[fi] : &ld_file[fi]; if (!t) continue;
            for (int k = 0; k < X->nf; k++) { int sy = X->f[k].sym; if (sy < 0 || !rl_own[sy] || (!memmem(t + X->f[k].off, X->f[k].n, nd, ndn) && !memmem(t + X->f[k].off, X->f[k].n, nw, nwn))) continue;
                set_fix_dir(ld_paths[fi]); die_jmp = &dj; rp = t + X->f[k].off; rend = rp + X->f[k].n; rl_base = rl_ptr = t; rl_end = t + (isch[fi] ? rl_dlen[fi] : ld_file[fi].n); rl_path = ld_paths[fi];
                Def *d = parse_def(readx()); die_jmp = 0; rp = srp; rend = srend; rl_base = rl_ptr = rl_end = 0; rl_path = 0;
                if (rl_chg[sy]) { for (int q = 0; q < nc; q++) if (rl_ds[q]->sym == sy) rl_ds[q] = d; continue; }
                if (nc == rl_cd) { rl_cd = 2 * rl_cd; rl_ds = realloc(rl_ds, rl_cd * sizeof(Def *)); } /* past nc: only the unchanged, read no more */
                rl_chg[sy] = 1; rl_ds[nc++] = d; } } }
      for (int r = 0; r < nr; r++) defs[rs[r]] = old[r]; free(rs); free(old); }
    /* what was removed: nothing left may call it, and the host must not need it */
    for (int i = 0; i < nall; i++) { int s = all_syms[i], f = def_file[s]; if (!f || !isch[f - 1] || rl_own[s]) continue;
        { const char *nm = sym_name[s]; size_t n = strlen(nm); if (n && nm[n - 1] == '>' && strchr(nm, '<')) continue; } /* a generic's instance: made by the forms that name it, kept */
        if (rl_bnd[s]) RL_FAIL("%s was removed, but the host uses it", sym_name[s]); rl_rm[rl_nrm++] = s; }
    for (int i = 0; i < rl_nrm; i++) { int s = rl_rm[i]; for (int k = 0; k < nrdeps[s]; k++) { int u = rdeps[s][k]; if (!rl_chg[u] && !(def_file[u] && isch[def_file[u] - 1] && !rl_own[u])) RL_FAIL("%s was removed, but %s still uses it", sym_name[s], sym_name[u]); } }
    /* install: removed definitions leave the store first, so a changed user that still calls one is refused by the check */
    for (int i = 0; i < rl_nrm; i++) { rl_rmd[i] = defs[rl_rm[i]]; rl_detach(rl_rm[i]); } attached = 0;
    err_sym = -1;
    if (nc && !put_group(rl_ds, nc)) { for (int i = 0; i < rl_nrm; i++) rl_attach(rl_rm[i], rl_rmd[i]); attached = 1;
        if (err_sym >= 0) { int f = rl_own[err_sym] ? rl_own[err_sym] : def_file[err_sym], ln = err_line; if (!ln) for (int i = 0; i < nc; i++) if (rl_ds[i]->sym == err_sym) ln = rl_ds[i]->line; if (!ln && defs[err_sym]) ln = defs[err_sym]->line;
            if (f && ln) snprintf(rl_err, sizeof rl_err, "%s:%d: %s: %s", ld_paths[f - 1], ln, sym_name[err_sym], err); else snprintf(rl_err, sizeof rl_err, "%s: %s", sym_name[err_sym], err); } else snprintf(rl_err, sizeof rl_err, "%s", err); goto done; }
    /* compile what changed, rebuild what inlined it, point the slots at the new code */
    int nd0 = ndirty, rb0 = reinlined;
    for (int i = 0; i < nc; i++) { Def *d = rl_ds[i];
        if (d->fix) slots[0][d->sym] = (u64)d->code[0];
        else if (d->kind == D_FN) { code_for(d, 0); slots[0][d->sym] = (u64)d->code[0]; reinline(d->sym); }
        else if (d->kind == D_REC) { for (int k = 0; k < nrdeps[d->sym]; k++) { Def *u = defs[rdeps[d->sym][k]]; /* field offsets live in the users' code */
                if (u && u->kind == D_FN && !u->fix && u->code[0]) { code_for(u, 0); slots[0][u->sym] = (u64)u->code[0]; } }
            reinline(d->sym); } }
    (void)nd0; prod_sync(); *nrebuilt = reinlined - rb0;
    for (int i = 0; i < rl_ntb; i++) *table_named(rl_tb[i].sym) = rl_tb[i];
    for (int i = 0; i < rl_npf; i++) { LdForm *f = &ld_forms[rl_pf[i]]; f->fi = rl_pffi[i]; f->s = rl_pfs[i]; f->n = rl_pfn[i]; if (rl_pfsym[i]) { free(f->syms); f->syms = rl_pfsym[i]; f->nsyms = rl_pfns[i]; } }
    for (int i = 0; i < ld_n; i++) if (isch[i] && rl_dln[i]) for (int k = rl_tail[i]; k < ld_file[i].nf; k++) { int y = ld_file[i].f[k].sym; /* kept forms below an edit: their lines moved */
        if (y >= 0) { if (defs[y]) defs[y]->line += rl_dln[i]; } else if (y <= -2) { LdForm *f = &ld_forms[-2 - y]; for (int q = 0; q < f->nsyms; q++) if (defs[f->syms[q]] && !rl_chg[f->syms[q]]) defs[f->syms[q]]->line += rl_dln[i]; } }
    for (int i = 0; i < rl_nmv; i += 2) if (defs[rl_mv[i]]) defs[rl_mv[i]]->line = rl_mv[i + 1];
    /* the text a file had is freed: a definition keeps its own copy of its source (parse_def), a template its own text,
     * and every table, codec, migration or cached form of a changed file was seen again and now points into the new
     * text (rl_pf above), so nothing points into the old one.  Kept, it was a file's size per swap that changed it. */
    for (int i = 0; i < ld_n; i++) if (isch[i]) { LdFile *L = &ld_file[i], *N = &rl_nix[i]; LdIx *f = L->f; int c = L->cap;
        if (L->t != rl_dtxt[i]) free((char *)L->t);
        L->t = rl_dtxt[i]; L->n = rl_dlen[i]; L->f = N->f; L->nf = N->nf; L->cap = N->cap; N->f = f; N->cap = c; N->nf = 0; }
    for (int i = 0; i < rl_nrm; i++) def_file[rl_rm[i]] = 0;
    for (int i = 0; i < rl_nmarks; i++) def_file[rl_marks[i]] = rl_own[rl_marks[i]];
    memo_reset(); /* a cached function's results were F's before the edit */
    if (hst_dbon) db_serve_logged(); /* a rebuilt table.count-in (or nth-from, nth-before) got its compiled code back in its slot */
    Def **fs[] = { &hst_h, &hst_t, &hst_f, &tk_h, &hst_p }; for (size_t i = 0; i < sizeof fs / sizeof *fs; i++) if (*fs[i]) *fs[i] = defs[(*fs[i])->sym];
    ok = 1; *nchanged = nc; *nremoved = rl_nrm; attached = 1;
done:
    gen_editing = 0; if (!ok) { for (int i = rl_ngs - 1; i >= 0; i--) *gen_find(sym_name[rl_gs[i].sym], strlen(sym_name[rl_gs[i].sym])) = rl_gs[i]; gen_n = rl_gn0; }
    if (!attached) for (int i = 0; i < rl_nrm; i++) rl_attach(rl_rm[i], rl_rmd[i]);
    for (int i = 0; i < rl_nmarks; i++) { rl_own[rl_marks[i]] = 0; rl_chg[rl_marks[i]] = 0; }
    return ok;
}
/* look at the files (force: now; else at most every --reload-ms) and apply what changed */
static void rl_check(int force) {
    if (!rl_on) return; double t0 = now(); int full = 1;
    if (rl_wfd >= 0) { os_watch_read(rl_wfd, rl_event); full = (t0 - rl_full) >= 1.0; if (!full && !rl_ndirty) return; if (full) rl_full = t0; }
    else { if (!force && (t0 - rl_last) * 1e3 < rl_poll) return; }
    rl_last = t0; struct stat st; int any = 0;
    for (int i = 0; i < ld_n; i++) { if (!full && !rl_dirty[i]) continue; if (rl_dirty && rl_dirty[i]) { rl_dirty[i] = 0; rl_ndirty--; }
        if (stat(ld_paths[i], &st) || os_file_same(&st, &rl_seen[i])) continue; /* missing: mid-save; its next event (or the next full look) finds it */
        FILE *f = fopen(ld_paths[i], "rb"); if (!f) continue; fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        char *s = xmalloc(n + 1); if (n < 0 || fread(s, 1, n, f) != (size_t)n) { fclose(f); free(s); continue; } fclose(f); s[n] = 0;
        rl_seen[i] = st; H h = hbytes(s, n); if (heq(h, rl_dfh[i])) { free(s); continue; }
        { char *m0 = 0; size_t mn = n; s = mod_rewrite(s, &mn, &m0); n = (long)mn; if ((m0 == 0) != (ld_mod[i] == 0) || (m0 && strcmp(m0, ld_mod[i]))) { free(ld_mod[i]); ld_mod[i] = m0; } else free(m0); } /* the module form changed: every name changed too */
        if (rl_dtxt[i] && rl_dtxt[i] != ld_file[i].t) free(rl_dtxt[i]); /* a text read but never applied (refused, or passed by this one) */
        rl_dfh[i] = h; if (!heq(h, ld_fh[i])) { rl_dtxt[i] = s; rl_dlen[i] = n; } else { free(s); rl_dtxt[i] = 0; } /* kept while it differs: a later save of another file reloads it too */
        any = 1; }
    if (!any) return;
    H v = files_version(rl_dfh, ld_n); hex_h(v, rl_dhex);
    if (heq(v, rl_live)) { rl_bad = 0; rl_tried = v; return; } /* back to what is loaded */
    if (heq(v, rl_tried)) return;
    rl_tried = v; int nc = 0, nr = 0, nb = 0;
    int ok = rl_apply(&nc, &nr, &nb); double ms = (now() - t0) * 1e3; rl_last_ms = ms;
    if (ok) { for (int i = 0; i < ld_n; i++) ld_fh[i] = rl_dfh[i]; rl_live = v; memcpy(rl_hex, rl_dhex, 33); rl_bad = 0; rl_reloads++; rl_note(rl_hex, 1, "");
        if (rl_after) rl_after(nc);
        else if (!dbs_w) fprintf(stderr, "pure serve: reloaded %.12s: %llu forms parsed, %d definitions changed, %d removed, %d inlining callers rebuilt, in %.3f ms\n", rl_hex, (unsigned long long)rl_parsed, nc, nr, nb, ms); }
    else { rl_bad = 1; rl_rejects++; rl_note(rl_dhex, 2, rl_err);
        if (!dbs_w) fprintf(stderr, "%s: rejected %.12s (%s); still %s %.12s\n", rl_who, rl_dhex, rl_err, rl_after ? "at" : "serving", rl_hex); }
}
/* the framer asked for version w: 1 run the message, 0 park it, -1 answer it with --trap (why) */
static int rl_want(const char *w, size_t n, Conn *c, char *why, size_t wn) {
    if (rl_on == 2) { /* --swap: a request never makes the server read its files; the live version, or one it passed, runs */
        if (n == 6 && !memcmp(w, "latest", 6)) return 1;
        if (!strncmp(rl_hex, w, n)) return 1; RlEnt *e = rl_find(w, n);
        if (e && e->st == 2) { snprintf(why, wn, "version %.*s was not swapped in: %s; still serving %s", (int)n, w, e->err, rl_hex); return -1; }
        if (e) return 1; snprintf(why, wn, "version %.*s is not live (live version %s); pure serve --swap changes version only when told (SIGHUP)", (int)n, w, rl_hex); return -1; }
    if (n == 6 && !memcmp(w, "latest", 6)) {
        if (!rl_on) { snprintf(why, wn, "latest: pure serve runs without --reload, so it does not follow the files; live version %s", rl_hex); return -1; }
        rl_check(1); if (rl_bad) { snprintf(why, wn, "the files on disk (version %s) were not loaded: %s; still serving %s", rl_dhex, rl_err, rl_hex); return -1; }
        return 1; }
    int hex = n >= 8 && n <= 32; for (size_t i = 0; hex && i < n; i++) hex = (w[i] >= '0' && w[i] <= '9') || (w[i] >= 'a' && w[i] <= 'f');
    if (!hex) { snprintf(why, wn, "a wanted version is latest or 8 to 32 lowercase hex digits; live version %s", rl_hex); return -1; }
    if (!strncmp(rl_hex, w, n)) return 1;
    rl_check(1); if (!strncmp(rl_hex, w, n)) return 1;
    RlEnt *e = rl_find(w, n);
    if (e && e->st == 2) { snprintf(why, wn, "version %.*s was not loaded: %s; still serving %s", (int)n, w, e->err, rl_hex); return -1; }
    if (e) return 1; /* it was live and the files moved on: the later version runs */
    if (!rl_on) { snprintf(why, wn, "version %.*s is not live (live version %s), and pure serve runs without --reload", (int)n, w, rl_hex); return -1; }
    double t = now(); if (!c->park_t0) c->park_t0 = t;
    if ((t - c->park_t0) * 1e3 >= rl_wait) { snprintf(why, wn, "version %.*s did not appear within %d ms; live version %s, files on disk %s", (int)n, w, rl_wait, rl_hex, rl_dhex); return -1; }
    return 0;
}
static void rl_park_add(Conn *c) { if (c->parked) return; c->parked = 1;
    if (rl_npark == rl_cpark) { rl_cpark = rl_cpark ? 2 * rl_cpark : 64; rl_park = realloc(rl_park, rl_cpark * sizeof *rl_park); if (!rl_park) die("oom"); } rl_park[rl_npark++] = c; }
static void rl_park_del(Conn *c) { if (!c->parked) return; c->parked = 0; for (int i = 0; i < rl_npark; i++) if (rl_park[i] == c) { rl_park[i] = rl_park[--rl_npark]; return; } }
static void ready_add(Conn *c, int dead); static void run_conn(Conn *c);
static void fs_rescan(void);
static void rl_turn(void) { /* once per loop turn: look at the files; parked messages try again at every look */
    if (rl_on != 1) return; double t = now(); fs_rescan();
    if (rl_wfd >= 0) { H v = rl_live; rl_check(0); if (!rl_npark || (heq(v, rl_live) && (t - rl_last) * 1e3 < rl_poll)) return; rl_last = t; }
    else { if ((t - rl_last) * 1e3 < rl_poll) return; rl_check(0); }
    if (!rl_npark) return; int n = rl_npark; Conn **p = xmalloc(n * sizeof *p); memcpy(p, rl_park, n * sizeof *p);
    for (int i = 0; i < n; i++) p[i]->parked = 0; rl_npark = 0;
    for (int i = 0; i < n; i++) { run_conn(p[i]); ready_add(p[i], 0); }
    free(p);
}
static int rl_wait_ms(void) { if (rl_on != 1) return -1; double t = now();
    if (rl_wfd >= 0) { int w = 1000 - (int)((t - rl_full) * 1e3); if (rl_npark) { int p = rl_poll - (int)((t - rl_last) * 1e3); if (p < w) w = p; } return w < 0 ? 0 : w; } /* events wake the loop; parked messages still time out */
    int w = rl_poll - (int)((t - rl_last) * 1e3); return w < 0 ? 0 : w; }
