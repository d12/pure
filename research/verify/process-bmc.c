#include <stddef.h>
#include <stdlib.h>
typedef long long i64; typedef unsigned char u8; typedef unsigned long u64;
typedef struct { int fd; char *in; size_t nin, capin; char *out; size_t nout, capout, sent; int close; } Conn;
/* libc models written out, so CBMC checks every byte they touch */
static void *my_memchr(const void *s, int c, size_t n) { const u8 *p = s; for (size_t i = 0; i < n; i++) if (p[i] == (u8)c) return (void *)(p + i); return 0; }
static int my_memcmp(const void *a, const void *b, size_t n) { const u8 *x = a, *y = b; for (size_t i = 0; i < n; i++) if (x[i] != y[i]) return x[i] - y[i]; return 0; }
static void *my_memmem(const void *h, size_t hn, const void *nd, size_t nn) { const u8 *p = h; if (nn > hn) return 0; for (size_t i = 0; i + nn <= hn; i++) if (!my_memcmp(p + i, nd, nn)) return (void *)(p + i); return 0; }
static void *my_memmove(void *d, const void *s, size_t n) { u8 *x = d; const u8 *y = s; if (x < y) for (size_t i = 0; i < n; i++) x[i] = y[i]; else for (size_t i = n; i--;) x[i] = y[i]; return d; }
static int my_tolower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int my_strncasecmp(const char *a, const char *b, size_t n) { for (size_t i = 0; i < n; i++) { int x = my_tolower((u8)a[i]), y = my_tolower((u8)b[i]); if (x != y || !x) return x - y; } return 0; }
static size_t my_strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static i64 my_strtoll(const char *s, char **e, int b) { i64 v = 0; while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++; if (*s == '-' || *s == '+') s++; while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0'); return v; }
#define memchr my_memchr
#define memcmp my_memcmp
#define memmem my_memmem
#define memmove my_memmove
#define tolower my_tolower
#define strncasecmp my_strncasecmp
#define strlen my_strlen
#define strtoll my_strtoll
static int hname_eq(const char *h, size_t hn, const char *f) { size_t fn = strlen(f); if (hn != fn) return 0; for (size_t i = 0; i < hn; i++) if (tolower((u8)h[i]) != f[i]) return 0; return 1; }
/* the response side is out of scope here: it only appends to c->out */
static void respond_raw(Conn *c, int status, const char *body) { c->nout++; }
static const char *srv_health; static size_t srv_healthn; static u64 srv_requests;
static void health(Conn *c) { c->nout++; }
/* handle_one gets exactly the slices process() hands it: check they lie inside the buffer */
static char *buf_lo, *buf_hi;
static void in_buf(const char *p, size_t n) { __CPROVER_assert(p >= buf_lo && n <= (size_t)(buf_hi - p), "slice inside the request buffer"); }
static void handle_one(Conn *c, const char *m, size_t mn, const char *tgt, size_t tn, const char *hdr, size_t hl, const char *body, size_t bn) { in_buf(m, mn); in_buf(tgt, tn); in_buf(hdr, hl); in_buf(body, bn); c->nout++; }
#include PROCESS
int main(void) {
    size_t n; __CPROVER_assume(n >= 1 && n <= N);
    char *in = malloc(n); Conn c = { 0 }; c.in = in; c.nin = n; c.capin = n; buf_lo = in; buf_hi = in + n;
    process(&c);
    return 0;
}
