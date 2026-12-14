/* ------------------------------------------------------------ pure lsp: the language server (docs/tooling.md)
 * JSON-RPC over stdin/stdout.  Two halves:
 *   - What the text says, computed here from the formatter's tree (src/fmt.c), so it works on a file that does not
 *     load: every name with its position, resolved the way the compiler resolves it (a local of the innermost
 *     binder, else a global; `.x` in a (module P) file is P.x; generic instance names split at < , >).  Names are
 *     global and calls resolve statically by name, so a textual reference IS a reference: find-references and rename
 *     are exact, not a guess.  Records' fields and sums' variants are their own namespace and are never matched.
 *   - What the compiler says, from a forked child that loads the document's files (its `; load:` line, then
 *     itself) with the editor's unsaved text: the first parse/type error, each definition's signature and each
 *     local's type (for hover), and on save the document's tests (with the explanation of a failure that
 *     `pure test` prints) and then, in a second child, its claims.  Results reuse the code, test and proof caches
 *     ($PURE_CACHE), so a save reruns only what changed.  A child is killed when a newer edit supersedes it.
 * The server writes with write(2) only: a forked child must never flush a buffered copy of the channel. */
typedef struct J { u8 t; double num; char *s; int n; struct J **kid; char **key; } J; /* t: 0 null 1 bool 2 num 3 str 4 arr 5 obj */
static const char *jp, *je;
static void jws(void) { while (jp < je && (*jp == ' ' || *jp == '\t' || *jp == '\n' || *jp == '\r')) jp++; }
static void jput8(Buf *b, u32 c) { u8 o[4]; int n; if (c < 0x80) { o[0] = c; n = 1; } else if (c < 0x800) { o[0] = 0xc0 | c >> 6; o[1] = 0x80 | (c & 63); n = 2; }
    else if (c < 0x10000) { o[0] = 0xe0 | c >> 12; o[1] = 0x80 | ((c >> 6) & 63); o[2] = 0x80 | (c & 63); n = 3; } else { o[0] = 0xf0 | c >> 18; o[1] = 0x80 | ((c >> 12) & 63); o[2] = 0x80 | ((c >> 6) & 63); o[3] = 0x80 | (c & 63); n = 4; } bput(b, o, n); }
static u32 jhex4(void) { u32 v = 0; for (int i = 0; i < 4 && jp < je; i++, jp++) { char c = *jp; v = v * 16 + (c >= 'a' ? c - 'a' + 10 : c >= 'A' ? c - 'A' + 10 : c - '0'); } return v; }
static char *jstring(int *len) { Buf b = { 0 }; bput(&b, "", 0); jp++;
    while (jp < je && *jp != '"') { char c = *jp++; if (c != '\\') { bput(&b, &c, 1); continue; } if (jp >= je) break; c = *jp++;
        switch (c) { case 'n': c = '\n'; break; case 't': c = '\t'; break; case 'r': c = '\r'; break; case 'b': c = '\b'; break; case 'f': c = '\f'; break;
        case 'u': { u32 u = jhex4(); if (u >= 0xd800 && u < 0xdc00 && jp + 1 < je && jp[0] == '\\' && jp[1] == 'u') { jp += 2; u32 l = jhex4(); u = 0x10000 + ((u - 0xd800) << 10) + (l - 0xdc00); } jput8(&b, u); continue; } }
        bput(&b, &c, 1); }
    if (jp < je) jp++; if (len) *len = b.n; return b.p; }
static J *jval(void) {
    jws(); J *v = xcalloc(1, sizeof *v); if (jp >= je) return v;
    if (*jp == '{' || *jp == '[') { int obj = *jp++ == '{'; v->t = obj ? 5 : 4; int cap = 0;
        for (;;) { jws(); if (jp >= je) break; if (*jp == '}' || *jp == ']') { jp++; break; } if (*jp == ',') { jp++; continue; }
            if (v->n == cap) { cap = cap ? 2 * cap : 8; v->kid = realloc(v->kid, cap * sizeof(J *)); v->key = realloc(v->key, cap * sizeof(char *)); }
            char *k = 0; if (obj) { if (*jp != '"') break; k = jstring(0); jws(); if (jp < je && *jp == ':') jp++; }
            v->key[v->n] = k; v->kid[v->n++] = jval(); }
        return v; }
    if (*jp == '"') { v->t = 3; v->s = jstring(&v->n); return v; }
    if (*jp == 't' || *jp == 'f') { v->t = 1; v->num = *jp == 't'; while (jp < je && isalpha((u8)*jp)) jp++; return v; }
    if (*jp == 'n') { while (jp < je && isalpha((u8)*jp)) jp++; return v; }
    char *e; v->t = 2; v->num = strtod(jp, &e); jp = e > jp ? e : jp + 1; return v;
}
static void jfree(J *v) { if (!v) return; for (int i = 0; i < v->n && v->kid; i++) { jfree(v->kid[i]); if (v->key) free(v->key[i]); } free(v->kid); free(v->key); free(v->s); free(v); }
static J *jget(J *v, const char *k) { if (!v || v->t != 5) return 0; for (int i = 0; i < v->n; i++) if (!strcmp(v->key[i], k)) return v->kid[i]; return 0; }
static J *jpath(J *v, const char *p) { char k[64]; while (v && *p) { const char *d = strchr(p, '.'); size_t n = d ? (size_t)(d - p) : strlen(p); snprintf(k, sizeof k, "%.*s", (int)n, p); v = jget(v, k); p += n + (d != 0); } return v; }
static const char *jstr(J *v) { return v && v->t == 3 ? v->s : 0; }
static int jint(J *v, int dflt) { return v && v->t == 2 ? (int)v->num : dflt; }
static void jesc(Buf *b, const char *s, size_t n) { bput(b, "\"", 1);
    for (size_t i = 0; i < n; i++) { u8 c = s[i]; if (c == '"' || c == '\\') { char t[2] = { '\\', c }; bput(b, t, 2); } else if (c == '\n') bput(b, "\\n", 2); else if (c < 32) bprintf(b, "\\u%04x", c); else bput(b, &c, 1); }
    bput(b, "\"", 1); }
static void jescs(Buf *b, const char *s) { jesc(b, s, strlen(s)); }

/* ---- transport */
static void lsp_send(Buf *b) { char h[64]; int hn = snprintf(h, sizeof h, "Content-Length: %zu\r\n\r\n", b->n);
    const char *parts[2] = { h, b->p }; size_t lens[2] = { hn, b->n };
    for (int k = 0; k < 2; k++) { size_t o = 0; while (o < lens[k]) { ssize_t w = write(1, parts[k] + o, lens[k] - o); if (w <= 0) { if (errno == EINTR) continue; _exit(0); } o += w; } } }
static void lsp_reply(J *id, const char *result) { Buf b = { 0 }; bprintf(&b, "{\"jsonrpc\":\"2.0\",\"id\":");
    if (id && id->t == 3) jescs(&b, id->s); else bprintf(&b, "%lld", (long long)(id ? id->num : 0)); bprintf(&b, ",\"result\":"); bput(&b, result, strlen(result)); bput(&b, "}", 1); lsp_send(&b); free(b.p); }
static void lsp_error(J *id, int code, const char *msg) { Buf b = { 0 }; bprintf(&b, "{\"jsonrpc\":\"2.0\",\"id\":");
    if (id && id->t == 3) jescs(&b, id->s); else bprintf(&b, "%lld", (long long)(id ? id->num : 0)); bprintf(&b, ",\"error\":{\"code\":%d,\"message\":", code); jescs(&b, msg); bput(&b, "}}", 2); lsp_send(&b); free(b.p); }
static Buf lsp_in;
static J *lsp_read(void) { /* one message from lsp_in, or 0 if it is not all there yet */
    char *h = lsp_in.p; if (!h) return 0; char *end = strstr(h, "\r\n\r\n"); if (!end) return 0;
    long len = -1; for (char *l = h; l < end; ) { if (!strncasecmp(l, "content-length:", 15)) len = atol(l + 15); char *nl = strstr(l, "\r\n"); if (!nl) break; l = nl + 2; }
    size_t hl = end + 4 - h; if (len < 0 || lsp_in.n < hl + len) return 0;
    jp = h + hl; je = jp + len; J *m = jval(); memmove(lsp_in.p, lsp_in.p + hl + len, lsp_in.n - hl - len + 1); lsp_in.n -= hl + len; return m; }

/* ---- documents and the workspace */
static char lsp_root[4096];
typedef struct { int off, len, name, kind, bind, lo, hi, top; u8 shortf; } Occ; /* kind: 0 global use, 1 global definition, 2 local binder, 3 local use; top: the top-level form's name */
typedef struct { char *path, *text; size_t n; int open, ver; time_t mt; off_t sz; int parsed_ver; char mod[256]; Occ *o; int no, co; int *ls, nls; } FA;
static FA **fa; static int nfa; /* pointers: a request holds an FA * while others are added */
static void uri_path(const char *u, char *o, size_t on) { const char *s = !strncmp(u, "file://", 7) ? u + 7 : u; size_t k = 0;
    for (; *s && k + 1 < on; s++) { if (*s == '%' && isxdigit((u8)s[1]) && isxdigit((u8)s[2])) { char h[3] = { s[1], s[2], 0 }; o[k++] = (char)strtol(h, 0, 16); s += 2; } else o[k++] = *s; } o[k] = 0; }
static void path_uri(Buf *b, const char *p) { Buf u = { 0 }; bput(&u, "file://", 7);
    for (; *p; p++) { u8 c = *p; if (isalnum(c) || strchr("/-_.~", c)) bput(&u, &c, 1); else bprintf(&u, "%%%02X", c); } jesc(b, u.p, u.n); free(u.p); }
static FA *fa_get(const char *path, int create) {
    for (int i = 0; i < nfa; i++) if (!strcmp(fa[i]->path, path)) return fa[i];
    if (!create) return 0; fa = realloc(fa, (nfa + 1) * sizeof *fa); FA *f = fa[nfa++] = xcalloc(1, sizeof *f); f->path = strdup(path); f->parsed_ver = -1; return f; }
static int fa_load(FA *f) { /* current text: the editor's if open, else the disk's (re-read when it changed) */
    if (f->open) return 1; struct stat st; if (stat(f->path, &st)) return 0;
    if (f->text && st.st_mtime == f->mt && st.st_size == f->sz) return 1;
    FILE *h = fopen(f->path, "rb"); if (!h) return 0; Buf b = { 0 }; bput(&b, "", 0); char t[65536]; size_t k; while ((k = fread(t, 1, sizeof t, h)) > 0) bput(&b, t, k); fclose(h);
    free(f->text); f->text = b.p; f->n = b.n; f->mt = st.st_mtime; f->sz = st.st_size; f->ver++; return 1; }
static void fa_lines(FA *f) { free(f->ls); f->nls = 1; for (size_t i = 0; i < f->n; i++) f->nls += f->text[i] == '\n'; f->ls = xmalloc((f->nls + 1) * sizeof(int)); int k = 0; f->ls[k++] = 0; for (size_t i = 0; i < f->n; i++) if (f->text[i] == '\n') f->ls[k++] = i + 1; f->ls[k] = f->n + 1; }
static int fa_line_of(FA *f, int off) { int lo = 0, hi = f->nls - 1; while (lo < hi) { int m = (lo + hi + 1) / 2; if (f->ls[m] <= off) lo = m; else hi = m - 1; } return lo; } /* 0-based */
static int u16len(const char *s, int n) { int u = 0; for (int i = 0; i < n; i++) { u8 c = s[i]; if ((c & 0xc0) != 0x80) u += c >= 0xf0 ? 2 : 1; } return u; }
static void fa_pos(FA *f, int off, int *line, int *ch) { int l = fa_line_of(f, off); *line = l; *ch = u16len(f->text + f->ls[l], off - f->ls[l]); }
static int fa_off(FA *f, int line, int ch) { if (line < 0) return 0; if (line >= f->nls) return f->n; int o = f->ls[line], e = f->ls[line + 1] - 1, u = 0;
    while (o < e && u < ch) { u8 c = f->text[o]; int k = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 1; u += k == 4 ? 2 : 1; o += k; } return o; }
static void jrange(Buf *b, FA *f, int lo, int hi) { int l1, c1, l2, c2; fa_pos(f, lo, &l1, &c1); fa_pos(f, hi, &l2, &c2); bprintf(b, "{\"start\":{\"line\":%d,\"character\":%d},\"end\":{\"line\":%d,\"character\":%d}}", l1, c1, l2, c2); }

/* ---- names in the text */
static FA *rs_f; static const char *rs_base; static int rs_sc[4096], rs_scb[4096], rs_nsc, rs_top;
static int rs_kw(FN *h) { static const char *k[] = { "def", "prove", "test", "summary", "rec", "sum", "table", "migration", "codec", "cached", "contract", "generic", "module", "fixture",
        "let", "lets", "chain", "if", "and", "or", "for", "while", "arr", "bytes", "flat", "case", "with", "new", "make", ".", "db-fold", "zero", "cond", "arr-of", "str", 0 };
    for (int i = 0; k[i]; i++) if (fmt_is(h, k[i])) return i; return -1; }
static Occ *rs_add(int off, int len, int name, int kind) { FA *f = rs_f; if (f->no == f->co) { f->co = f->co ? 2 * f->co : 256; f->o = realloc(f->o, f->co * sizeof(Occ)); }
    Occ *o = &f->o[f->no++]; memset(o, 0, sizeof *o); o->off = off; o->len = len; o->name = name; o->kind = kind; o->bind = -1; o->top = rs_top; return o; }
static int rs_lit(const char *t, int n) { if (!n || t[0] == '"') return 1; double d; char b[64]; if (n < 63) { memcpy(b, t, n); b[n] = 0; if (float_lit(b, &d)) return 1; }
    int i = t[0] == '-' && n > 1; for (; i < n; i++) if (t[i] < '0' || t[i] > '9') break; if (i == n) return 1;
    return (n == 4 && !memcmp(t, "true", 4)) || (n == 5 && !memcmp(t, "false", 5)); }
static int rs_name(const char *t, int n, u8 *shortf) { /* the global name an atom (or a piece of one) means here */
    *shortf = 0; if (rs_f->mod[0] && n > 1 && t[0] == '.' && t[1] != '.' && !(t[1] >= '0' && t[1] <= '9')) { char b[1024]; int m = snprintf(b, sizeof b, "%s%.*s", rs_f->mod, n, t); *shortf = 1; return intern(b, m < (int)sizeof b ? m : (int)sizeof b - 1); }
    return intern(t, n); }
static void rs_global(FN *a, int kind) { /* NAME or NAME<A,B<C>>: each piece is a name */
    if (a->k != 0 || rs_lit(a->t, a->n)) return; const char *t = a->t; int n = a->n, s = 0;
    for (int i = 0; i <= n; i++) if (i == n || t[i] == '<' || t[i] == ',' || t[i] == '>') { if (i > s) { const char *p = t + s; int m = i - s;
            int builtin = (m == 3 && !memcmp(p, "int", 3)) || (m == 5 && !memcmp(p, "bytes", 5)) || (m == 2 && !memcmp(p, "db", 2)) || (m == 5 && !memcmp(p, "float", 5));
            if (!builtin) { u8 sf; int nm = rs_name(p, m, &sf); Occ *o = rs_add(p - rs_base, m, nm, s == 0 ? kind : 0); o->shortf = sf; } } s = i + 1; } }
static int rs_find(FN *a) { if (a->k != 0) return -1; int s = intern(a->t, a->n); for (int i = rs_nsc - 1; i >= 0; i--) if (rs_sc[i] == s) return rs_scb[i]; return -1; }
static void rs_bind(FN *a, FN *scope_lo, FN *scope_hi) { if (!a || a->k != 0 || rs_nsc >= 4096) return; Occ *o = rs_add(a->t - rs_base, a->n, intern(a->t, a->n), 2);
    o->lo = scope_lo ? scope_lo->t - rs_base : 0; o->hi = scope_hi ? scope_hi->e - rs_base : 0; o->bind = rs_f->no - 1; rs_sc[rs_nsc] = o->name; rs_scb[rs_nsc++] = rs_f->no - 1; }
static void rs_expr(FN *n);
static void rs_type(FN *n) { if (!n) return; if (n->k == 0) { int b = rs_find(n); if (b >= 0) { Occ *o = rs_add(n->t - rs_base, n->n, rs_f->o[b].name, 3); o->bind = b; } else rs_global(n, 0); return; }
    if (n->k == 1) for (int i = fmt_is(n->kid[0], "arr") ? 1 : 0; i < n->nk; i++) rs_type(n->kid[i]); }
static FN *rs_kid(FN *n, int i) { int c = 0; for (int k = 0; k < n->nk; k++) if (n->kid[k]->k != 2) { if (c == i) return n->kid[k]; c++; } return 0; }
static int rs_nk(FN *n) { int c = 0; for (int k = 0; k < n->nk; k++) c += n->kid[k]->k != 2; return c; }
static void rs_params(FN *ps, FN *lo, FN *hi) { if (!ps || ps->k != 1) return; for (int i = 0; i < ps->nk; i++) { FN *p = ps->kid[i]; if (p->k == 0) rs_bind(p, lo, hi); else if (p->k == 1 && rs_nk(p) == 2) { rs_type(rs_kid(p, 1)); rs_bind(rs_kid(p, 0), lo, hi); } } }
static void rs_expr(FN *n) {
    if (!n || n->k == 2) return;
    if (n->k == 0) { int b = rs_find(n); if (b >= 0) { Occ *o = rs_add(n->t - rs_base, n->n, rs_f->o[b].name, 3); o->bind = b; } else rs_global(n, 0); return; }
    int nk = rs_nk(n); if (!nk) return; FN *h = rs_kid(n, 0), *k1 = rs_kid(n, 1), *k2 = rs_kid(n, 2), *last = rs_kid(n, nk - 1); int save = rs_nsc;
    switch (h->k == 0 ? rs_kw(h) : -1) {
    case 14: /* let x v body */ rs_expr(k2); if (nk == 4) { rs_bind(k1, last, last); rs_expr(last); } break;
    case 15: /* lets a e1 ... body */ for (int i = 1; i + 1 < nk; i += 2) { rs_expr(rs_kid(n, i + 1)); rs_bind(rs_kid(n, i), rs_kid(n, i + 2), last); } rs_expr(last); break;
    case 16: /* chain x e0 e1 ... */ rs_expr(k2); rs_bind(k1, rs_kid(n, 3), last); for (int i = 3; i < nk; i++) rs_expr(rs_kid(n, i)); break;
    case 20: case 21: { /* for i lo hi acc init [cond] body */ int w = rs_kw(h) == 21; rs_expr(k2); rs_expr(rs_kid(n, 3)); rs_expr(rs_kid(n, 5));
        FN *from = rs_kid(n, 6); rs_bind(k1, from, last); rs_bind(rs_kid(n, 4), from, last); if (w) rs_expr(rs_kid(n, 6)); rs_expr(rs_kid(n, 6 + w)); break; }
    case 22: case 23: case 24: /* arr n i body */ rs_expr(k1); rs_bind(k2, last, last); rs_expr(last); break;
    case 30: /* db-fold d lo hi k v acc init body */ for (int i = 1; i <= 3; i++) rs_expr(rs_kid(n, i)); rs_expr(rs_kid(n, 7)); for (int i = 4; i <= 6; i++) rs_bind(rs_kid(n, i), last, last); rs_expr(last); break;
    case 25: /* case S e (V (xs) body)... */ rs_type(k1); rs_expr(k2);
        for (int i = 3; i < nk; i++) { FN *arm = rs_kid(n, i); if (arm->k != 1 || rs_nk(arm) != 3) { rs_expr(arm); continue; } FN *bs = rs_kid(arm, 1), *body = rs_kid(arm, 2); int s2 = rs_nsc;
            if (bs->k == 1) for (int j = 0; j < bs->nk; j++) if (bs->kid[j]->k == 0) rs_bind(bs->kid[j], body, body); rs_expr(body); rs_nsc = s2; } break;
    case 26: /* with R e (f v)... */ rs_type(k1); rs_expr(k2); for (int i = 3; i < nk; i++) { FN *u = rs_kid(n, i); if (u->k == 1 && rs_nk(u) == 2) rs_expr(rs_kid(u, 1)); else rs_expr(u); } break;
    case 27: /* new R v... */ rs_type(k1); for (int i = 2; i < nk; i++) rs_expr(rs_kid(n, i)); break;
    case 28: /* make S V v... */ rs_type(k1); for (int i = 3; i < nk; i++) rs_expr(rs_kid(n, i)); break;
    case 29: /* . R field e, or . field e (src/sugar.c) */ if (nk == 3) rs_expr(k2); else { rs_type(k1); rs_expr(rs_kid(n, 3)); } break;
    case 31: /* zero T */ rs_type(k1); break;
    case 17: case 18: case 19: case 32: case 33: case 34: for (int i = 1; i < nk; i++) rs_expr(rs_kid(n, i)); break;
    default: if (h->k == 0) rs_global(h, 0); else rs_expr(h); for (int i = 1; i < nk; i++) rs_expr(rs_kid(n, i)); }
    rs_nsc = save;
}
static void rs_top_form(FN *n) { /* a top-level form: what it defines, then its body */
    if (n->k != 1) return; int nk = rs_nk(n); if (!nk) return; FN *h = rs_kid(n, 0), *k1 = rs_kid(n, 1), *last = rs_kid(n, nk - 1); rs_nsc = 0;
    rs_top = k1 && k1->k == 0 ? intern(k1->t, k1->n) : -1; if (k1 && k1->k == 0 && rs_f->mod[0] && k1->n > 1 && k1->t[0] == '.') { u8 sf; rs_top = rs_name(k1->t, k1->n, &sf); }
    switch (h->k == 0 ? rs_kw(h) : -1) {
    case 0: case 1: /* def/prove name params [T] body */ rs_global(k1, 1); { FN *ps = rs_kid(n, 2); if (nk == 5) rs_type(rs_kid(n, 3)); rs_params(ps, last, last); rs_expr(last); } break;
    case 2: rs_global(k1, 1); rs_expr(last); break;
    case 3: /* summary name f (params) r post */ rs_global(k1, 1); rs_global(rs_kid(n, 2), 0); rs_params(rs_kid(n, 3), last, last); rs_bind(rs_kid(n, 4), last, last); rs_expr(last); break;
    case 4: rs_global(k1, 1); for (int i = 2; i < nk; i++) { FN *p = rs_kid(n, i); if (p->k == 1 && rs_nk(p) == 2) rs_type(rs_kid(p, 1)); } break;
    case 5: rs_global(k1, 1); for (int i = 2; i < nk; i++) { FN *v = rs_kid(n, i); if (v->k == 1) for (int j = 1; j < rs_nk(v); j++) { FN *p = rs_kid(v, j); if (p->k == 1 && rs_nk(p) == 2) rs_type(rs_kid(p, 1)); } } break;
    case 6: case 7: case 13: rs_global(k1, 1); break; /* table, migration, fixture: the rest is columns and clauses */
    case 8: rs_global(k1, 0); break; /* codec S */
    case 9: rs_global(k1, 1); rs_global(rs_kid(n, 2), 0); break; /* cached NAME F */
    case 10: rs_global(k1, 1); for (int i = 2; i < nk; i++) rs_global(rs_kid(n, i), 0); break; /* contract C REQ OUT MOLD */
    case 11: { FN *ps = k1; if (ps && ps->k == 1) for (int i = 0; i < ps->nk; i++) rs_bind(ps->kid[i], last, last); int s = rs_nsc; if (last && last->k == 1) { rs_top_form(last); } (void)s; break; } /* generic (T...) FORM */
    case 12: break;
    default: rs_expr(n); }
}
static void fa_mod(FA *f) { /* (module P) as the first form */ f->mod[0] = 0; const char *s = f->text, *e = s + f->n;
    for (;;) { while (s < e && isspace((u8)*s)) s++; if (s < e && *s == ';') { while (s < e && *s != '\n') s++; continue; } break; }
    if (e - s > 8 && !memcmp(s, "(module", 7) && isspace((u8)s[7])) { s += 7; while (s < e && isspace((u8)*s)) s++; const char *b = s; while (s < e && mod_sym((u8)*s)) s++; snprintf(f->mod, sizeof f->mod, "%.*s", (int)(s - b), b); } }
static void fa_parse(FA *f) { if (!fa_load(f) || f->parsed_ver == f->ver) return; f->parsed_ver = f->ver; f->no = 0; fa_lines(f); fa_mod(f);
    FN *top = fmt_parse(f->text, f->n); rs_f = f; rs_base = f->text; for (int i = 0; i < top->nk; i++) rs_top_form(top->kid[i]); fmt_free(top); *fmt_err = 0; }
static void ws_scan(const char *dir, int depth) { /* every .pure file under the root */
    if (depth > 12) return; DIR *d = opendir(dir); if (!d) return; struct dirent *e;
    while ((e = readdir(d))) { const char *n = e->d_name; if (n[0] == '.' || !strcmp(n, "build") || !strcmp(n, "node_modules") || !strcmp(n, "research")) continue;
        char p[4096]; snprintf(p, sizeof p, "%s/%s", dir, n); struct stat st; if (lstat(p, &st)) continue;
        if (S_ISDIR(st.st_mode)) ws_scan(p, depth + 1); else if (is_pure(p)) fa_get(p, 1); }
    closedir(d); }
static double ws_scanned;
static void ws_all(void) { if (now() - ws_scanned > 5) { ws_scan(lsp_root, 0); ws_scanned = now(); } for (int i = 0; i < nfa; i++) fa_parse(fa[i]); }

/* ---- what the compiler said (the last child that loaded a definition wins) */
typedef struct { int name; char kind; char *path, *sig; int line; } Ix; static Ix *ix; static int nix;
typedef struct { int def, name, line; char *ty; } Lx; static Lx *lx; static int nlx;
static Ix *ix_get(int name) { for (int i = nix - 1; i >= 0; i--) if (ix[i].name == name) return &ix[i]; return 0; }
typedef struct { char *path; int line, sev; char *msg; u8 cat; char *owner; } Dg; static Dg *dg; static int ndg; /* cat: 0 load, 1 tests, 2 claims, 3 parens */
static void dg_add(const char *path, int line, int sev, const char *msg, u8 cat, const char *owner) { dg = realloc(dg, (ndg + 1) * sizeof *dg); dg[ndg++] = (Dg){ strdup(path), line, sev, strdup(msg), cat, strdup(owner) }; }
static void dg_clear(u8 cat, const char *owner) { int k = 0; for (int i = 0; i < ndg; i++) { if (dg[i].cat == cat && !strcmp(dg[i].owner, owner)) { free(dg[i].path); free(dg[i].msg); free(dg[i].owner); } else dg[k++] = dg[i]; } ndg = k; }
static char **pub; static int npub; /* paths published with diagnostics: cleared when they have none */
static void dg_publish(void) {
    for (int i = 0; i < ndg; i++) { int seen = 0; for (int k = 0; k < npub; k++) seen |= !strcmp(pub[k], dg[i].path); if (!seen) { pub = realloc(pub, (npub + 1) * sizeof *pub); pub[npub++] = strdup(dg[i].path); } }
    for (int k = 0; k < npub; k++) { FA *f = fa_get(pub[k], 1); fa_load(f); fa_lines(f);
        Buf b = { 0 }; bprintf(&b, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":"); path_uri(&b, pub[k]); bprintf(&b, ",\"diagnostics\":[");
        int first = 1; for (int i = 0; i < ndg; i++) if (!strcmp(dg[i].path, pub[k])) { int l = dg[i].line > 0 ? dg[i].line - 1 : 0; if (l >= f->nls) l = f->nls - 1; int lo = f->ls[l], hi = f->ls[l + 1] - 1; if (hi < lo) hi = lo;
            while (lo < hi && (f->text[lo] == ' ' || f->text[lo] == '\t')) lo++;
            if (!first) bput(&b, ",", 1); first = 0; bprintf(&b, "{\"range\":"); jrange(&b, f, lo, hi); bprintf(&b, ",\"severity\":%d,\"source\":\"pure\",\"message\":", dg[i].sev); jescs(&b, dg[i].msg); bput(&b, "}", 1); }
        bput(&b, "]}}", 3); lsp_send(&b); free(b.p); }
}

/* ---- the compiler, in a child */
static FA *lsp_ov_doc[64]; static int lsp_nov;
static char *lsp_ov(const char *path, size_t *n) { for (int i = 0; i < nfa; i++) if (fa[i]->open && !strcmp(fa[i]->path, path)) { *n = fa[i]->n; char *s = xmalloc(fa[i]->n + 1); memcpy(s, fa[i]->text, fa[i]->n); s[fa[i]->n] = 0; return s; } return 0; }
static void lsp_field(const char *s) { for (; *s; s++) putchar(*s == '\n' ? '\x1f' : *s == '\t' ? ' ' : *s); }
static void lsp_sig(Def *d, Buf *b) {
    char t[256]; const char *nm = sym_name[d->sym];
#define TY(x) (x == T_F64 ? (snprintf(t, sizeof t, "float"), t) : (ty_str(t, sizeof t, x), t))
    if (d->kind == D_FN || d->kind == D_PROVE) { bprintf(b, "(%s %s (", d->kind == D_FN ? "def" : "prove", nm);
        for (int i = 0; i < d->np; i++) { const char *pn = d->lname ? sym_name[d->lname[i]] : "_"; if (i) bput(b, " ", 1); if (d->pty[i] == T_INT) bprintf(b, "%s", pn); else bprintf(b, "(%s %s)", pn, TY(d->pty[i])); }
        bput(b, ")", 1); if (d->kind == D_FN) bprintf(b, " %s", TY(d->rty)); bput(b, ")", 1); }
    else if (d->kind == D_REC && d->nv) { bprintf(b, "(sum %s", nm); for (int v = 0; v < d->nv; v++) { bprintf(b, "\n  (%s", sym_name[d->vname[v]]); for (int i = 0; i < d->vnf[v]; i++) bprintf(b, " (%s %s)", sym_name[d->vfname[v][i]], TY(d->vfty[v][i])); bput(b, ")", 1); } bput(b, ")", 1); }
    else if (d->kind == D_REC) { bprintf(b, "(rec %s", nm); for (int i = 0; i < d->nf; i++) bprintf(b, "\n  (%s %s)", sym_name[d->fname[i]], TY(d->fty[i])); bput(b, ")", 1); }
    else if (d->kind == D_TEST) bprintf(b, "(test %s)", nm);
    else if (d->kind == D_CONTRACT) bprintf(b, "(contract %s %s %s %s)", nm, sym_name[d->callees[0]], sym_name[d->callees[1]], sym_name[d->callees[2]]);
    else bprintf(b, "%s", nm);
#undef TY
}
static void lsp_child(char **files, int nf, int mode, const char *focus) { /* mode 0: load; 1: and the focus file's tests; 2: its claims */
    pack_open(); sym_init(); runtime_init(); db_init(); lsp_locals = 1; read_file_hook = lsp_ov;
    jmp_buf j; die_jmp = &j;
    if (setjmp(j)) { printf("E\t"); lsp_field(die_msg); putchar('\n'); fflush(stdout); _exit(0); }
    load_files(files, nf); die_jmp = 0; int fi = -1; for (int i = 0; i < nf; i++) if (!strcmp(files[i], focus)) fi = i;
    if (mode < 2) for (int i = 0; i < nall; i++) { Def *d = defs[all_syms[i]]; int f = def_file ? def_file[d->sym] : 0; if (!f) continue;
        Buf b = { 0 }; lsp_sig(d, &b); printf("D\t%s\t%c\t%s\t%d\t", sym_name[d->sym], "ftprcx"[d->kind < 6 ? d->kind : 5], files[f - 1], d->line); lsp_field(b.p ? b.p : ""); putchar('\n'); free(b.p);
        if (f - 1 == fi && d->lname && d->lty) for (int k = 0; k < d->nloc && k < 4096; k++) { const char *ln = sym_name[d->lname[k]]; if (strchr(ln, '$') || strchr(ln, '%') || strchr(ln, ' ')) continue;
            char t[256]; if (d->lty[k] == T_F64) snprintf(t, sizeof t, "float"); else ty_str(t, sizeof t, d->lty[k]); printf("L\t%s\t%s\t%d\t%s\n", sym_name[d->sym], ln, d->lline[k], t); } }
    if (mode == 1) { double tc; compile_all(1, &tc); pack_flush(); register_tests();
        for (int i = 0; i < ntests; i++) { int s = tests[i].sym; if (!def_file || def_file[s] - 1 != fi) continue; run_or_restore(i);
            printf("T\t%s\t%d\t%d\t%lld\n", sym_name[s], defs[s]->line, tests[i].ok, (long long)tests[i].result); if (!tests[i].ok) { printf("W\n"); fflush(stdout); test_why(s); printf("\nX\n"); } }
        tcx_flush(); }
    if (mode == 2) { z3_start(); alarm(120);
        for (int i = 0; i < nall; i++) { Def *d = defs[all_syms[i]]; if (d->kind != D_PROVE || !def_file || def_file[d->sym] - 1 != fi) continue;
            char cex[4096] = ""; int r = prove(d, cex, sizeof cex); printf("P\t%s\t%d\t%d\t", sym_name[d->sym], d->line, r); lsp_field(cex); putchar('\n'); fflush(stdout); } }
    fflush(stdout); _exit(0);
}
typedef struct { pid_t pid; int fd, mode; char *focus; Buf out; char **files; int nf; } Job; static Job jobs[16]; static int njobs;
typedef struct { char *path; double due; int mode; } Pend; static Pend pend[16]; static int npend;
static void job_kill(const char *focus, int mode_min) { for (int i = 0; i < njobs; i++) if (!strcmp(jobs[i].focus, focus) && jobs[i].mode >= mode_min) { kill(jobs[i].pid, SIGKILL); waitpid(jobs[i].pid, 0, 0); close(jobs[i].fd);
            free(jobs[i].out.p); free(jobs[i].focus); for (int k = 0; k < jobs[i].nf; k++) free(jobs[i].files[k]); free(jobs[i].files); jobs[i--] = jobs[--njobs]; } }
static int doc_files(FA *f, char ***out) { /* its `; load:` files (from the root, else beside it), then itself */
    char **v = xmalloc(65 * sizeof(char *)); int n = 0; const char *s = f->text, *e = s + f->n; const char *nl = memchr(s, '\n', f->n); if (!nl) nl = e;
    if (nl - s > 7 && !memcmp(s, "; load:", 7)) { const char *p = s + 7;
        while (p < nl && n < 63) { while (p < nl && isspace((u8)*p)) p++; const char *b = p; while (p < nl && !isspace((u8)*p)) p++; if (p == b) break;
            char r[4096], a[4096]; snprintf(r, sizeof r, "%s/%.*s", lsp_root, (int)(p - b), b); struct stat st;
            if (stat(r, &st)) { const char *sl = strrchr(f->path, '/'); snprintf(r, sizeof r, "%.*s/%.*s", sl ? (int)(sl - f->path) : 1, sl ? f->path : ".", (int)(p - b), b); }
            if (!realpath(r, a)) snprintf(a, sizeof a, "%s", r); if (strcmp(a, f->path)) v[n++] = strdup(a); } }
    v[n++] = strdup(f->path); *out = v; return n; }
static void job_start(FA *f, int mode) {
    job_kill(f->path, mode == 2 ? 2 : 0); if (njobs == 16) return; char **files; int nf = doc_files(f, &files);
    int p[2]; if (pipe(p)) return; pid_t pid = fork(); if (pid < 0) { close(p[0]); close(p[1]); return; }
    if (!pid) { close(p[0]); dup2(p[1], 1); close(p[1]); int dn = open("/dev/null", O_WRONLY); if (dn >= 0) { dup2(dn, 2); close(dn); } signal(SIGPIPE, SIG_DFL); lsp_child(files, nf, mode, f->path); _exit(0); }
    close(p[1]); fcntl(p[0], F_SETFL, O_NONBLOCK); jobs[njobs++] = (Job){ pid, p[0], mode, strdup(f->path), { 0 }, files, nf };
}
static void pend_add(const char *path, double delay, int mode) { for (int i = 0; i < npend; i++) if (!strcmp(pend[i].path, path)) { pend[i].due = now() + delay; if (mode > pend[i].mode) pend[i].mode = mode; return; }
    if (npend < 16) pend[npend++] = (Pend){ strdup(path), now() + delay, mode }; }
static void paren_diags(FA *f) { dg_clear(3, f->path); fmt_parse(f->text, f->n); /* only to set fmt_base for the check */
    char head[48]; int in, l = fmt_paren_hint(f->text, f->n, &in, head, sizeof head); *fmt_err = 0;
    if (l) { char m[300]; snprintf(m, sizeof m, "indented as if outside the (%s form opened at line %d, but the parens put it inside: is a paren misplaced? (Format Document shows the nesting)", head, in); dg_add(f->path, l, 2, m, 3, f->path); } }
static void job_done(Job *jb) {
    if (jb->mode < 2) { dg_clear(0, jb->focus); } if (jb->mode == 1) dg_clear(1, jb->focus); if (jb->mode == 2) dg_clear(2, jb->focus);
    char *s = jb->out.p ? jb->out.p : (char *)""; int any = 0;
    while (*s) { char *nl = strchr(s, '\n'); if (!nl) break; *nl = 0; char *f[8] = { 0 }; int nfld = 0; char *q = s; while (nfld < 8) { f[nfld++] = q; char *t = strchr(q, '\t'); if (!t) break; *t = 0; q = t + 1; }
        for (int i = 0; i < nfld; i++) for (char *c = f[i]; *c; c++) if (*c == '\x1f') *c = '\n';
        char *next = nl + 1; any = 1;
        if (!strcmp(f[0], "E") && nfld >= 2) { const char *m = f[1], *path = jb->focus; int line = 1; /* "path:line: msg" */
            for (int k = 0; k < jb->nf; k++) { size_t pl = strlen(jb->files[k]); if (!strncmp(m, jb->files[k], pl) && m[pl] == ':') { path = jb->files[k]; line = atoi(m + pl + 1); const char *c = strchr(m + pl + 1, ':'); m = c ? c + 2 : m + pl + 1; break; } }
            dg_clear(1, jb->focus); dg_clear(2, jb->focus); dg_add(path, line, 1, m, 0, jb->focus); } /* results of a program that no longer loads are stale */
        else if (!strcmp(f[0], "D") && nfld >= 6) { int nm = intern(f[1], strlen(f[1])); Ix *e = ix_get(nm); if (!e) { ix = realloc(ix, (nix + 1) * sizeof *ix); e = &ix[nix++]; e->path = e->sig = 0; }
            free(e->path); free(e->sig); *e = (Ix){ nm, f[2][0], strdup(f[3]), strdup(f[5]), atoi(f[4]) }; }
        else if (!strcmp(f[0], "L") && nfld >= 5) { if (nlx % 1024 == 0) lx = realloc(lx, (nlx + 1024) * sizeof *lx); lx[nlx++] = (Lx){ intern(f[1], strlen(f[1])), intern(f[2], strlen(f[2])), atoi(f[3]), strdup(f[4]) }; }
        else if (!strcmp(f[0], "T") && nfld >= 5 && !atoi(f[3])) { char *why = ""; Buf w = { 0 };
            if (!strncmp(next, "W\n", 2)) { char *x = strstr(next, "\nX\n"); if (x) { bput(&w, next + 2, x - next - 2); why = w.p ? w.p : ""; next = x + 3; } }
            Buf m = { 0 }; bprintf(&m, "test %s FAILED (=> %s)", f[1], f[4]); if (*why) { bput(&m, "\n", 1); bput(&m, why, strlen(why)); } dg_add(jb->focus, atoi(f[2]), 1, m.p, 1, jb->focus); free(m.p); free(w.p); }
        else if (!strcmp(f[0], "P") && nfld >= 4) { int r = atoi(f[3]), wrong = !strncmp(f[1], "wrong-", 6), bnd = !strncmp(f[1], "bounded-", 8); if (wrong ? r != 0 : bnd ? r != 1 && r != 2 : r != 1) { /* make prove's rules */
                const char *v = r == 1 ? "proved, but a wrong- claim must be refuted" : r == 2 ? "bounded: proved for blocks of length <= 8 only" : r == 0 ? "REFUTED" : r == -1 ? "outside the provable fragment" : r == -3 ? "MISMATCH (encoding bug)" : "unknown";
                Buf m = { 0 }; bprintf(&m, "claim %s: %s", f[1], v); if (r == 0 && nfld >= 5 && *f[4]) bprintf(&m, "\ncounterexample: %s", f[4]); dg_add(jb->focus, atoi(f[2]), r == 0 || r == -3 || (wrong && r == 1) ? 1 : 2, m.p, 2, jb->focus); free(m.p); } }
        s = next; }
    int ok = 1; for (int i = 0; i < ndg; i++) ok &= !(dg[i].cat == 0 && !strcmp(dg[i].owner, jb->focus));
    if (jb->mode == 1 && ok && any) pend_add(jb->focus, 0, 2); /* claims after the tests, in their own child */
    dg_publish();
}

/* ---- requests */
static FA *req_doc(J *p) { const char *u = jstr(jpath(p, "textDocument.uri")); if (!u) return 0; char path[4096]; uri_path(u, path, sizeof path); FA *f = fa_get(path, 1); fa_parse(f); return f; }
static Occ *occ_at(FA *f, J *p, int *off) { int o = fa_off(f, jint(jpath(p, "position.line"), 0), jint(jpath(p, "position.character"), 0)); if (off) *off = o;
    for (int i = 0; i < f->no; i++) if (f->o[i].off <= o && o <= f->o[i].off + f->o[i].len) return &f->o[i]; return 0; }
static void jloc(Buf *b, FA *f, int lo, int hi) { bprintf(b, "{\"uri\":"); path_uri(b, f->path); bprintf(b, ",\"range\":"); jrange(b, f, lo, hi); bput(b, "}", 1); }
static void jloc_line(Buf *b, const char *path, int line) { FA *f = fa_get(path, 1); fa_parse(f); if (!f->text) return; int l = line > 0 ? line - 1 : 0; if (l >= f->nls) l = f->nls - 1; jloc(b, f, f->ls[l], f->ls[l]); }
static int def_sites(int name, FA **ff, Occ **oo, int max) { int n = 0; ws_all(); for (int i = 0; i < nfa && n < max; i++) for (int k = 0; k < fa[i]->no && n < max; k++) if (fa[i]->o[k].kind == 1 && fa[i]->o[k].name == name) { ff[n] = fa[i]; oo[n++] = &fa[i]->o[k]; } return n; }
static void req_definition(J *id, J *p) {
    FA *f = req_doc(p); Occ *o = f ? occ_at(f, p, 0) : 0; if (!o) { lsp_reply(id, "null"); return; }
    Buf b = { 0 }; bput(&b, "[", 1);
    if (o->kind >= 2) { Occ *d = &f->o[o->bind]; jloc(&b, f, d->off, d->off + d->len); }
    else { FA *ff[8]; Occ *oo[8]; int n = def_sites(o->name, ff, oo, 8); for (int i = 0; i < n; i++) { if (i) bput(&b, ",", 1); jloc(&b, ff[i], oo[i]->off, oo[i]->off + oo[i]->len); }
        if (!n) { Ix *e = ix_get(o->name); if (e) jloc_line(&b, e->path, e->line); } } /* made by a (table ...) or other expanding form: its line */
    bput(&b, "]", 1); lsp_reply(id, b.p); free(b.p); }
static void doc_comment(FA *f, int off, Buf *b) { /* the comment lines just above a definition, and one after it on its line */
    int l = fa_line_of(f, off), s = l; while (s > 0) { const char *t = f->text + f->ls[s - 1]; while (*t == ' ') t++; if (*t != ';') break; s--; }
    for (int k = s; k < l; k++) { const char *t = f->text + f->ls[k]; while (*t == ' ' || *t == ';') t++; int n = f->ls[k + 1] - 1 - (t - f->text); if (n > 0) bput(b, t, n); bput(b, "\n", 1); }
    const char *t = f->text + f->ls[l], *e = f->text + f->ls[l + 1] - 1; int str = 0;
    for (; t < e; t++) { if (str) { if (*t == '\\') t++; else if (*t == '"') str = 0; continue; } if (*t == '"') str = 1; else if (*t == ';') { while (*t == ';' || *t == ' ') t++; bput(b, t, e - t); bput(b, "\n", 1); break; } } }
static void req_hover(J *id, J *p) {
    FA *f = req_doc(p); Occ *o = f ? occ_at(f, p, 0) : 0; if (!o) { lsp_reply(id, "null"); return; }
    Buf m = { 0 }, b = { 0 };
    if (o->kind >= 2) { Occ *d = &f->o[o->bind]; int line = fa_line_of(f, d->off) + 1; const char *ty = 0;
        for (int i = nlx - 1; i >= 0; i--) if (lx[i].def == d->top && lx[i].name == d->name && lx[i].line == line) { ty = lx[i].ty; break; }
        bprintf(&m, "```pure\n%s : %s\n```\nlocal, bound at line %d", sym_name[d->name], ty ? ty : "?", line); }
    else { Ix *e = ix_get(o->name); FA *ff[1]; Occ *oo[1]; int n = def_sites(o->name, ff, oo, 1);
        if (e) bprintf(&m, "```pure\n%s\n```\n", e->sig); else bprintf(&m, "```pure\n%s\n```\n", sym_name[o->name]);
        if (n) { Buf c = { 0 }; doc_comment(ff[0], oo[0]->off, &c); if (c.n) { bput(&m, c.p, c.n); } free(c.p); }
        const char *path = n ? ff[0]->path : e ? e->path : 0; int line = n ? fa_line_of(ff[0], oo[0]->off) + 1 : e ? e->line : 0;
        if (path) { const char *rel = !strncmp(path, lsp_root, strlen(lsp_root)) && path[strlen(lsp_root)] == '/' ? path + strlen(lsp_root) + 1 : path; bprintf(&m, "\n%s:%d", rel, line); }
        if (!e && !n) bprintf(&m, "\n(not loaded: save the file, or a primitive)"); }
    bprintf(&b, "{\"contents\":{\"kind\":\"markdown\",\"value\":"); jesc(&b, m.p, m.n); bprintf(&b, "},\"range\":"); jrange(&b, f, o->off, o->off + o->len); bput(&b, "}", 1);
    lsp_reply(id, b.p); free(b.p); free(m.p); }
static int refs_of(FA *f, Occ *o, FA ***rf, Occ ***ro, int decl) { /* every occurrence that means what o means */
    int n = 0, cap = 64; FA **F = xmalloc(cap * sizeof *F); Occ **O = xmalloc(cap * sizeof *O);
#define ADD(a, b) do { if (n == cap) { cap *= 2; F = realloc(F, cap * sizeof *F); O = realloc(O, cap * sizeof *O); } F[n] = a; O[n++] = b; } while (0)
    if (o->kind >= 2) { int b = o->bind; for (int k = 0; k < f->no; k++) if (f->o[k].bind == b && (decl || f->o[k].kind == 3)) ADD(f, &f->o[k]); }
    else { ws_all(); for (int i = 0; i < nfa; i++) for (int k = 0; k < fa[i]->no; k++) { Occ *q = &fa[i]->o[k]; if (q->kind <= 1 && q->name == o->name && (decl || q->kind == 0)) ADD(fa[i], q); } }
#undef ADD
    *rf = F; *ro = O; return n; }
static void req_references(J *id, J *p) {
    FA *f = req_doc(p); Occ *o = f ? occ_at(f, p, 0) : 0; if (!o) { lsp_reply(id, "[]"); return; }
    J *ic = jpath(p, "context.includeDeclaration"); FA **rf; Occ **ro; int n = refs_of(f, o, &rf, &ro, !ic || ic->num);
    Buf b = { 0 }; bput(&b, "[", 1); for (int i = 0; i < n; i++) { if (i) bput(&b, ",", 1); jloc(&b, rf[i], ro[i]->off, ro[i]->off + ro[i]->len); } bput(&b, "]", 1);
    lsp_reply(id, b.p); free(b.p); free(rf); free(ro); }
static int name_ok(const char *s) { if (!*s || rs_lit(s, strlen(s))) return 0; for (const char *c = s; *c; c++) if (!mod_sym((u8)*c) || *c == '<' || *c == '>' || *c == ',') return 0; return 1; }
static const char *rename_check(FA *f, Occ *o, const char *nn) {
    static char e[512]; if (!name_ok(nn)) return "not a name: no spaces, parens, quotes, ; < > or , and not a number";
    if (o->kind >= 2) return 0;
    FA *ff[4]; Occ *oo[4]; int n = def_sites(o->name, ff, oo, 4); if (!n) { Ix *x = ix_get(o->name); snprintf(e, sizeof e, "%s is %s: rename the form that makes it", sym_name[o->name], x ? "made by an expanding form such as (table ...)" : "a primitive or not defined in this workspace"); return e; }
    int nm = intern(nn, strlen(nn)); FA *gf[1]; Occ *go[1]; if (def_sites(nm, gf, go, 1) || ix_get(nm)) { snprintf(e, sizeof e, "%s is already defined", nn); return e; }
    for (int i = 0; i < n; i++) { const char *m = ff[i]->mod; size_t ml = strlen(m); if (ml && (strncmp(nn, m, ml) || nn[ml] != '.')) { snprintf(e, sizeof e, "%s is defined in a file in (module %s): its new name must start with %s.", sym_name[o->name], m, m); return e; } }
    return 0; }
static void req_rename(J *id, J *p, int prepare) {
    FA *f = req_doc(p); Occ *o = f ? occ_at(f, p, 0) : 0; if (!o) { if (prepare) lsp_reply(id, "null"); else lsp_error(id, -32602, "no name here"); return; }
    if (prepare) { const char *why = o->kind < 2 ? rename_check(f, o, "x%") : 0; if (why && strncmp(why, "not a name", 10)) { lsp_error(id, -32600, why); return; }
        Buf b = { 0 }; jrange(&b, f, o->off, o->off + o->len); lsp_reply(id, b.p); free(b.p); return; }
    const char *nn = jstr(jget(p, "newName")); if (!nn) { lsp_error(id, -32602, "newName"); return; }
    const char *why = rename_check(f, o, nn); if (why) { lsp_error(id, -32600, why); return; }
    FA **rf; Occ **ro; int n = refs_of(f, o, &rf, &ro, 1);
    Buf b = { 0 }; bput(&b, "{\"changes\":{", 1 + 11);
    for (int i = 0, firstf = 1; i < n; i++) { int seen = 0; for (int k = 0; k < i; k++) seen |= rf[k] == rf[i]; if (seen) continue;
        if (!firstf) bput(&b, ",", 1); firstf = 0; path_uri(&b, rf[i]->path); bput(&b, ":[", 2);
        for (int k = i, fe1 = 1; k < n; k++) if (rf[k] == rf[i]) { Occ *q = ro[k]; const char *m = rf[k]->mod; size_t ml = strlen(m); char t[1024];
            if (q->shortf && ml && !strncmp(nn, m, ml) && nn[ml] == '.') snprintf(t, sizeof t, "%s", nn + ml); else snprintf(t, sizeof t, "%s", nn);
            if (!fe1) bput(&b, ",", 1); fe1 = 0; bprintf(&b, "{\"range\":"); jrange(&b, rf[k], q->off, q->off + q->len); bprintf(&b, ",\"newText\":"); jescs(&b, t); bput(&b, "}", 1); }
        bput(&b, "]", 1); }
    bput(&b, "}}", 2); lsp_reply(id, b.p); free(b.p); free(rf); free(ro); }
static void req_completion(J *id, J *p) {
    FA *f = req_doc(p); if (!f) { lsp_reply(id, "[]"); return; } int off; occ_at(f, p, &off);
    int s = off; while (s > 0 && mod_sym((u8)f->text[s - 1]) && f->text[s - 1] != '<' && f->text[s - 1] != ',') s--; char pre[256]; snprintf(pre, sizeof pre, "%.*s", off - s < 255 ? off - s : 255, f->text + s);
    char full[512]; snprintf(full, sizeof full, "%s%s", f->mod[0] && pre[0] == '.' ? f->mod : "", pre); size_t fl = strlen(full), ml = strlen(f->mod);
    Buf b = { 0 }; bput(&b, "{\"isIncomplete\":true,\"items\":[", 30); int n = 0; u8 *seen = xcalloc(nsym + 4096, 1);
#define ITEM(label, kind, detail) do { if (n) bput(&b, ",", 1); n++; bprintf(&b, "{\"label\":"); jescs(&b, label); bprintf(&b, ",\"kind\":%d", kind); if (detail) { bprintf(&b, ",\"detail\":"); jescs(&b, detail); } bput(&b, "}", 1); } while (0)
    for (int k = 0; k < f->no && n < 300; k++) { Occ *q = &f->o[k]; if (q->kind != 2 || q->lo > off || off > q->hi || seen[q->name]) continue; const char *nm = sym_name[q->name]; if (strncmp(nm, pre, strlen(pre))) continue; seen[q->name] = 1; ITEM(nm, 6, "local"); }
    ws_all(); for (int i = 0; i < nix && n < 300; i++) { const char *nm = sym_name[ix[i].name]; if (seen[ix[i].name] || strncmp(nm, full, fl) || strchr(nm, '%') || strchr(nm, ' ')) continue; seen[ix[i].name] = 1;
        char lab[1024]; if (ml && pre[0] == '.' && !strncmp(nm, f->mod, ml)) snprintf(lab, sizeof lab, "%s", nm + ml); else snprintf(lab, sizeof lab, "%s", nm);
        ITEM(lab, ix[i].kind == 'r' ? 22 : ix[i].kind == 't' ? 21 : 3, ix[i].sig); }
    for (int i = 0; i < nfa && n < 300; i++) for (int k = 0; k < fa[i]->no && n < 300; k++) { Occ *q = &fa[i]->o[k]; if (q->kind != 1 || seen[q->name]) continue; const char *nm = sym_name[q->name]; if (strncmp(nm, full, fl)) continue; seen[q->name] = 1;
        char lab[1024]; if (ml && pre[0] == '.' && !strncmp(nm, f->mod, ml)) snprintf(lab, sizeof lab, "%s", nm + ml); else snprintf(lab, sizeof lab, "%s", nm); ITEM(lab, 3, (char *)0); }
    static const char *kw[] = { "def", "rec", "sum", "test", "prove", "summary", "table", "let", "lets", "chain", "if", "and", "or", "for", "while", "arr", "bytes", "flat", "case", "with", "new", "make", "db-fold", "zero", "len", "get", "bget", "set", "bset", "cond", "arr-of", "str", 0 };
    for (int i = 0; kw[i] && n < 300; i++) if (!strncmp(kw[i], pre, strlen(pre))) ITEM(kw[i], 14, (char *)0);
#undef ITEM
    free(seen); bput(&b, "]}", 2); lsp_reply(id, b.p); free(b.p); }
static void req_symbols(J *id, J *p) {
    FA *f = req_doc(p); if (!f) { lsp_reply(id, "[]"); return; } Buf b = { 0 }; bput(&b, "[", 1); int n = 0;
    for (int k = 0; k < f->no; k++) { Occ *q = &f->o[k]; if (q->kind != 1) continue; Ix *e = ix_get(q->name); char kd = e ? e->kind : 'f'; int sk = kd == 'r' ? 23 : kd == 't' || kd == 'p' ? 24 : kd == 'c' ? 11 : 12;
        if (n++) bput(&b, ",", 1); bprintf(&b, "{\"name\":"); jescs(&b, sym_name[q->name]); bprintf(&b, ",\"kind\":%d,\"location\":", sk); jloc(&b, f, q->off, q->off + q->len); bput(&b, "}", 1); }
    bput(&b, "]", 1); lsp_reply(id, b.p); free(b.p); }
static void req_format(J *id, J *p) {
    FA *f = req_doc(p); if (!f) { lsp_reply(id, "null"); return; } size_t on; char *o = fmt_text(f->text, f->n, &on);
    if (!o) { char m[400]; snprintf(m, sizeof m, "line %d: %s", fmt_eline, fmt_err); lsp_error(id, -32603, m); return; }
    if (on == f->n && !memcmp(o, f->text, on)) { free(o); lsp_reply(id, "[]"); return; }
    Buf b = { 0 }; bprintf(&b, "[{\"range\":"); jrange(&b, f, 0, f->n); bprintf(&b, ",\"newText\":"); jesc(&b, o, on); bput(&b, "}]", 2); lsp_reply(id, b.p); free(b.p); free(o); }
static void doc_set(J *p, const char *text, int open) { const char *u = jstr(jpath(p, "textDocument.uri")); if (!u) return; char path[4096]; uri_path(u, path, sizeof path);
    FA *f = fa_get(path, 1); if (text) { free(f->text); f->n = strlen(text); f->text = strdup(text); } f->open = open; f->ver++; if (!open) { f->mt = 0; fa_load(f); } fa_parse(f); }
static int lsp_main(void) {
    signal(SIGPIPE, SIG_IGN); if (!getcwd(lsp_root, sizeof lsp_root)) strcpy(lsp_root, "."); int shutdown = 0;
    for (;;) {
        J *m; while ((m = lsp_read())) {
            const char *meth = jstr(jget(m, "method")); J *id = jget(m, "id"), *p = jget(m, "params");
            if (!meth) { jfree(m); continue; }
            if (!strcmp(meth, "initialize")) { const char *ru = jstr(jget(p, "rootUri")); if (ru) { char r[4096]; uri_path(ru, r, sizeof r); char a[4096]; if (realpath(r, a)) snprintf(lsp_root, sizeof lsp_root, "%s", a); }
                if (chdir(lsp_root)) {} /* the code cache ($PURE_CACHE, default .pure-cache) is the workspace's */
                lsp_reply(id, "{\"capabilities\":{\"textDocumentSync\":{\"openClose\":true,\"change\":1,\"save\":{\"includeText\":false}},\"definitionProvider\":true,\"hoverProvider\":true,"
                    "\"referencesProvider\":true,\"renameProvider\":{\"prepareProvider\":true},\"documentSymbolProvider\":true,\"documentFormattingProvider\":true,"
                    "\"completionProvider\":{\"triggerCharacters\":[\".\",\"(\"]}},\"serverInfo\":{\"name\":\"pure lsp\"}}"); }
            else if (!strcmp(meth, "shutdown")) { shutdown = 1; lsp_reply(id, "null"); }
            else if (!strcmp(meth, "exit")) { for (int i = 0; i < njobs; i++) kill(jobs[i].pid, SIGKILL); return shutdown ? 0 : 1; }
            else if (!strcmp(meth, "textDocument/didOpen")) { doc_set(p, jstr(jpath(p, "textDocument.text")), 1); FA *f = req_doc(p); if (f) { paren_diags(f); dg_publish(); pend_add(f->path, 0, 1); } }
            else if (!strcmp(meth, "textDocument/didChange")) { J *ch = jget(p, "contentChanges"); if (ch && ch->t == 4 && ch->n) { doc_set(p, jstr(jget(ch->kid[ch->n - 1], "text")), 1); FA *f = req_doc(p); if (f) { paren_diags(f); dg_publish(); pend_add(f->path, 0.25, 0); job_kill(f->path, 2); } } }
            else if (!strcmp(meth, "textDocument/didSave")) { FA *f = req_doc(p); if (f) pend_add(f->path, 0, 1); }
            else if (!strcmp(meth, "textDocument/didClose")) doc_set(p, 0, 0);
            else if (!strcmp(meth, "textDocument/definition")) req_definition(id, p);
            else if (!strcmp(meth, "textDocument/hover")) req_hover(id, p);
            else if (!strcmp(meth, "textDocument/references")) req_references(id, p);
            else if (!strcmp(meth, "textDocument/prepareRename")) req_rename(id, p, 1);
            else if (!strcmp(meth, "textDocument/rename")) req_rename(id, p, 0);
            else if (!strcmp(meth, "textDocument/completion")) req_completion(id, p);
            else if (!strcmp(meth, "textDocument/documentSymbol")) req_symbols(id, p);
            else if (!strcmp(meth, "textDocument/formatting")) req_format(id, p);
            else if (id) lsp_error(id, -32601, "method not supported");
            jfree(m); }
        double due = 1e18; for (int i = 0; i < npend; i++) if (pend[i].due < due) due = pend[i].due;
        for (int i = 0; i < npend; i++) if (pend[i].due <= now()) { FA *f = fa_get(pend[i].path, 1); if (fa_load(f)) job_start(f, pend[i].mode); free(pend[i].path); pend[i--] = pend[--npend]; }
        struct pollfd pf[17]; pf[0] = (struct pollfd){ 0, POLLIN, 0 }; for (int i = 0; i < njobs; i++) pf[1 + i] = (struct pollfd){ jobs[i].fd, POLLIN, 0 };
        int to = due >= 1e17 ? -1 : (int)((due - now()) * 1e3) + 1; if (to < 0 && due < 1e17) to = 0; int nj = njobs;
        if (poll(pf, 1 + nj, npend ? (to < 0 ? 0 : to) : -1) < 0 && errno != EINTR) return 1;
        if (pf[0].revents) { char t[65536]; ssize_t r = read(0, t, sizeof t); if (r <= 0) return 0; bput(&lsp_in, t, r); }
        for (int i = nj - 1; i >= 0; i--) if (pf[1 + i].revents) { char t[65536]; ssize_t r = read(jobs[i].fd, t, sizeof t);
            if (r > 0) { bput(&jobs[i].out, t, r); continue; } if (r < 0 && errno == EAGAIN) continue;
            Job jb = jobs[i]; jobs[i] = jobs[--njobs]; close(jb.fd); waitpid(jb.pid, 0, 0); job_done(&jb);
            free(jb.out.p); free(jb.focus); for (int k = 0; k < jb.nf; k++) free(jb.files[k]); free(jb.files); }
    }
}
