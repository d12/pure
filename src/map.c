/* pure map: the program as an agent plans against it (docs/language.md, "Finding your way").
 *   pure map FILES             one line per definition of the files named (not those their "; load:" lines add):
 *                              line, name, parameters, result, the header's comment, how many definitions use it;
 *                              forms that expand to several definitions (tables, migrations) on one line
 *   pure map FILES NAME...     per name: where, its source, every use (file:line and the line), what it uses,
 *                              the tests and claims that reach it, and the commands that run exactly those
 *   NAME ending in '.' or '*': the index lines of every name with that prefix; a name that does not exist lists
 *   the names containing it.
 * Reach is static (the transitive callers), so it covers every test whose result an edit of NAME could change;
 * selection after the edit (traces) reruns a subset of it. */
static int map_named(int fi, char **named, int nn) { /* file index fi (0-based) was given on the command line */
    char a[PATH_MAX], b[PATH_MAX]; if (!realpath(ld_paths[fi], a)) return 0;
    for (int i = 0; i < nn; i++) if (realpath(named[i], b) && !strcmp(a, b)) return 1;
    return 0;
}
/* the spans of the top-level elements of the form starting at s (s[0] == '('); strings and comments skipped */
static int map_elems(const char *s, const char **st, int *ln, int max) {
    int n = 0, depth = 0; const char *p = s, *e0 = 0;
    for (; *p; p++) {
        char c = *p;
        if (c == ';') { while (*p && *p != '\n') p++; if (!*p) break; continue; }
        if (c == '"') { if (depth == 1 && !e0) e0 = p; for (p++; *p && *p != '"'; p++) if (*p == '\\' && p[1]) p++; if (!*p) break; continue; }
        if (c == '(') { depth++; if (depth == 2 && !e0) e0 = p; continue; }
        if (c == ')') { if (depth == 1 && e0) { if (n < max) { st[n] = e0; ln[n] = (int)(p - e0); } n++; e0 = 0; } depth--; if (depth == 1 && e0) { if (n < max) { st[n] = e0; ln[n] = (int)(p + 1 - e0); } n++; e0 = 0; } if (depth == 0) break; continue; }
        if (depth == 1) { if (c == ' ' || c == '\t' || c == '\n' || c == '\r') { if (e0 && *e0 != '(' ) { if (n < max) { st[n] = e0; ln[n] = (int)(p - e0); } n++; e0 = 0; } }
            else if (!e0) e0 = p; }
    }
    return n;
}
static void map_put_squeezed(FILE *f, const char *s, int n, int cap) { /* whitespace runs (and comments) as one space, at most cap bytes */
    int w = 0, sp = 0, q = 0; for (int i = 0; i < n && w < cap; i++) { char c = s[i];
        if (c == '"') q = !q; else if (q && c == '\\' && i + 1 < n) { fputc(c, f); w++; c = s[++i]; }
        else if (!q && c == ';' && i > 0) { while (i + 1 < n && s[i + 1] != '\n') i++; sp = 1; continue; } if (c == '\n' || c == '\t' || c == '\r' || c == ' ') { sp = 1; continue; }
        if (sp && w) { fputc(' ', f); w++; } sp = 0; fputc(c, f); w++; }
    if (w >= cap) fputs("...", f);
}
static const char *map_comment(const char *src) { /* the comment on the header's first line, or 0 */
    int q = 0; for (const char *p = src; *p && *p != '\n'; p++) { if (*p == '"') q = !q; else if (*p == '\\' && q && p[1]) p++; else if (*p == ';' && !q) { p++; while (*p == ';' || *p == ' ') p++; return p; } }
    return 0;
}
static int map_users(int s) { int n = 0; for (int i = 0; i < nrdeps[s]; i++) { Def *c = defs[rdeps[s][i]]; if (c && c->kind != D_TEST && c->kind != D_PROVE) n++; } return n; }
static const char *map_kind(Def *d) { return d->kind == D_TEST ? "test" : d->kind == D_PROVE ? (d->sumof ? "summary" : "claim") : d->kind == D_REC ? (d->nv ? "sum" : "rec") : d->kind == D_CONTRACT ? "contract" : "def"; }
static void map_line(Def *d) { /* one index line */
    const char *st[8]; int ln[8]; int ne = d->src ? map_elems(d->src, st, ln, 8) : 0; int fi = def_file ? def_file[d->sym] : 0;
    printf("%s:%d %s %s", fi ? ld_paths[fi - 1] : "?", d->line, map_kind(d), sym_name[d->sym]);
    if (d->kind == D_FN && ne >= 4) { printf(" "); map_put_squeezed(stdout, st[2], ln[2], 200); printf(" -> "); if (ne >= 5) map_put_squeezed(stdout, st[3], ln[3], 80); else printf("int"); }
    else if (d->kind == D_REC && ne >= 3) { int e = 0, q = 0, dep = 0; for (const char *p = d->src; *p; p++, e++) { if (*p == '"') q = !q; else if (*p == '\\' && q) { p++; e++; } else if (!q && *p == ';') { while (p[1] && p[1] != '\n') { p++; e++; } } else if (!q && *p == '(') dep++; else if (!q && *p == ')' && --dep == 0) break; }
        printf(" "); map_put_squeezed(stdout, st[2], (int)(d->src + e - st[2]), 600); }
    else if (d->kind == D_PROVE && d->sumof) printf(" of %s", sym_name[d->sumof - 1]);
    if (d->kind != D_TEST && d->kind != D_PROVE) { int u = map_users(d->sym); if (u) printf("  <-%d", u); }
    const char *c = d->src ? map_comment(d->src) : 0; if (c) { printf("  ; "); int k = 0; while (c[k] && c[k] != '\n') k++; map_put_squeezed(stdout, c, k, 160); }
    putchar('\n');
}
static int *map_reach(int s, int *n) { /* every definition that reaches s through calls (s included), breadth first */
    static u8 *seen; static int *q; if (!seen) { seen = xcalloc(MAXSYM, 1); q = xmalloc(MAXSYM * sizeof(int)); } else memset(seen, 0, MAXSYM);
    int h = 0, t = 0; q[t++] = s; seen[s] = 1;
    while (h < t) { int x = q[h++]; for (int i = 0; i < nrdeps[x]; i++) { int c = rdeps[x][i]; if (!seen[c] && defs[c]) { seen[c] = 1; q[t++] = c; } } }
    *n = t; return q;
}
static int map_ident(char c) { return c && !strchr(" \t\r\n()\"';", c); }
static void map_uses(int s) { /* each line of each user's source naming s */
    const char *nm = sym_name[s]; size_t k = strlen(nm); int shown = 0;
    for (int i = 0; i < nrdeps[s]; i++) { Def *c = defs[rdeps[s][i]]; if (!c || !c->src) continue; int fi = def_file ? def_file[c->sym] : 0;
        const char *ls = c->src; int line = c->line, last = -1;
        for (const char *p = c->src; *p; p++) { if (*p == '\n') { line++; ls = p + 1; continue; }
            if (!strncmp(p, nm, k) && (p == c->src || !map_ident(p[-1])) && (!map_ident(p[k]) || p[k] == '<') && line != last) { last = line;
                const char *le = strchr(ls, '\n'); int n = le ? (int)(le - ls) : (int)strlen(ls), off = (int)(p - ls), a = off > 70 ? off - 70 : 0;
                printf("  %s:%d %s: %s", fi ? ld_paths[fi - 1] : "?", line, sym_name[c->sym], a ? "..." : ""); map_put_squeezed(stdout, ls + a, n - a, 180); putchar('\n'); shown++; } } }
    if (!shown && nrdeps[s]) printf("  (only in generated code)\n");
}
/* lines of users' sources containing pat (and, if pat2, also pat2): construction sites, field reads */
static int map_grep(int s, const char *pat, const char *pat2, int cap) {
    int shown = 0;
    for (int i = 0; i < nrdeps[s]; i++) { Def *c = defs[rdeps[s][i]]; if (!c || !c->src) continue; int fi = def_file ? def_file[c->sym] : 0;
        const char *ls = c->src; int line = c->line;
        for (;;) { const char *le = strchr(ls, '\n'); int n = le ? (int)(le - ls) : (int)strlen(ls); char *t = strndup(ls, n); char *h = strstr(t, pat);
            if (h && (!pat2 || strstr(t, pat2)) && !map_ident(h[strlen(pat)])) { if (shown < cap) { int off = (int)(h - t), a = off > 70 ? off - 70 : 0;
                    printf("  %s:%d %s: %s", fi ? ld_paths[fi - 1] : "?", line, sym_name[c->sym], a ? "..." : ""); map_put_squeezed(stdout, t + a, n - a, 180); putchar('\n'); } shown++; }
            free(t); if (!le) break; ls = le + 1; line++; } }
    if (shown > cap) printf("  ... %d more\n", shown - cap);
    return shown;
}
static void map_names(int *v, int n, const char *label) {
    printf("%s (%d):", label, n); for (int i = 0; i < n; i++) printf(" %s", sym_name[v[i]]); putchar('\n');
}
static void map_detail(int s, char **named, int nn) {
    Def *d = defs[s]; int fi = def_file ? def_file[s] : 0;
    printf("== %s %s %s:%d\n", map_kind(d), sym_name[s], fi ? ld_paths[fi - 1] : "?", d->line);
    if (d->src) { const char *p = d->src; int lines = 0; while (*p && lines < 60) { const char *e = strchr(p, '\n'); int n = e ? (int)(e - p) : (int)strlen(p); printf("  %.*s\n", n, p); lines++; if (!e) break; p = e + 1; } if (*p && lines == 60) printf("  ...\n"); }
    if (d->kind == D_REC && d->nv) { printf("variants:"); for (int v = 0; v < d->nv; v++) printf(" %s", sym_name[d->vname[v]]); putchar('\n'); }
    if (d->kind == D_REC) { char p1[600], p2[600]; int nu = 0; for (int i = 0; i < nrdeps[s]; i++) if (defs[rdeps[s][i]] && defs[rdeps[s][i]]->kind != D_TEST && defs[rdeps[s][i]]->kind != D_PROVE) nu++;
        printf("used by %d definitions (pure map FILES %s.FIELD: one field's reads and writes)\n", nu, sym_name[s]);
        if (!d->nv) { snprintf(p1, sizeof p1, "(new %s", sym_name[s]); printf("built by (new %s ...), fields in order:\n", sym_name[s]); map_grep(s, p1, 0, 40); }
        else { snprintf(p1, sizeof p1, "(case %s", sym_name[s]); printf("cased:\n"); map_grep(s, p1, 0, 40); snprintf(p2, sizeof p2, "(make %s", sym_name[s]); printf("made:\n"); map_grep(s, p2, 0, 40); } }
    else { printf("used by %d:\n", nrdeps[s]); map_uses(s); }
    if (d->ncallees) { printf("uses (%d):", d->ncallees); for (int i = 0; i < d->ncallees; i++) { int c = d->callees[i], f = def_file ? def_file[c] : 0;
            if (f && map_named(f - 1, named, nn) && defs[c]) printf(" %s(%s:%d)", sym_name[c], ld_paths[f - 1], defs[c]->line); else printf(" %s", sym_name[c]); } putchar('\n'); }
    int n, *r = map_reach(s, &n); int *ts = xmalloc((n + 1) * sizeof(int)), *cs = xmalloc((n + 1) * sizeof(int)), *ss = xmalloc((n + 1) * sizeof(int)), nt = 0, nc = 0, nsum = 0;
    for (int i = 0; i < n; i++) { Def *x = defs[r[i]]; if (x->kind == D_TEST) ts[nt++] = r[i]; else if (x->kind == D_PROVE) { if (x->sumof == s + 1) ss[nsum++] = r[i]; else cs[nc++] = r[i]; } }
    if (nsum) map_names(ss, nsum, "summaries of it");
    map_names(ts, nt, "tests reaching it"); map_names(cs, nc, "claims reaching it");
    if (!nt && d->kind != D_TEST && d->kind != D_PROVE) printf("(no loaded test reaches it: if the tests live in another file, name that file, e.g. an app's test.pure)\n");
    Buf f = { 0 }; for (int i = 0; i < nn; i++) bprintf(&f, " %s", named[i]); bput(&f, "", 1);
    if (nt) { printf("run them: PURE_TEST_ONLY="); for (int i = 0; i < nt; i++) printf("%s%s", i ? "," : "", sym_name[ts[i]]); printf(" build/pure test%s\n", f.p); }
    if (nc + nsum) { printf("prove them: PURE_PROVE_ONLY="); int k = 0; for (int i = 0; i < nsum; i++) printf("%s%s", k++ ? "," : "", sym_name[ss[i]]); for (int i = 0; i < nc; i++) printf("%s%s", k++ ? "," : "", sym_name[cs[i]]); printf(" build/pure prove%s\n", f.p); }
    free(f.p); free(ts); free(cs); free(ss);
}
static int map_near(int fi, char **named, int nn) { /* fi was named, or sits in the directory of a named file (an app's other parts) */
    if (map_named(fi, named, nn)) return 1; char a[PATH_MAX], b[PATH_MAX]; if (!realpath(ld_paths[fi], a)) return 0; char *s = strrchr(a, '/'); if (!s) return 0; *s = 0;
    for (int i = 0; i < nn; i++) if (realpath(named[i], b)) { char *t = strrchr(b, '/'); if (t) { *t = 0; if (!strcmp(a, b)) return 1; } }
    return 0;
}
static void map_strings(const char *q, char **named, int nn) { /* "TEXT: every line whose string literal holds TEXT (key tables, action words, labels) */
    int shown = 0;
    for (int i = 0; i < nall; i++) { Def *d = defs[all_syms[i]]; int fi = def_file && d ? def_file[d->sym] - 1 : -1; if (fi < 0 || !d->src || !map_near(fi, named, nn)) continue;
        if (d->src[0] == '(' && strncmp(d->src, "(def", 4) && strncmp(d->src, "(test", 5) && strncmp(d->src, "(prove", 6) && strncmp(d->src, "(summary", 8)) continue; /* generated text of a table form */
        const char *ls = d->src; int line = d->line, last = -1, inq = 0;
        for (const char *p = d->src; *p; p++) {
            if (*p == '\n') { line++; ls = p + 1; continue; }
            if (*p == '\\' && inq && p[1]) { p++; continue; }
            if (*p == '"') { inq = !inq; continue; }
            if (inq && line != last && !strncmp(p, q, strlen(q))) { last = line; const char *le = strchr(ls, '\n'); int n = le ? (int)(le - ls) : (int)strlen(ls), off = (int)(p - ls), a = off > 80 ? off - 80 : 0;
                printf("  %s:%d %s: %s", ld_paths[fi], line, sym_name[d->sym], a ? "..." : ""); map_put_squeezed(stdout, ls + a, n - a, 200); putchar('\n'); shown++; } } }
    if (!shown) printf("  none\n");
}
static void map_notes(char **named, int nn) { /* an app's NOTES.md (how it is wired, change recipes), once per directory */
    char seen[16][PATH_MAX]; int ns = 0;
    for (int i = 0; i < nn; i++) { char d[PATH_MAX]; snprintf(d, sizeof d, "%s", named[i]); char *s = strrchr(d, '/'); if (s) *s = 0; else strcpy(d, ".");
        int dup = 0; for (int k = 0; k < ns; k++) dup |= !strcmp(seen[k], d); if (dup || ns == 16) continue; snprintf(seen[ns++], PATH_MAX, "%s", d);
        char n[PATH_MAX + 16]; snprintf(n, sizeof n, "%s/NOTES.md", d); if (access(n, R_OK) == 0) printf("notes: %s (read it first: how this app is wired, recipes for common changes)\n", n); }
}
static int map_main(int argc, char **argv, char **named, int nn) { /* argv[3..]: names */
    map_notes(named, nn);
    if (argc <= 3) { /* the index */
        int last_f = -1, last_l = -1, gn = 0; Buf g = { 0 }; int *tests = xmalloc((nall + 1) * sizeof(int)), nt = 0, tf = -1;
        #define MAP_GFLUSH() do { if (gn > 1) { printf("%s:%d form: ", ld_paths[last_f], last_l); const char *ls = ld_file[last_f].t; int L = 1; for (const char *p = ls; *p && L < last_l; p++) if (*p == '\n') { L++; ls = p + 1; } \
            const char *le = strchr(ls, '\n'); map_put_squeezed(stdout, ls, le ? (int)(le - ls) : (int)strlen(ls), 200); printf("\n  => %d definitions:%s\n", gn, g.p); } g.n = 0; gn = 0; } while (0)
        #define MAP_TFLUSH() do { if (nt) { printf("%s tests (%d):", ld_paths[tf], nt); for (int k = 0; k < nt; k++) printf(" %s", sym_name[tests[k]]); putchar('\n'); nt = 0; } } while (0)
        Def **one = 0;
        for (int i = 0; i < nall; i++) { Def *d = defs[all_syms[i]]; int fi = def_file ? def_file[d->sym] - 1 : -1; if (fi < 0 || !map_named(fi, named, nn)) continue;
            if (d->kind == D_TEST) { if (tf != fi) { MAP_TFLUSH(); tf = fi; } tests[nt++] = d->sym; continue; }
            if (fi != last_f || d->line != last_l) { if (gn == 1 && one) map_line(*one); MAP_GFLUSH(); last_f = fi; last_l = d->line; }
            gn++; { static int first; if (gn == 1) first = d->sym; size_t fl = strlen(sym_name[first]);
                if (gn > 1 && !strncmp(sym_name[d->sym], sym_name[first], fl) && sym_name[d->sym][fl] == '.') bprintf(&g, " .%s", sym_name[d->sym] + fl + 1); else bprintf(&g, " %s", sym_name[d->sym]); } bput(&g, "", 1); g.n--; static Def *keep; keep = d; one = &keep; }
        if (gn == 1 && one) map_line(*one); MAP_GFLUSH(); MAP_TFLUSH();
        #undef MAP_GFLUSH
        #undef MAP_TFLUSH
        free(tests); free(g.p); return 0; }
    for (int a = 3; a < argc; a++) { const char *q = argv[a]; size_t k = strlen(q);
        if (k > 1 && q[0] == '"') { printf("== strings holding %s\n", q + 1); map_strings(q + 1, named, nn); continue; }
        if (k && (q[k - 1] == '.' || q[k - 1] == '*')) { size_t m = q[k - 1] == '*' ? k - 1 : k;
            for (int i = 0; i < nall; i++) { Def *d = defs[all_syms[i]]; if (d && !strncmp(sym_name[d->sym], q, m)) map_line(d); } continue; }
        int s = intern(q, k);
        if (!defs[s]) { int done = 0; for (size_t j = k; j > 0 && !done; j--) if (q[j - 1] == '.') { int r = intern(q, j - 1); Def *R = defs[r]; if (!R || R->kind != D_REC || R->nv) continue;
                int f = intern(q + j, k - j), has = 0; for (int x = 0; x < R->nf; x++) has |= R->fname[x] == f; if (!has) continue; done = 1; char p1[600], p2[600];
                printf("== field %s of rec %s\nread (. %s %s ...):\n", q + j, sym_name[r], sym_name[r], q + j); snprintf(p1, sizeof p1, "(. %s %s", sym_name[r], q + j); map_grep(r, p1, 0, 80);
                printf("replaced (with %s ... (%s ...)):\n", sym_name[r], q + j); snprintf(p1, sizeof p1, "(with %s", sym_name[r]); snprintf(p2, sizeof p2, "(%s ", q + j); map_grep(r, p1, p2, 80); }
            if (done) continue; }
        if (!defs[s]) { printf("no definition %s; names containing it:", q); int c = 0;
            for (int i = 0; i < nall && c < 40; i++) if (strstr(sym_name[all_syms[i]], q)) { printf(" %s", sym_name[all_syms[i]]); c++; } printf(c ? "\n" : " none\n"); continue; }
        map_detail(s, named, nn); }
    return 0;
}
