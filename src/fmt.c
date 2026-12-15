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
static int fmt_locate(const char *s, size_t n, const char *path, FILE *rep, const char *verb); static void fmt_free(struct FN *n); static int fmt_is(struct FN *a, const char *s);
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
    int hdr = n->kid[0]->k == 1 ? -1 : fmt_header(n, np), lets = fmt_is(n->kid[0], "lets") || (fmt_is(n->kid[0], "if") && np > 3), ci = col + 2, c = col + 1;
    if (lets && np > 3 && fmt_is(n->kid[0], "if")) hdr = 2; /* (if c1 e1 / c2 e2 / ... / else): an arm per line */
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
static FN *fmt_sus_at, *fmt_sus_in; static int fmt_sus_n;
static void fmt_suspect(FN *l) {
    if (l->k != 1) return; int co = fmt_lind(l->t); /* the indentation of the line the form opens on: chains of lets on one line are common */
    int last = l->nk - 1; while (last > 0 && l->kid[last]->k == 2) last--; FN *h = l->nk ? l->kid[0] : 0;
    int np = 0; for (int i = 1; i < l->nk; i++) np += l->kid[i]->k != 2;
    int arms = fmt_is(h, "if") && np > 3, part = 0; /* a multi-arm if: a condition may start a line flush (a chain), a value may not */
    if (!(fmt_is(h, "let") || fmt_is(h, "lets") || fmt_is(h, "chain") || fmt_is(h, "if") || fmt_is(h, "and") || fmt_is(h, "or") || fmt_is(h, "with") || fmt_is(h, "case"))) last = l->nk;
    else if ((fmt_is(h, "and") || fmt_is(h, "or")) && np > 2) last = 2; /* the parts of an and/or continue a chain: flush is fine */
    for (int i = 1; i < last; i++) { FN *k = l->kid[i]; if (k->k == 2) continue; part++;
        if (k->line <= l->line || !fmt_first_on_line(k->t)) continue; /* the continuation of a let or if may sit flush: chains */
        if (fmt_col(k->t) < co + !(arms && part % 2)) { fmt_sus_n++; if (!fmt_sus_at || k->line < fmt_sus_at->line) { fmt_sus_at = k; fmt_sus_in = l; } } } /* the earliest line: where it went wrong */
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
    int le = fmt_locate(b.p, b.n, path, stderr, "hint"); Buf L = fo;
    if (fmt_fix_parens(L.p, L.n, path, 0, "")) { free(fo.p); fmt_fix_parens(L.p, L.n, path, stderr, "hint: add"); le = 1; }
    free(fo.p); free(L.p);
    if (le) { fprintf(stderr, "%s: hint: `pure fmt --fix-parens %s` makes exactly these edits\n", path, path); free(b.p); return; }
    char head[48]; int in, l = fmt_paren_hint(b.p, b.n, &in, head, sizeof head);
    if (l) fprintf(stderr, "%s:%d: hint: this line is indented as if it were outside the (%s form opened at line %d, but the parens put it inside: is a paren misplaced? (pure fmt shows the nesting)\n", path, l, head, in);
}
/* Close-paren counts repaired from the column-0 rule: a ( in column 0 starts a top-level form, so every form still open
 * there closes at the end of the last code line before it (where an agent miscounts a run of ))))), and a ) with
 * nothing open is one too many and goes.  Strings and comments are skipped.  The result goes in fo; each edit is
 * reported (to stderr with prefix, or nowhere if rep is 0).  Returns the number of edits.  Only counts are repaired:
 * a paren misplaced inside a form is left to the indentation check (fmt_suspect), which runs on the result. */
static int fmt_skip[256], fmt_nskip; /* top-level forms (first line) fmt_locate narrowed to 2-3 lines, none of them the form's last: the column-0 repair would put the paren where the slip is not */
static int fmt_skipped(int line) { for (int i = 0; i < fmt_nskip; i++) if (fmt_skip[i] == line) return 1; return 0; }
static int fmt_fix_parens(const char *s, size_t n, const char *path, FILE *rep, const char *verb) {
    fo = (Buf){ 0 }; bput(&fo, "", 0); int depth = 0, line = 1, edits = 0, cl = 0, top = 0; size_t code = 0; /* code: fo offset after the last code byte; cl: its line */
    const char *tops = 0; int topn = 0;
    for (size_t i = 0; i < n; i++) { char c = s[i];
        if (c == '\n') { line++; bput(&fo, &c, 1); continue; }
        if (c == ';') { while (i < n && s[i] != '\n') bput(&fo, &s[i++], 1); i--; continue; }
        if (c == '"') { bput(&fo, &c, 1); for (i++; i < n && s[i] != '"'; i++) { if (s[i] == '\n') line++; if (s[i] == '\\' && i + 1 < n) bput(&fo, &s[i++], 1); bput(&fo, &s[i], 1); }
            if (i < n) bput(&fo, "\"", 1); code = fo.n; cl = line; continue; }
        if (c == '(' && (i == 0 || s[i - 1] == '\n') && depth && fmt_skipped(top)) depth = 0; /* left for the agent: the lines are listed */
        if (c == '(' && (i == 0 || s[i - 1] == '\n') && depth) {
            if (rep) fprintf(rep, "%s:%d: %s %d ) at the end of the line: the (%.*s form opened at line %d is not closed before the form at line %d\n", path, cl, verb, depth, topn, tops, top, line);
            Buf t = { 0 }; bput(&t, fo.p + code, fo.n - code); fo.n = code; for (int k = 0; k < depth; k++) bput(&fo, ")", 1); bput(&fo, t.p, t.n); free(t.p); edits++; depth = 0; }
        if (c == ')' && !depth && fmt_skipped(top)) { bput(&fo, &c, 1); continue; }
        if (c == ')' && !depth) { if (rep) fprintf(rep, "%s:%d: %s one ) here: nothing is open (the form above is already closed)\n", path, line, strcmp(verb, "added") ? "hint: remove" : "removed"); edits++; continue; }
        if (c == '(') { if (!depth) { top = line; tops = s + i; topn = 0; int sp = 0; while (i + topn < n && topn < 40 && tops[topn] != '\n' && !(tops[topn] == ' ' && ++sp == 2)) topn++; tops++; if (topn) topn--; } depth++; }
        else if (c == ')') depth--;
        bput(&fo, &c, 1); if (c != ' ' && c != '\t' && c != '\r') { code = fo.n; cl = line; } }
    if (depth && fmt_skipped(top)) depth = 0;
    if (depth) { if (rep) fprintf(rep, "%s:%d: %s %d ) at the end of the line: the (%.*s form opened at line %d is not closed at the end of the file\n", path, cl, verb, depth, topn, tops, top);
        Buf t = { 0 }; bput(&t, fo.p + code, fo.n - code); fo.n = code; for (int k = 0; k < depth; k++) bput(&fo, ")", 1); bput(&fo, t.p, t.n); free(t.p); edits++; }
    return edits;
}
/* Argument counts the reader enforces, for telling a right repair from a wrong one: closing a run of ))) one line early
 * or late still reads, but leaves some if with 2 or 4 parts.  (arr and bytes are left out: they are also type names.) */
static int fmt_arity_bad(FN *l) {
    if (!l || l->k != 1) return 0; int bad = 0, m = 0; FN *h = 0;
    for (int i = 0; i < l->nk; i++) { if (l->kid[i]->k == 2) continue; if (!m) h = l->kid[i]; m++; bad += fmt_arity_bad(l->kid[i]); }
    if (!h || h->k != 0) return bad;
    static const struct { const char *s; int n; } tb[] = { { "not", 1 }, { "let", 3 }, { "len", 1 }, { "get", 3 }, { "bget", 3 },
        { "flat", 3 }, { "for", 6 }, { "while", 7 }, { "set", 3 }, { "bset", 3 }, { ".", 3 }, { "+", 2 }, { "*", 2 }, { "==", 2 }, { "!=", 2 }, { "<", 2 }, { "<=", 2 }, { ">", 2 }, { ">=", 2 } };
    for (size_t i = 0; i < sizeof tb / sizeof *tb; i++) if (fmt_is(h, tb[i].s)) return bad + (m - 1 != tb[i].n);
    if (fmt_is(h, "lets")) return bad + (m < 4 || m % 2);
    if (fmt_is(h, "if")) return bad + (m < 4 || m % 2);
    if (fmt_is(h, "and") || fmt_is(h, "or")) return bad + (m < 3);
    return bad;
}
/* Lines whose indentation disagrees with their depth: for two consecutive code lines, a deeper start should sit further
 * right, an equal one at the same column, a shallower one further left.  Agents indent what they mean, so among repairs
 * that read the same to the arity check, the one that makes the parens agree with the indentation is the slipped line. */
static int fmt_indent_bad(const char *s, size_t n) {
    int bad = 0, d = 0, pd = -1, pc = -1; size_t i = 0;
    while (i < n) { int c = 0; while (i < n && s[i] == ' ') { c++; i++; }
        int code = i < n && s[i] != '\n' && s[i] != ';' && s[i] != ')';
        if (code) { if (pd >= 0 && ((c > pc) != (d > pd) || (c == pc) != (d == pd))) bad++; pd = d; pc = c; }
        for (; i < n && s[i] != '\n'; i++) { char ch = s[i];
            if (ch == ';') { while (i < n && s[i] != '\n') i++; break; }
            if (ch == '"') { for (i++; i < n && s[i] != '"'; i++) if (s[i] == '\\') i++; continue; }
            if (ch == '(') d++; else if (ch == ')') d--; }
        i++; }
    return bad;
}
/* Where in a top-level form a miscounted run of ) is.  Agents edit by replacing text, so the slip is a run of ) at the
 * end of some line inside the form, not at its end where the column-0 rule (fmt_fix_parens) puts the repair.  For each
 * form whose count is off by 1 or 2, try the edit at the end of every line of it: keep the edits after which the form
 * reads as one form and the fewest fixed-arity forms (if, let, and, or, ...) have the wrong number of parts.  One such
 * line: apply it (into fo) and report it; several: report up to three and apply nothing.  Returns the edits applied. */
static int fmt_locate(const char *s, size_t n, const char *path, FILE *rep, const char *verb) {
    Buf r = { 0 }; bput(&r, "", 0); int edits = 0; size_t i = 0, done = 0; fmt_nskip = 0;
    while (i < n) {
        size_t a = i; int bal = 0, line0 = 1; for (size_t k = 0; k < a; k++) line0 += s[k] == '\n';
        size_t j = a; int first = 1;   /* the form: from a ( in column 0 to the next one */
        for (; j < n; j++) { char c = s[j];
            if (c == '(' && (j == 0 || s[j - 1] == '\n') && !first) break;
            if (c == '(' && (j == 0 || s[j - 1] == '\n')) first = 0;
            if (c == ';') { while (j < n && s[j] != '\n') j++; continue; }
            if (c == '"') { for (j++; j < n && s[j] != '"'; j++) if (s[j] == '\\') j++; continue; }
            if (c == '(') bal++; else if (c == ')') bal--; }
        i = j;
        if (first || !bal || bal > 2 || bal < -2) continue;
        /* the end of the code on each line of the form */
        size_t ends[4096]; int lines[4096], ne = 0, ln = line0; size_t ce = 0; int has = 0;
        for (size_t k = a; k < j && ne < 4096; k++) { char c = s[k];
            if (c == '\n') { if (has) { ends[ne] = ce; lines[ne++] = ln; } has = 0; ln++; continue; }
            if (c == ';') { while (k + 1 < j && s[k + 1] != '\n') k++; continue; }
            if (c == '"') { for (k++; k < j && s[k] != '"'; k++) if (s[k] == '\\') k++; }
            else if (c == ' ' || c == '\t' || c == '\r') continue;
            ce = k + 1; has = 1; }
        if (has && ne < 4096) { ends[ne] = ce; lines[ne++] = ln; }
        int best = 1 << 30, nb = 0, bl[3] = { 0 }; size_t bo[3] = { 0 };
        Buf t = { 0 };
        for (int e = 0; e < ne; e++) { size_t at = ends[e];
            if (bal < 0) { int run = 0; while (run < -bal && at - run > a && s[at - run - 1] == ')') run++; if (run < -bal) continue; }
            t.n = 0; bput(&t, s + a, at - a - (bal < 0 ? -bal : 0)); if (bal > 0) for (int q = 0; q < bal; q++) bput(&t, ")", 1); bput(&t, s + at, j - at);
            FN *top = fmt_parse(t.p, t.n); int lists = 0; for (int q = 0; q < top->nk; q++) lists += top->kid[q]->k == 1;
            if (*fmt_err || lists != 1) { fmt_free(top); continue; }
            int v = 0; for (int q = 0; q < top->nk; q++) v += fmt_arity_bad(top->kid[q]);
            fmt_sus_n = 0; fmt_sus_at = 0; for (int q = 0; q < top->nk; q++) fmt_suspect(top->kid[q]); int ib = fmt_indent_bad(t.p, t.n); v = (v * 256 + (ib < 255 ? ib : 255)) * 64 + (fmt_sus_n < 63 ? fmt_sus_n : 63); fmt_free(top); /* then indentation that contradicts the parens */
            if (v < best) { best = v; nb = 0; }
            if (v == best) { if (nb < 3) { bl[nb] = lines[e]; bo[nb] = at; } nb++; } }
        free(t.p); *fmt_err = 0;
        if (!nb || nb > 3) continue;
        FN *h0 = 0; const char *hs = s + a + 1; int hn = 0; while (a + 1 + hn < j && hn < 40 && !strchr(" \n\t\r()", hs[hn])) hn++; (void)h0;
        int hl = hn; const char *nm = hs + hn; while (nm < s + j && *nm == ' ') nm++; int nn = 0; while (nm + nn < s + j && nn < 40 && !strchr(" \n\t\r()", nm[nn])) nn++;
        if (nb == 1) {
            bput(&r, s + done, bo[0] - (bal < 0 ? -bal : 0) - done); if (bal > 0) for (int q = 0; q < bal; q++) bput(&r, ")", 1); done = bo[0]; edits++;
            if (rep) fprintf(rep, "%s:%d: %s %d ) at the end of this line: in the (%.*s %.*s form (line %d), the only line where that leaves every if, let, and, or with its number of parts\n",
                path, bl[0], bal > 0 ? (strcmp(verb, "added") ? "hint: add" : "added") : (strcmp(verb, "added") ? "hint: remove" : "removed"), bal > 0 ? bal : -bal, hl, hs, nn, nm, line0); }
        else { int last = 0; for (int q = 0; q < nb; q++) last |= bl[q] == lines[ne - 1];
            if (!last && fmt_nskip < 256) fmt_skip[fmt_nskip++] = line0; /* not at the form's end: no column-0 repair, the agent picks the line */
            if (rep) { fprintf(rep, "%s:%d: hint: the (%.*s %.*s form is %d ) %s; the run of ) to %s is at the end of line", path, bl[0], hl, hs, nn, nm, bal > 0 ? bal : -bal, bal > 0 ? "short" : "over", bal > 0 ? "lengthen" : "shorten", line0);
            for (int q = 0; q < nb; q++) fprintf(rep, "%s %d", q ? (q == nb - 1 ? " or" : ",") : "", bl[q]); fprintf(rep, "%s\n", last ? "" : " (not repaired: pick the line its indentation means)"); } }
    }
    bput(&r, s + done, n - done); fo = r; return edits;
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
        if (parens == 2) { FILE *rp = strcmp(path, "<stdin>") ? stdout : stderr; int e = fmt_locate(s, n, path, rp, "added"); Buf L = fo; free(s); s = L.p; n = L.n;
            e += fmt_fix_parens(s, n, path, rp, "added");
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
