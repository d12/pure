#include <stdlib.h>
typedef long long i64;
static i64 my_strtoll(const char *s) { i64 v = 0; while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++; while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0'); return v; }
int main(void) {
    /* a request head of n bytes whose last 4 are CRLFCRLF; s..nl is the value of one header line inside it */
    size_t n, a, b; __CPROVER_assume(n >= 4 && n <= N);
    char *buf = malloc(n); __CPROVER_assume(buf[n - 4] == '\r' && buf[n - 3] == '\n' && buf[n - 2] == '\r' && buf[n - 1] == '\n');
    __CPROVER_assume(a <= b && b <= n - 3); const char *s = buf + a, *nl = buf + b; /* nl: this line's '\n' or the head's end */
    i64 clen = 0; int bad = 0;
#ifdef OLD
    clen = my_strtoll(s);
#else
    const char *t = s; while (t < nl && *t >= '0' && *t <= '9' && clen <= 1 << 24) clen = 10 * clen + (*t++ - '0');
    while (t < nl && *t >= '0' && *t <= '9') { t++; clen = 1 << 25; }
    int nd = t > s; while (t < nl && (*t == ' ' || *t == '\t' || *t == '\r')) t++; if (!nd || t != nl) bad = 1;
#endif
    return (int)clen + bad;
}
