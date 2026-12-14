/* ------------------------------------------------------------ sugar
 * Forms for writing by hand that are spelling for core forms (docs/tutorial.md, docs/design.md "Sugar").  conv in
 * src/ast.c hands every list to sugar() first, which rewrites it as the s-expression of the core form it means, so the
 * store, Merkle hashes, code keys, traces and proofs only ever see core forms: a definition written with sugar IS the
 * definition written without it (same hash), and nothing downstream (codegen, wasm, the prover) knows sugar exists.
 *   (cond c1 e1 c2 e2 ... default)   (if c1 e1 (if c2 e2 ... default))
 *   (+ a b c ...)                    (+ (+ a b) c) ...; likewise * band bor bxor min max and or
 *   (arr-of e0 e1 ... en)            (arr n+1 i (if (== i 0) e0 (if (== i 1) e1 ... en)))
 *   (str s0 s1 ... sn)               the pieces concatenated in one pass: the primitives (flat n i piece) folds over
 * (. field e), the record type left out, is resolved in conv (it needs the types of locals): see sx_ty there. */
static SX *sx_new(int k, int n, SX *at) {
    SX *x = sx_alloc(sizeof *x); memset(x, 0, sizeof *x); x->k = k; x->n = n; if (n) x->kid = sx_alloc(n * sizeof(SX *));
    if (at) { x->src = at->src; x->srclen = at->srclen; x->line = at->line; } return x; }
static SX *sx_atom(const char *s, SX *at) { SX *x = sx_new(1, 0, at); x->sym = intern(s, strlen(s)); return x; }
static SX *sx_num(i64 v, SX *at) { SX *x = sx_new(0, 0, at); x->v = v; return x; }
static SX *sx_call(const char *h, SX *a, SX *b, SX *c, SX *at) {
    SX *x = sx_new(2, 1 + !!a + !!b + !!c, at); x->kid[0] = sx_atom(h, at); int i = 1; if (a) x->kid[i++] = a; if (b) x->kid[i++] = b; if (c) x->kid[i++] = c; return x; }
static int sx_is(SX *x, const char *s) { return x && x->k == 1 && !strcmp(sym_name[x->sym], s); }
/* element i of n given expressions, chosen by the local named iv: (if (== iv 0) e0 (if (== iv 1) e1 ... en-1)) */
static SX *sx_pick(SX **e, int n, const char *iv, SX *at) {
    SX *r = e[n - 1]; for (int i = n - 2; i >= 0; i--) r = sx_call("if", sx_call("==", sx_atom(iv, at), sx_num(i, at), 0, at), e[i], r, at); return r; }
static SX *sugar(SX *x) {
    if (x->k != 2 || !x->n || x->kid[0]->k != 1) return x;
    const char *h = sym_name[x->kid[0]->sym]; int na = x->n - 1; SX **a = x->kid + 1;
    if (!strcmp(h, "cond")) {
        if (na < 3 || na % 2 == 0) die("(cond test1 value1 test2 value2 ... default): pairs of a test and its value, then the value when no test holds (given %d; every branch needs a value, so the default is required)", na);
        SX *r = a[na - 1]; for (int i = na - 3; i >= 0; i -= 2) r = sx_call("if", a[i], a[i + 1], r, x); return r; }
    static const char *va[] = { "+", "*", "band", "bor", "bxor", "min", "max", "and", "or", 0 };
    for (int k = 0; va[k]; k++) if (!strcmp(h, va[k]) && na > 2) { SX *r = sx_call(h, a[0], a[1], 0, x); for (int i = 2; i < na; i++) r = sx_call(h, r, a[i], 0, x); return r; }
    if (!strcmp(h, "arr-of")) {
        if (!na) die("(arr-of e0 e1 ...) needs at least one element (its type comes from them); an empty array is (zero (arr T))");
        return sx_call("arr", sx_num(na, x), sx_atom("%arr-of", x), sx_pick(a, na, "%arr-of", x), x); }
    if (!strcmp(h, "str")) {
        if (!na) { SX *s = sx_new(3, 0, x); s->str = (u8 *)""; return s; }
        SX *r = sx_call("flat nil", 0, 0, 0, x); for (int i = 0; i < na; i++) r = sx_call("flat link", r, a[i], 0, x); /* what (flat n i piece) folds to */
        return sx_call("flat join", r, 0, 0, x); }
    return x;
}

/* ------------------------------------------------------------ hints for common mistakes
 * Appended to load errors: a near name for a misspelt one, the spelling Pure uses for a word other languages use. */
static int edit_dist(const char *a, const char *b) { /* Levenshtein, capped: names are short */
    int n = strlen(a), m = strlen(b); if (n > 63 || m > 63) return 99; int d[64][64];
    for (int i = 0; i <= n; i++) d[i][0] = i; for (int j = 0; j <= m; j++) d[0][j] = j;
    for (int i = 1; i <= n; i++) for (int j = 1; j <= m; j++) { int c = d[i - 1][j - 1] + (a[i - 1] != b[j - 1]), u = d[i - 1][j] + 1, l = d[i][j - 1] + 1; d[i][j] = c < u ? (c < l ? c : l) : (u < l ? u : l); }
    return d[n][m]; }
/* is cand close to the name s a person meant?  a small edit, or the same last piece under a module prefix (concat, bytes.concat) */
static int near_name(const char *s, const char *cand) {
    if (!strcmp(s, cand) || cand[0] == '%' || strchr(cand, ' ')) return 0; int n = strlen(s), d = edit_dist(s, cand);
    if (d <= (n <= 3 ? 1 : n <= 6 ? 2 : 3)) return 1;
    const char *dot = strrchr(cand, '.'); return dot && dot[1] && !strchr(s, '.') && !strcmp(dot + 1, s); }
static const char *word_hint(const char *s) { /* words from other languages */
    static const char *w[][2] = {
        { "nil", "there is no nil: every value has a type; use (zero T) for T's empty value, or an option sum (lib/list.pure: list.option<T>)" },
        { "null", "there is no null: use (zero T), or an option sum (lib/list.pure: list.option<T>)" }, { "none", "there is no none: use (zero T), or an option sum" },
        { "else", "if always takes its else as the third part: (if c then else); for several tests, (cond t1 v1 t2 v2 default)" },
        { "self", "there is no self: pass the record as a parameter and read it with (. field r)" }, { "this", "there is no this: pass the record as a parameter" },
        { "print", "there is no I/O inside a function: return the output as a value (docs/programs.md)" }, { "println", "there is no I/O inside a function: return the output as a value (docs/programs.md)" },
        { "concat", "concatenate bytes with (str a b c) or bytes.concat (lib/bytes.pure)" }, { "append", "concatenate bytes with (str a b c); add to an array with list.push (lib/list.pure)" },
        { "length", "the length of an array or bytes is (len x)" }, { "size", "the length of an array or bytes is (len x)" }, { "count", "the length of an array or bytes is (len x)" },
        { "string", "strings are bytes: (s bytes)" }, { "str", "strings are bytes: (s bytes)" }, { "text", "strings are bytes: (s bytes)" },
        { "bool", "booleans are ints: 0 is false, anything else true (true and false are 1 and 0)" }, { "boolean", "booleans are ints: 0 is false, anything else true" },
        { "list", "arrays are (arr T); literals (arr-of a b c)" }, { "vec", "arrays are (arr T); literals (arr-of a b c)" }, { "array", "arrays are (arr T); literals (arr-of a b c)" },
        { "int64", "integers are int (64-bit, wrapping)" }, { "i64", "integers are int (64-bit, wrapping)" }, { "double", "floating point is float" }, { "f64", "floating point is float" },
        { "fn", "functions are top-level (def name (params) body); there are no closures or function values" }, { "lambda", "functions are top-level (def name (params) body); there are no closures or function values" },
        { "defn", "a function is (def name (params) body)" }, { "define", "a function is (def name (params) body)" }, { "struct", "a record type is (rec R (field T) ...)" }, { "enum", "a sum type is (sum S (variant (field T) ...) ...)" },
        { "match", "pattern matching is (case S e (variant (x ...) body) ...)" }, { "switch", "several tests: (cond t1 v1 t2 v2 default); variants of a sum: (case S e ...)" },
        { "return", "a function's value is its body's value; there is no return" }, { "loop", "loops are (for i lo hi acc init body) and (while i lo hi acc init cond body)" },
        { "=", "equality of ints is (== a b); of bytes (bytes-same a b) or bytes.eq" }, { "eq", "equality of ints is (== a b); of bytes (bytes-same a b) or bytes.eq" }, { "equal", "equality of ints is (== a b); of bytes (bytes-same a b) or bytes.eq" },
        { "!", "negation is (not x)" }, { "&&", "(and a b ...)" }, { "||", "(or a b ...)" }, { "mod", "remainder is (% a b)" }, { "rem", "remainder is (% a b)" }, { "<<", "(shl a n)" }, { ">>", "(shr a n)" },
        { "&", "(band a b)" }, { "|", "(bor a b)" }, { "^", "(bxor a b)" }, { "-", "subtraction takes two: (- a b); negation (neg a)" }, { 0, 0 } };
    for (int i = 0; w[i][0]; i++) if (!strcmp(s, w[i][0])) return w[i][1]; return 0; }
