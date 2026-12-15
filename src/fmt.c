/* ------------------------------------------------------------ pure fmt: one canonical layout (docs/tooling.md)
 * The surface syntax is an interchange format, and the slip agents make most is a paren in the wrong place: a form
 * that closes early or late still reads, and the error surfaces far away.  The formatter's layout is a function of
 * the tree alone (plus comments and blank lines, which it keeps), so after `pure fmt` the indentation of every line
 * IS its nesting: a body indented under the wrong form shows the misplaced paren at a glance, and a diff of the
 * formatted file shows it as a change of indentation.  Rules: a form that fits in the width stays on one line;
 * otherwise its head and a per-form number of leading parts (the name and parameters of a def, the binding of a
 * let, the variable and bounds of a for, the condition of an if) stay on the first line and every other part
 * goes on its own line two columns in; closing parens close the last line.  Nothing nested starts in column 0,
 * the rule the reader uses to find a missing close paren (src/base.c).  The result is checked token for token
 * against the input before it is written, so formatting can never change a program. */
typedef struct FN { u8 k, trail, blank; const char *t, *e; int n, line, nk, w; struct FN **kid; } FN; /* e: just past the item */ /* k: 0 atom/string, 1 list, 2 comment */
#define FMT_INF (1 << 28)
static int fmt_width = 100;
static const char *fmt_p, *fmt_e, *fmt_base; static int fmt_line; static char fmt_err[300]; static int fmt_eline;
static FN *fmt_new(u8 k) { FN *n = xcalloc(1, sizeof *n); n->k = k; n->line = fmt_line; return n; }
static void fmt_push(FN *l, FN *c) { if (!(l->nk & (l->nk - 1)) || !l->kid) l->kid = realloc(l->kid, (l->nk ? 2 * l->nk : 1) * sizeof(FN *) + sizeof(FN *)); l->kid[l->nk++] = c; }
/* blank: a blank line before the next item; trail: the comment follows a token on its own line */
static int fmt_ws(int *blank) { int nl = 0; while (fmt_p < fmt_e && (*fmt_p == ' ' || *fmt_p == '\t' || *fmt_p == '\r' || *fmt_p == '\n')) { if (*fmt_p == '\n') { nl++; fmt_line++; } fmt_p++; } if (blank) *blank = nl >= 2; return nl; }
static FN *fmt_item(int depth); static FN *fmt_parse(const char *s, size_t n);
static int fmt_fix_parens(const char *s, size_t n, const char *path, FILE *rep, const char *verb);
static void fmt_seq(FN *l, int depth) { /* items up to ) or the end; depth 0: the top level */
    int first = 1;
    for (;;) { int blank, nl = fmt_ws(&blank); if (fmt_p >= fmt_e) { if (depth) { fmt_eline = l->line; snprintf(fmt_err, sizeof fmt_err, "unclosed ( (this one has no matching ))"); } return; }
        if (*fmt_p == ')') { if (!depth) { fmt_eline = fmt_line; snprintf(fmt_err, sizeof fmt_err, "unexpected ) (one too many closes the form above it)"); return; } fmt_p++; return; }
        FN *c; if (*fmt_p == ';') { c = fmt_new(2); c->t = fmt_p; while (fmt_p < fmt_e && *fmt_p != '\n') fmt_p++; c->n = fmt_p - c->t; while (c->n && (c->t[c->n - 1] == ' ' || c->t[c->n - 1] == '\r' || c->t[c->n - 1] == '\t')) c->n--; c->e = c->t + c->n;
            c->trail = !nl && !first; }
        else { c = fmt_item(depth); if (!c) return; }
        c->blank = blank && !first; first = 0; fmt_push(l, c); if (*fmt_err) return; }
}
static FN *fmt_item(int depth) {
    if (*fmt_p == '(') { FN *l = fmt_new(1); l->t = fmt_p; fmt_p++; fmt_seq(l, depth + 1); l->e = fmt_p; return l; } /* kept on an error: the partial tree locates the slip */
    FN *a = fmt_new(0); a->t = fmt_p;
    if (*fmt_p == '"') { fmt_p++; for (;;) { if (fmt_p >= fmt_e) { fmt_eline = a->line; snprintf(fmt_err, sizeof fmt_err, "unclosed string"); return 0; } char c = *fmt_p++; if (c == '\n') fmt_line++; if (c == '\\' && fmt_p < fmt_e) { if (*fmt_p == '\n') fmt_line++; fmt_p++; } else if (c == '"') break; } }
    else while (fmt_p < fmt_e && !strchr(" \n\t\r();", *fmt_p)) fmt_p++;
    a->n = fmt_p - a->t; a->e = fmt_p; return a;
}
static void fmt_free(FN *n) { if (!n) return; for (int i = 0; i < n->nk; i++) fmt_free(n->kid[i]); free(n->kid); free(n); }
static int fmt_flatw(FN *n) {
    if (n->k == 2) return n->w = FMT_INF;
    if (n->k == 0) { n->w = n->n; for (int i = 0; i < n->n; i++) if (n->t[i] == '\n') n->w = FMT_INF; return n->w; }
    long w = 2 + (n->nk ? n->nk - 1 : 0); for (int i = 0; i < n->nk; i++) { int k = fmt_flatw(n->kid[i]); if (k >= FMT_INF || n->kid[i]->blank) w = FMT_INF; else w += k; }
    return n->w = w >= FMT_INF ? FMT_INF : (int)w;
}
static int fmt_is(FN *a, const char *s) { return a && a->k == 0 && a->n == (int)strlen(s) && !memcmp(a->t, s, a->n); }
/* how many parts after the head stay on the head's line when a form breaks */
static int fmt_header(FN *l, int nparts) {
    FN *h = l->kid[0]; if (h->k != 0) return 0;
    static const struct { const char *s; int n; } tb[] = { { "def", 2 }, { "prove", 2 }, { "test", 1 }, { "summary", 4 }, { "rec", 1 }, { "sum", 1 }, { "table", 1 }, { "migration", 1 }, { "codec", 1 },
        { "cached", 2 }, { "contract", 4 }, { "generic", 1 }, { "module", 1 }, { "fixture", 2 }, { "let", 2 }, { "lets", 0 }, { "chain", 1 }, { "if", 1 }, { "and", 1 }, { "or", 1 },
        { "for", 5 }, { "while", 5 }, { "arr", 2 }, { "bytes", 2 }, { "flat", 2 }, { "case", 2 }, { "with", 2 }, { "new", 1 }, { "make", 2 }, { ".", 2 }, { "db-fold", 7 }, { "get", 1 }, { "bget", 1 } };
    for (size_t i = 0; i < sizeof tb / sizeof *tb; i++) if (fmt_is(h, tb[i].s)) { int n = tb[i].n; if (fmt_is(h, "def") && nparts == 4) n = 3; return n; } /* (def f params T body) */
    if (l->nk >= 2 && l->kid[1]->k == 0) return 1; /* a call: a short first argument stays with the name */
    return 0;
}
static Buf fo;
static void fmt_ind(int col) { bput(&fo, "\n", 1); for (int i = 0; i < col; i++) bput(&fo, " ", 1); }
static int fmt_flat(FN *n) { /* prints n on one line; returns the width */
    if (n->k != 1) { bput(&fo, n->t, n->n); return n->n; }
    bput(&fo, "(", 1); for (int i = 0; i < n->nk; i++) { if (i) bput(&fo, " ", 1); fmt_flat(n->kid[i]); } bput(&fo, ")", 1); return n->w;
}
/* n starts at column col with tail close parens to follow it on its line; returns the column after it */
static int fmt_node(FN *n, int col, int tail) {
    if (n->k != 1) { bput(&fo, n->t, n->n); if (n->k == 0) for (int i = n->n - 1; i >= 0; i--) if (n->t[i] == '\n') return n->n - i - 1; return col + n->n; }
    if (n->w < FMT_INF && col + n->w + tail <= fmt_width) return col + fmt_flat(n);
    if (!n->nk) { bput(&fo, "()", 2); return col + 2; }
    int np = 0; for (int i = 1; i < n->nk; i++) np += n->kid[i]->k != 2;
    int hdr = n->kid[0]->k == 1 ? -1 : fmt_header(n, np), lets = fmt_is(n->kid[0], "lets"), ci = col + 2, c = col + 1;
    bput(&fo, "(", 1); int i = 0, part = -1, broke = 0, lastcode = n->nk - 1; while (lastcode > 0 && n->kid[lastcode]->k == 2) lastcode--;
    if (n->kid[0]->k == 2) { c = fmt_node(n->kid[0], c, 0); broke = 1; } else c = fmt_node(n->kid[0], c, i == lastcode ? tail + 1 : 0);
    for (i = 1; i < n->nk; i++) { FN *k = n->kid[i]; int t = i == lastcode ? tail + 1 : 0;
        if (k->k == 2) { if (k->trail && !broke) { bput(&fo, " ", 1); bput(&fo, k->t, k->n); broke = 1; c = FMT_INF; continue; }
            if (k->trail) { bput(&fo, " ", 1); bput(&fo, k->t, k->n); c = FMT_INF; continue; }
            if (k->blank) bput(&fo, "\n", 1); fmt_ind(ci); bput(&fo, k->t, k->n); broke = 1; c = FMT_INF; continue; }
        part++;
        if (!broke && part < hdr && !k->blank) { /* on the head's line, flat (a let's value may hang there when it is near the left) */
            if (k->w < FMT_INF && c + 1 + k->w + t <= fmt_width) { bput(&fo, " ", 1); c = fmt_node(k, c + 1, t); continue; }
            if (fmt_is(n->kid[0], "let") && part == 1 && c + 1 <= 40 && k->k == 1) { bput(&fo, " ", 1); c = fmt_node(k, c + 1, t); broke = 1; continue; } }
        broke = 1;
        if (k->blank) bput(&fo, "\n", 1); fmt_ind(ci);
        if (lets && part % 2 == 0 && part + 1 < np && i + 1 < n->nk && n->kid[i + 1]->k != 2) { /* (lets ...): a name and its value on one line */
            c = fmt_node(k, ci, 0); FN *v = n->kid[++i]; part++; int tv = i == lastcode ? tail + 1 : 0; bput(&fo, " ", 1); c = fmt_node(v, c + 1, tv); continue; }
        c = fmt_node(k, ci, t); }
    if (n->kid[n->nk - 1]->k == 2 || c >= FMT_INF) { fmt_ind(col); c = col; } /* a comment ends the line: the close goes under the open */
    bput(&fo, ")", 1); return c + 1;
}
/* Indentation that contradicts the parens: a part on its own line indented no deeper than the line its form opens on
 * reads, to an agent or a person, as a sibling of that form, so a paren is almost surely misplaced: the form closes
 * later (or earlier) than the indentation says.  Reported once per top-level form, at the first such line. */
static int fmt_col(const char *t) { const char *b = t; while (b > fmt_base && b[-1] != '\n') b--; return t - b; }
static int fmt_first_on_line(const char *t) { const char *b = t; while (b > fmt_base && b[-1] != '\n') { b--; if (*b != ' ' && *b != '\t') return 0; } return 1; }
static int fmt_lind(const char *t) { const char *b = t; while (b > fmt_base && b[-1] != '\n') b--; const char *e = b; while (*e == ' ' || *e == '\t') e++; return e - b; }
static FN *fmt_sus_at, *fmt_sus_in;
static void fmt_suspect(FN *l) {
    if (l->k != 1) return; int co = fmt_lind(l->t); /* the indentation of the line the form opens on: chains of lets on one line are common */
    int last = l->nk - 1; while (last > 0 && l->kid[last]->k == 2) last--; FN *h = l->nk ? l->kid[0] : 0;
    if (!(fmt_is(h, "let") || fmt_is(h, "lets") || fmt_is(h, "chain") || fmt_is(h, "if") || fmt_is(h, "and") || fmt_is(h, "or") || fmt_is(h, "with") || fmt_is(h, "case"))) last = l->nk;
    for (int i = 1; i < last; i++) { FN *k = l->kid[i]; if (k->k == 2 || k->line <= l->line || !fmt_first_on_line(k->t)) continue; /* the continuation of a let or if may sit flush: chains */
        if (fmt_col(k->t) <= co && (!fmt_sus_at || k->line < fmt_sus_at->line)) { fmt_sus_at = k; fmt_sus_in = l; } } /* the earliest line: where it went wrong */
    for (int i = 0; i < l->nk; i++) fmt_suspect(l->kid[i]);
}
/* the first line of a file whose indentation contradicts its parens, or 0; *in_line, *head: the form it is inside */
static int fmt_paren_hint(const char *s, size_t n, int *in_line, char *head, size_t hn) {
    FN *top = fmt_parse(s, n); fmt_sus_at = 0; for (int j = 0; j < top->nk; j++) fmt_suspect(top->kid[j]);
    if (!fmt_sus_at) return 0; FN *h = fmt_sus_in->nk ? fmt_sus_in->kid[0] : 0; *in_line = fmt_sus_in->line;
    snprintf(head, hn, "%.*s", h && h->k == 0 ? (h->n > 40 ? 40 : h->n) : 0, h ? h->t : ""); return fmt_sus_at->line;
}
static void fmt_die_hint(const char *path) { /* added to any load error: the error may surface far from the slip */
    FILE *f = fopen(path, "rb"); if (!f) return; Buf b = { 0 }; char t[65536]; size_t k; while ((k = fread(t, 1, sizeof t, f)) > 0) bput(&b, t, k); fclose(f); if (!b.p) return;
    if (fmt_fix_parens(b.p, b.n, path, 0, "")) { fmt_fix_parens(b.p, b.n, path, stderr, "hint: add"); free(fo.p);
        fprintf(stderr, "%s: hint: `pure fmt --fix-parens %s` makes exactly these edits\n", path, path); free(b.p); return; }
    free(fo.p);
    char head[48]; int in, l = fmt_paren_hint(b.p, b.n, &in, head, sizeof head);
    if (l) fprintf(stderr, "%s:%d: hint: this line is indented as if it were outside the (%s form opened at line %d, but the parens put it inside: is a paren misplaced? (pure fmt shows the nesting)\n", path, l, head, in);
}
/* Close-paren counts repaired from the column-0 rule: a ( in column 0 starts a top-level form, so every form still open
 * there closes at the end of the last code line before it (where an agent miscounts a run of ))))), and a ) with
 * nothing open is one too many and goes.  Strings and comments are skipped.  The result goes in fo; each edit is
 * reported (to stderr with prefix, or nowhere if rep is 0).  Returns the number of edits.  Only counts are repaired:
 * a paren misplaced inside a form is left to the indentation check (fmt_suspect), which runs on the result. */
static int fmt_fix_parens(const char *s, size_t n, const char *path, FILE *rep, const char *verb) {
    fo = (Buf){ 0 }; bput(&fo, "", 0); int depth = 0, line = 1, edits = 0, cl = 0, top = 0; size_t code = 0; /* code: fo offset after the last code byte; cl: its line */
    const char *tops = 0; int topn = 0;
    for (size_t i = 0; i < n; i++) { char c = s[i];
        if (c == '\n') { line++; bput(&fo, &c, 1); continue; }
        if (c == ';') { while (i < n && s[i] != '\n') bput(&fo, &s[i++], 1); i--; continue; }
        if (c == '"') { bput(&fo, &c, 1); for (i++; i < n && s[i] != '"'; i++) { if (s[i] == '\n') line++; if (s[i] == '\\' && i + 1 < n) bput(&fo, &s[i++], 1); bput(&fo, &s[i], 1); }
            if (i < n) bput(&fo, "\"", 1); code = fo.n; cl = line; continue; }
        if (c == '(' && (i == 0 || s[i - 1] == '\n') && depth) {
            if (rep) fprintf(rep, "%s:%d: %s %d ) at the end of the line: the (%.*s form opened at line %d is not closed before the form at line %d\n", path, cl, verb, depth, topn, tops, top, line);
            Buf t = { 0 }; bput(&t, fo.p + code, fo.n - code); fo.n = code; for (int k = 0; k < depth; k++) bput(&fo, ")", 1); bput(&fo, t.p, t.n); free(t.p); edits++; depth = 0; }
        if (c == ')' && !depth) { if (rep) fprintf(rep, "%s:%d: %s one ) here: nothing is open (the form above is already closed)\n", path, line, strcmp(verb, "added") ? "hint: remove" : "removed"); edits++; continue; }
        if (c == '(') { if (!depth) { top = line; tops = s + i; topn = 0; int sp = 0; while (i + topn < n && topn < 40 && tops[topn] != '\n' && !(tops[topn] == ' ' && ++sp == 2)) topn++; tops++; if (topn) topn--; } depth++; }
        else if (c == ')') depth--;
        bput(&fo, &c, 1); if (c != ' ' && c != '\t' && c != '\r') { code = fo.n; cl = line; } }
    if (depth) { if (rep) fprintf(rep, "%s:%d: %s %d ) at the end of the line: the (%.*s form opened at line %d is not closed at the end of the file\n", path, cl, verb, depth, topn, tops, top);
        Buf t = { 0 }; bput(&t, fo.p + code, fo.n - code); fo.n = code; for (int k = 0; k < depth; k++) bput(&fo, ")", 1); bput(&fo, t.p, t.n); free(t.p); edits++; }
    return edits;
}
/* the tokens that matter (parens, atoms, strings, comments' text), for the check that formatting changed nothing else */
static void fmt_toks(FN *n, Buf *b) { if (n->k == 1) { bput(b, "(", 1); for (int i = 0; i < n->nk; i++) { fmt_toks(n->kid[i], b); bput(b, "\x01", 1); } bput(b, ")", 1); } else bput(b, n->t, n->n); }
static FN *fmt_parse(const char *s, size_t n) { fmt_p = fmt_base = s; fmt_e = s + n; fmt_line = 1; *fmt_err = 0; FN *top = fmt_new(1); fmt_seq(top, 0); return top; } /* check fmt_err */
/* the formatted text of s (malloc'd), or 0 with fmt_err/fmt_eline set */
static char *fmt_text(const char *s, size_t n, size_t *on) {
    FN *top = fmt_parse(s, n); if (*fmt_err) return 0;
    for (int i = 0; i < top->nk; i++) fmt_flatw(top->kid[i]);
    fo = (Buf){ 0 }; bput(&fo, "", 0);
    for (int i = 0; i < top->nk; i++) { FN *k = top->kid[i];
        if (i) { if (k->k == 2 && k->trail) bput(&fo, " ", 1); else { bput(&fo, "\n", 1); if (k->blank) bput(&fo, "\n", 1); } }
        fmt_node(k, 0, 0); }
    if (top->nk) bput(&fo, "\n", 1);
    Buf a = { 0 }, b = { 0 }; fmt_toks(top, &a); size_t outn = fo.n; FN *again = fmt_parse(fo.p, outn);
    if (*fmt_err) { snprintf(fmt_err, sizeof fmt_err, "internal error: the formatted text does not read back (%s)", fmt_err); fmt_eline = 0; free(fo.p); return 0; }
    fmt_toks(again, &b); int same = a.n == b.n && !memcmp(a.p, b.p, a.n); free(a.p); free(b.p);
    if (!same) { snprintf(fmt_err, sizeof fmt_err, "internal error: formatting would change the program; file left as it was"); fmt_eline = 0; free(fo.p); return 0; }
    *on = outn; return fo.p;
}
/* pure fmt [--check] [--width N] FILES | pure fmt - (stdin to stdout) */
static int fmt_main(int argc, char **argv) {
    int check = 0, bad = 0, nfiles = 0, parens = 0;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--check")) { check = 1; continue; }
        if (!strcmp(argv[i], "--parens")) { parens = 1; continue; }
        if (!strcmp(argv[i], "--fix-parens")) { parens = 2; continue; }
        if (!strcmp(argv[i], "--width") && i + 1 < argc) { fmt_width = atoi(argv[++i]); if (fmt_width < 20) fmt_width = 20; continue; }
        nfiles++; const char *path = argv[i]; size_t n; char *s;
        if (!strcmp(path, "-")) { Buf b = { 0 }; char t[65536]; size_t k; while ((k = fread(t, 1, sizeof t, stdin)) > 0) bput(&b, t, k); s = b.p ? b.p : strdup(""); n = b.n; path = "<stdin>"; }
        else s = read_file(path, &n);
        if (parens == 2) { int e = fmt_fix_parens(s, n, path, strcmp(path, "<stdin>") ? stdout : stderr, "added");
            if (e && strcmp(path, "<stdin>")) { char tmp[4096]; snprintf(tmp, sizeof tmp, "%s.fmt%d", path, (int)getpid()); FILE *f = fopen(tmp, "wb");
                if (!f || fwrite(fo.p, 1, fo.n, f) != fo.n || fclose(f)) die("cannot write %s", tmp); struct stat st; if (!stat(path, &st)) chmod(tmp, st.st_mode & 07777); if (rename(tmp, path)) die("cannot replace %s", path); }
            else if (!strcmp(path, "<stdin>")) fwrite(fo.p, 1, fo.n, stdout);
            free(s); s = fo.p; n = fo.n; } /* then the indentation check on the result */
        if (parens) { FN *top = fmt_parse(s, n); if (*fmt_err) { fprintf(stderr, "%s:%d: %s\n", path, fmt_eline, fmt_err); bad = 1; }
            (void)top; for (int j = 0; j < top->nk; j++) { fmt_sus_at = 0; fmt_suspect(top->kid[j]); if (fmt_sus_at) { bad = 1; FN *h = fmt_sus_in->nk ? fmt_sus_in->kid[0] : 0;
                printf("%s:%d: this line is indented as if it were outside the (%.*s form opened at line %d, but the parens put it inside: a paren is likely misplaced\n", path, fmt_sus_at->line, h && h->k == 0 ? h->n : 0, h ? h->t : "", fmt_sus_in->line); } }
            free(s); continue; }
        size_t on; char *o = fmt_text(s, n, &on);
        if (!o) { fprintf(stderr, "%s:%d: %s\n", path, fmt_eline, fmt_err); bad = 1; free(s); continue; }
        if (!strcmp(argv[i], "-")) fwrite(o, 1, on, stdout);
        else if (on != n || memcmp(o, s, n)) {
            if (check) { printf("%s: not formatted\n", path); bad = 1; }
            else { char tmp[4096]; snprintf(tmp, sizeof tmp, "%s.fmt%d", path, (int)getpid()); FILE *f = fopen(tmp, "wb"); if (!f || fwrite(o, 1, on, f) != on || fclose(f)) die("cannot write %s", tmp);
                struct stat st; if (!stat(path, &st)) chmod(tmp, st.st_mode & 07777); if (rename(tmp, path)) die("cannot replace %s", path); printf("%s\n", path); } }
        free(o); free(s); }
    if (!nfiles) die("usage: pure fmt [--check] [--width N] FILES... | pure fmt - (stdin to stdout)");
    return bad;
}
