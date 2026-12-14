/* ------------------------------------------------------------ hints for common mistakes
 * Appended to load errors (the error path only: nothing here runs on a load that succeeds): a near name for a misspelt one, the spelling Pure uses for a word other languages use. */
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
        { "else", "if always takes its else as the third part: (if c then else); for several tests, nest ifs" },
        { "self", "there is no self: pass the record as a parameter and read it with (. field r)" }, { "this", "there is no this: pass the record as a parameter" },
        { "print", "there is no I/O inside a function: return the output as a value (docs/programs.md)" }, { "println", "there is no I/O inside a function: return the output as a value (docs/programs.md)" },
        { "concat", "concatenate bytes with bytes.concat (lib/bytes.pure), or many pieces in one pass with (flat n i piece)" }, { "append", "concatenate bytes with bytes.concat or (flat n i piece); add to an array with list.push (lib/list.pure)" },
        { "length", "the length of an array or bytes is (len x)" }, { "size", "the length of an array or bytes is (len x)" }, { "count", "the length of an array or bytes is (len x)" },
        { "string", "strings are bytes: (s bytes)" }, { "text", "strings are bytes: (s bytes)" },
        { "bool", "booleans are ints: 0 is false, anything else true (true and false are 1 and 0)" }, { "boolean", "booleans are ints: 0 is false, anything else true" },
        { "list", "arrays are (arr T), built with (arr n i body)" }, { "vec", "arrays are (arr T), built with (arr n i body)" }, { "array", "arrays are (arr T), built with (arr n i body)" },
        { "int64", "integers are int (64-bit, wrapping)" }, { "i64", "integers are int (64-bit, wrapping)" }, { "double", "floating point is float" }, { "f64", "floating point is float" },
        { "fn", "functions are top-level (def name (params) body); there are no closures or function values" }, { "lambda", "functions are top-level (def name (params) body); there are no closures or function values" },
        { "defn", "a function is (def name (params) body)" }, { "define", "a function is (def name (params) body)" }, { "struct", "a record type is (rec R (field T) ...)" }, { "enum", "a sum type is (sum S (variant (field T) ...) ...)" },
        { "match", "pattern matching is (case S e (variant (x ...) body) ...)" }, { "switch", "several tests: nested ifs; variants of a sum: (case S e ...)" },
        { "return", "a function's value is its body's value; there is no return" }, { "loop", "loops are (for i lo hi acc init body) and (while i lo hi acc init cond body)" },
        { "=", "equality of ints is (== a b); of bytes (bytes-same a b) or bytes.eq" }, { "eq", "equality of ints is (== a b); of bytes (bytes-same a b) or bytes.eq" }, { "equal", "equality of ints is (== a b); of bytes (bytes-same a b) or bytes.eq" },
        { "!", "negation is (not x)" }, { "&&", "(and a b)" }, { "||", "(or a b)" }, { "mod", "remainder is (% a b)" }, { "rem", "remainder is (% a b)" }, { "<<", "(shl a n)" }, { ">>", "(shr a n)" },
        { "&", "(band a b)" }, { "|", "(bor a b)" }, { "^", "(bxor a b)" }, { "-", "subtraction takes two: (- a b); negation (neg a)" }, { 0, 0 } };
    for (int i = 0; w[i][0]; i++) if (!strcmp(s, w[i][0])) return w[i][1]; return 0; }
