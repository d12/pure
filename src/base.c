typedef int64_t i64; typedef uint64_t u64; typedef uint32_t u32; typedef uint16_t u16; typedef uint8_t u8;

static void die(const char *f, ...) { va_list a; va_start(a, f); vfprintf(stderr, f, a); va_end(a); fputc('\n', stderr); exit(1); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void *xmalloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) die("oom"); return p; }
static void *xcalloc(size_t n, size_t s) { void *p = calloc(n ? n : 1, s); if (!p) die("oom"); return p; }

/* ------------------------------------------------------------ buffers */
typedef struct { char *p; size_t n, cap; } Buf;
static void bput(Buf *b, const void *s, size_t n) {
    if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2; b->p = realloc(b->p, b->cap); }
    memcpy(b->p + b->n, s, n); b->n += n; b->p[b->n] = 0;
}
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
    if (!sym_ht) { sym_htcap = 1 << 21; sym_ht = xcalloc(sym_htcap, sizeof(int)); }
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
typedef struct SX { u8 k; int n; i64 v; int sym; struct SX **kid; const char *src; int srclen; u8 *str; } SX; /* k: 0 int, 1 sym, 2 list, 3 string (bytes in str, length in v) */
static const char *rp, *rend;
static void skipws(void) { for (;;) { while (rp < rend && (*rp == ' ' || *rp == '\n' || *rp == '\t' || *rp == '\r')) rp++; if (rp < rend && *rp == ';') { while (rp < rend && *rp != '\n') rp++; continue; } return; } }
static SX *readx(void) {
    skipws(); if (rp >= rend) die("unexpected end of input");
    SX *x = xcalloc(1, sizeof *x); x->src = rp;
    if (*rp == '(') {
        rp++; int cap = 4; x->k = 2; x->kid = xmalloc(cap * sizeof(SX *));
        for (;;) { skipws(); if (rp >= rend) die("unclosed ("); if (*rp == ')') { rp++; break; }
            if (x->n == cap) { cap *= 2; x->kid = realloc(x->kid, cap * sizeof(SX *)); } x->kid[x->n++] = readx(); }
    } else if (*rp == ')') die("unexpected )");
    else if (*rp == '"') { /* "..." with escapes \\ \" \n \t \r \0 \xHH; any byte is representable */
        rp++; Buf b = { 0 };
        for (;;) { if (rp >= rend) die("unclosed string"); u8 c = *rp++; if (c == '"') break;
            if (c == '\\') { if (rp >= rend) die("bad escape"); c = *rp++;
                if (c == 'n') c = '\n'; else if (c == 't') c = '\t'; else if (c == 'r') c = '\r'; else if (c == '0') c = 0;
                else if (c == 'x') { if (rend - rp < 2 || !isxdigit((u8)rp[0]) || !isxdigit((u8)rp[1])) die("bad \\x escape"); char h[3] = { rp[0], rp[1], 0 }; c = (u8)strtol(h, 0, 16); rp += 2; }
                else if (c != '\\' && c != '"') die("bad escape"); }
            bput(&b, &c, 1); }
        x->k = 3; x->v = b.n; x->str = (u8 *)b.p; }
    else {
        const char *s = rp; while (rp < rend && !strchr(" \n\t\r();", *rp)) rp++;
        int n = rp - s; char *end;
        char tmp[64]; if (n < 64) { memcpy(tmp, s, n); tmp[n] = 0; }
        long long v = n < 64 ? strtoll(tmp, &end, 10) : 0;
        if (n < 64 && n && *end == 0 && (isdigit((u8)tmp[0]) || (tmp[0] == '-' && n > 1))) { x->k = 0; x->v = v; }
        else { x->k = 1; x->sym = intern(s, n); }
    }
    x->srclen = rp - x->src; return x;
}

