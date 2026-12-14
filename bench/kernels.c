/* Speed kernels, the same algorithms as kernels.pure. Build with -DNOINLINE to keep every call
 * a real call (Pure never inlines), or -DKERNELS_ONLY to measure .text of the kernels alone. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
typedef int64_t i64;
#ifdef NOINLINE
#define F __attribute__((noinline))
#else
#define F
#endif
F i64 nested(i64 n) { i64 a = 0; for (i64 i = 0; i < n; i++) { i64 b = 0; for (i64 j = 0; j < n; j++) b += (i * j) ^ (i + j); a += b; } return a; }
F i64 is_prime(i64 n) { if (n <= 1) return 0; for (i64 d = 2; d * d <= n; d++) if (n % d == 0) return 0; return 1; }
F i64 primes(i64 n) { i64 c = 0; for (i64 i = 0; i < n; i++) c += is_prime(i); return c; }
F i64 c8(i64 x) { return (x * 3) ^ 5; }
F i64 c7(i64 x) { return c8(x) + 1; }
F i64 c6(i64 x) { return c7(x) + 1; }
F i64 c5(i64 x) { return c6(x) + 1; }
F i64 c4(i64 x) { return c5(x) + 1; }
F i64 c3(i64 x) { return c4(x) + 1; }
F i64 c2(i64 x) { return c3(x) + 1; }
F i64 c1(i64 x) { return c2(x) + 1; }
F i64 chain(i64 n) { i64 s = 0; for (i64 i = 0; i < n; i++) s += c1(i); return s; }
F i64 collatz_len(i64 x) { i64 s = 0; while (x > 1 && s < 1000) { x = (x & 1) ? 3 * x + 1 : x >> 1; s++; } return s; }
F i64 collatz(i64 n) { i64 s = 0; for (i64 k = 1; k < n; k++) s += collatz_len(k); return s; }
F i64 strings(i64 n) {
    unsigned char *s = malloc(n), *u = malloc(n); i64 c = 0;
    for (i64 i = 0; i < n; i++) s[i] = 97 + i % 26;
    for (i64 i = 0; i < n; i++) u[i] = s[i] >= 97 && s[i] <= 122 ? s[i] - 32 : s[i];
    for (i64 i = 0; i < n; i++) c += u[i] == 65;
    free(s); free(u); return c;
}
#ifndef KERNELS_ONLY
int main(int argc, char **argv) {
    const char *k = argv[1]; i64 n = strtoll(argv[2], 0, 10);
    i64 (*f)(i64) = !strcmp(k, "nested") ? nested : !strcmp(k, "primes") ? primes : !strcmp(k, "chain") ? chain : !strcmp(k, "strings") ? strings : collatz;
    struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a); i64 r = f(n); clock_gettime(CLOCK_MONOTONIC, &b);
    printf("%lld\t%.3f\n", (long long)r, (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) * 1e-6);
}
#endif
