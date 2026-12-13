/* Reference models of the libc routines the harnesses reach that CBMC does not model; trusted, small. */
#include <stddef.h>
void *memmem(const void *h, size_t hn, const void *nd, size_t nn) {
    const unsigned char *a = h, *b = nd; if (nn == 0) return (void *)h;
    for (size_t i = 0; i + nn <= hn; i++) { size_t j = 0; while (j < nn && a[i + j] == b[j]) j++; if (j == nn) return (void *)(a + i); }
    return 0;
}
/* glibc's strtoll as far as memory is concerned: it skips isspace bytes, takes a sign, then reads digits,
 * and stops only at the first byte that is none of these; it never looks at a length. */
long long strtoll(const char *s, char **end, int base) {
    (void)base; long long v = 0; int neg = 0;
    while (*s == ' ' || (*s >= '\t' && *s <= '\r')) s++;
    if (*s == '+' || *s == '-') neg = *s++ == '-';
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    if (end) *end = (char *)s; return neg ? -v : v;
}
void *memchr(const void *s, int c, size_t n) { const unsigned char *p = s; for (size_t i = 0; i < n; i++) if (p[i] == (unsigned char)c) return (void *)(p + i); return 0; }
