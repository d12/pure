#include <stdlib.h>
typedef long long i64;
int main(void) {
    size_t n, a, b; __CPROVER_assume(n >= 4 && n <= (1UL << 30));
    char *buf = malloc(n); __CPROVER_assume(buf != 0);
    __CPROVER_assume(a <= b && b <= n - 3);
    i64 clen = 0; int bad = 0; size_t i = a;
    while (i < b && buf[i] >= '0' && buf[i] <= '9' && clen <= 1 << 24)
        __CPROVER_loop_invariant(a <= i && i <= b && clen >= 0 && clen <= 10 * (1 << 24) + 9)
        __CPROVER_decreases(b - i)
        { clen = 10 * clen + (buf[i] - '0'); i++; }
    while (i < b && buf[i] >= '0' && buf[i] <= '9')
        __CPROVER_loop_invariant(a <= i && i <= b && clen >= 0 && clen <= 10 * (1 << 24) + 9)
        __CPROVER_decreases(b - i)
        { i++; clen = 1 << 25; }
    int nd = i > a;
    while (i < b && (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\r'))
        __CPROVER_loop_invariant(a <= i && i <= b)
        __CPROVER_decreases(b - i)
        i++;
    if (!nd || i != b) bad = 1;
    __CPROVER_assert(bad || (clen >= 0 && clen <= 10 * (1 << 24) + 9), "length in range"); return bad;
}
