#ifndef PURE_PROVE_ID /* the sources a verdict depends on (Makefile, PROVE_ID): a change to the host or the tools keeps every proof */
#ifndef PURE_BUILD_ID
#define PURE_BUILD_ID 0
#endif
#define PURE_PROVE_ID PURE_BUILD_ID
#endif
typedef int64_t i64; typedef uint64_t u64; typedef uint32_t u32; typedef uint16_t u16; typedef uint8_t u8;

/* die_jmp: pure serve --reload parses a saved file under it, so a syntax error rejects the reload instead of ending the server */
static jmp_buf *die_jmp; static char die_msg[512];
static void (*die_hint)(const char *path); /* after an error in a file: where its indentation says a paren is misplaced (src/fmt.c) */
/* diagnostics: while files load, rl_path names the file and diag_line the line being read or checked, so every
 * error says where it is (path:line: ...).  src_line counts newlines incrementally: reading moves forward. */
static const char *rl_base, *rl_end, *rl_ptr, *rl_path; static int rl_line, rl_fixed, diag_line;
static int src_line(const char *p) { if (rl_fixed) return rl_fixed; if (!rl_base || p < rl_base || p > rl_end) return 0;
    if (p < rl_ptr) { rl_ptr = rl_base; rl_line = 1; } for (; rl_ptr < p; rl_ptr++) rl_line += *rl_ptr == '\n'; return rl_line; }
static void die(const char *f, ...) { va_list a; va_start(a, f); char pre[300] = "";
    if (rl_path && diag_line > 0) snprintf(pre, sizeof pre, "%s:%d: ", rl_path, diag_line);
    if (die_jmp) { int k = snprintf(die_msg, sizeof die_msg, "%s", pre); vsnprintf(die_msg + k, sizeof die_msg - k, f, a); va_end(a); jmp_buf *j = die_jmp; die_jmp = 0; longjmp(*j, 1); }
    fputs(pre, stderr); vfprintf(stderr, f, a); va_end(a); fputc('\n', stderr);
    if (die_hint && rl_path && diag_line > 0) { void (*h)(const char *) = die_hint; die_hint = 0; h(rl_path); } exit(1); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static int name_in_prefixes(const char *n, const char *l) { /* l: prefixes separated by commas */
    for (;;) { const char *e = strchr(l, ','); size_t k = e ? (size_t)(e - l) : strlen(l); if (k && !strncmp(n, l, k)) return 1; if (!e) return 0; l = e + 1; } }
static void *xmalloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) die("oom"); return p; }
static void *xcalloc(size_t n, size_t s) { void *p = calloc(n ? n : 1, s); if (!p) die("oom"); return p; }

/* ------------------------------------------------------------ buffers */
typedef struct { char *p; size_t n, cap; } Buf;
static void bput(Buf *b, const void *s, size_t n) {
    if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2; b->p = realloc(b->p, b->cap); }
    if (n) memcpy(b->p + b->n, s, n); b->n += n; b->p[b->n] = 0;
}
static void bgrow(Buf *b, size_t n) { if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2; b->p = realloc(b->p, b->cap); } } /* room for n more bytes */
static void bprintf(Buf *b, const char *f, ...) {
    char tmp[256]; va_list a; va_start(a, f); int n = vsnprintf(tmp, sizeof tmp, f, a); va_end(a);
    if (n < (int)sizeof tmp) { bput(b, tmp, n); return; }
    char *big = xmalloc(n + 1); va_start(a, f); vsnprintf(big, n + 1, f, a); va_end(a); bput(b, big, n); free(big);
}

/* ------------------------------------------------------------ hashing
 * H is a 128-bit content address (BLAKE3, src/blake3.c).  hfast is a non-cryptographic
 * mix for in-process hash tables only: nothing keyed by it is persisted or trusted. */
typedef struct { u64 a, b; } H;
static u64 fmix(u64 k) { k ^= k >> 33; k *= 0xff51afd7ed558ccdULL; k ^= k >> 33; k *= 0xc4ceb9fe1a85ec53ULL; k ^= k >> 33; return k; }
static u64 rotl(u64 x, int r) { return (x << r) | (x >> (64 - r)); }
static H hfast(const void *pv, size_t n) {
    const u8 *p = pv; u64 a = 0x243F6A8885A308D3ULL ^ n, b = 0x13198A2E03707344ULL; size_t i = 0;
    for (; i + 8 <= n; i += 8) { u64 w; memcpy(&w, p + i, 8); a = fmix(a ^ w) + rotl(b, 23); b = fmix(b ^ (w * 0x9E3779B97F4A7C15ULL)) + rotl(a, 41); }
    u64 w = 0; memcpy(&w, p + i, n - i); w ^= (u64)(n - i) << 56;
    a = fmix(a ^ w) + rotl(b, 23); b = fmix(b ^ (w * 0x9E3779B97F4A7C15ULL)) + rotl(a, 41);
    return (H){ fmix(a ^ rotl(b, 13)), fmix(b ^ rotl(a, 29)) };
}
static int heq(H x, H y) { return x.a == y.a && x.b == y.b; }

/* ------------------------------------------------------------ symbols */
#define MAXSYM (1 << 20)
static char *sym_name[MAXSYM]; static int nsym;
static int *sym_ht; static int sym_htcap;
static int intern(const char *s, int n) {
    if (!sym_ht) { if (!sym_htcap) sym_htcap = 1 << 21; sym_ht = xcalloc(sym_htcap, sizeof(int)); }
    u64 h = hfast(s, n).a;
    for (u64 i = h & (sym_htcap - 1);; i = (i + 1) & (sym_htcap - 1)) {
        int id = sym_ht[i];
        if (!id) {
            if (nsym >= MAXSYM - 1) die("too many symbols");
            char *c = xmalloc(n + 1); memcpy(c, s, n); c[n] = 0; sym_name[nsym] = c; sym_ht[i] = nsym + 1; return nsym++;
        }
        if (!strncmp(sym_name[id - 1], s, n) && !sym_name[id - 1][n]) return id - 1;
    }
}

/* ------------------------------------------------------------ reader */
typedef struct SX { u8 k; int n; i64 v; int sym; struct SX **kid; const char *src; int srclen, line; u8 *str; } SX; /* k: 0 int, 1 sym, 2 list, 3 string (bytes in str, length in v) */
static const char *rp, *rend;
/* SX trees live only until their form is converted (nothing keeps them), so they are bump-allocated and
 * the whole arena is dropped at the next top-level read: parsing does no malloc per node */
static char *sx_ar; static size_t sx_arn, sx_arcap; static SX **sx_stk; static int sx_nstk, sx_capstk;
static void *sx_alloc(size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (sx_arn + n > sx_arcap) { /* a new chunk, headed [previous chunk][capacity]; earlier chunks stay valid until released */
        size_t c = (n > (1 << 20) ? n : (1 << 20)) + 16; char *p = xmalloc(c); *(char **)p = sx_ar; *(size_t *)(p + 8) = c; sx_ar = p; sx_arn = 16; sx_arcap = c; }
    void *r = sx_ar + sx_arn; sx_arn += n; return r;
}
/* a nested reader (a fixture file read while its (fixture ...) form is converted) releases back to a mark, not to empty */
typedef struct { char *ar; size_t arn, arcap; } SxMark;
static SxMark sx_mark(void) { return (SxMark){ sx_ar, sx_arn, sx_arcap }; }
static void sx_release(SxMark m) { while (sx_ar != m.ar) { char *nx = *(char **)sx_ar; free(sx_ar); sx_ar = nx; } sx_arn = m.arn; sx_arcap = m.arcap; }
static void sx_reset(void) { while (sx_ar && *(char **)sx_ar) { char *nx = *(char **)sx_ar; free(sx_ar); sx_ar = nx; } sx_arn = 16; sx_arcap = sx_ar ? *(size_t *)(sx_ar + 8) : 0; }
static u8 sx_delim[256];
static void skipws(void) { for (;;) { while (rp < rend && (*rp == ' ' || *rp == '\n' || *rp == '\t' || *rp == '\r')) rp++; if (rp < rend && *rp == ';') { while (rp < rend && *rp != '\n') rp++; continue; } return; } }
/* A missing close paren makes a form swallow the forms after it, and the error then surfaces far away (a wrong arity, a
 * type error, a duplicate).  In a file every top-level form starts in column 0 and nothing nested does (true of every
 * .pure file in the repository), so a ( in column 0 inside an open form is reported where it happens, naming the
 * form that is not closed.  rd_lo..rd_hi: the file text being loaded (load_forms), not generated expansions. */
static const char *rd_lo, *rd_hi, *rd_top; static int rd_depth, rd_topline;
static SX *readx_go(void) {
    skipws(); if (rp >= rend) { diag_line = src_line(rp); die("unexpected end of input"); }
    SX *x = sx_alloc(sizeof *x); memset(x, 0, sizeof *x); x->src = rp; x->line = src_line(rp);
    if (*rp == '(' && rd_depth && rp >= rd_lo && rp < rd_hi && (rp == rd_lo || rp[-1] == '\n')) {
        int n = 0, sp = 0; while (rd_top + n < rend && n < 60 && rd_top[n] != '\n' && !(rd_top[n] == ' ' && ++sp == 2)) n++; /* "(def name" */
        diag_line = x->line; die("a form starts in column 0 inside the form opened at line %d, %.*s...: that form is missing a close paren before this line", rd_topline, n, rd_top); }
    if (*rp == '(') {
        if (!rd_depth) { rd_top = rp; rd_topline = x->line; } rd_depth++;
        rp++; x->k = 2; int base = sx_nstk;
        for (;;) { skipws(); if (rp >= rend) { diag_line = x->line; die("unclosed ( (this one has no matching ))"); } if (*rp == ')') { rp++; break; }
            SX *k = readx_go(); if (sx_nstk == sx_capstk) { sx_capstk = sx_capstk ? 2 * sx_capstk : 1024; sx_stk = realloc(sx_stk, sx_capstk * sizeof(SX *)); } sx_stk[sx_nstk++] = k; }
        x->n = sx_nstk - base; x->kid = sx_alloc(x->n * sizeof(SX *) + 1); memcpy(x->kid, sx_stk + base, x->n * sizeof(SX *)); sx_nstk = base; rd_depth--;
    } else if (*rp == ')') { diag_line = x->line; die("unexpected ) (one too many closes the form above it)"); }
    else if (*rp == '"') { /* "..." with escapes \\ \" \n \t \r \0 \xHH; any byte is representable */
        rp++; Buf b = { 0 }; diag_line = x->line;
        for (;;) { if (rp >= rend) die("unclosed string"); u8 c = *rp++; if (c == '"') break;
            if (c == '\\') { if (rp >= rend) die("bad escape"); c = *rp++;
                if (c == 'n') c = '\n'; else if (c == 't') c = '\t'; else if (c == 'r') c = '\r'; else if (c == '0') c = 0;
                else if (c == 'x') { if (rend - rp < 2 || !isxdigit((u8)rp[0]) || !isxdigit((u8)rp[1])) die("bad \\x escape"); char h[3] = { rp[0], rp[1], 0 }; c = (u8)strtol(h, 0, 16); rp += 2; }
                else if (c != '\\' && c != '"') die("bad escape"); }
            bput(&b, &c, 1); }
        x->k = 3; x->v = b.n; x->str = (u8 *)b.p; } /* the bytes outlive the form: the K_STR node keeps them */
    else {
        if (!sx_delim[' ']) for (const char *d = " \n\t\r();"; *d; d++) sx_delim[(u8)*d] = 1;
        const char *s = rp; while (rp < rend && !sx_delim[(u8)*rp]) rp++;
        int n = rp - s, neg = n > 1 && s[0] == '-', i = neg; u64 v = 0;
        /* a decimal literal; out of range saturates, as strtoll did */
        int num = n > neg && n < 64; for (int j = neg; num && j < n; j++) num = s[j] >= '0' && s[j] <= '9';
        if (num) { int ovf = 0; for (; i < n; i++) { u64 d = s[i] - '0'; if (v > (u64)INT64_MAX / 10 || v * 10 + d > (u64)INT64_MAX + neg) ovf = 1; v = v * 10 + d; }
            x->k = 0; x->v = ovf ? (neg ? INT64_MIN : INT64_MAX) : neg ? (i64)(0 - v) : (i64)v; }
        else { x->k = 1; x->sym = intern(s, n); }
    }
    x->srclen = rp - x->src; return x;
}
/* one top-level form: the previous form's tree is dropped */
static SX *readx(void) { sx_reset(); rd_depth = 0; return readx_go(); }
