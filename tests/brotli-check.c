/* Runs src/brotli.c outside the runtime for tests/brotli-check.py: brotli-check IN QUALITY OUT [REPS] writes the
 * stream of IN to OUT and prints "n -> m  ms" (the mean of REPS runs) on stderr.  `make brotli-check` */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64; typedef int64_t i64;
static u64 *arena_ctl;
#include "../src/deflate.c"
#include "../src/brotli.c"
int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: brotli-check IN QUALITY OUT [REPS]\n"); return 2; }
    FILE *f = fopen(argv[1], "rb"); if (!f) return 2; fseek(f, 0, SEEK_END); long n = ftell(f); rewind(f);
    u8 *s = malloc(n + 1), *o = malloc(n + n / 8 + 65536); if (fread(s, 1, n, f) != (size_t)n) return 2; fclose(f);
    int q = atoi(argv[2]), reps = argc > 4 ? atoi(argv[4]) : 1; size_t m = 0; struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a); for (int r = 0; r < reps; r++) m = br_compress(s, n, q, o); clock_gettime(CLOCK_MONOTONIC, &b);
    fprintf(stderr, "%ld -> %zu  %.3f ms\n", n, m, ((b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6) / reps);
    FILE *g = fopen(argv[3], "wb"); fwrite(o, 1, m, g); fclose(g); free(s); free(o); return 0;
}
