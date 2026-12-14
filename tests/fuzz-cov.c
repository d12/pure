/* Coverage feedback and sanitizer options for tests/fuzz.c.  Compiled without -fsanitize-coverage, so the
 * callback is not itself instrumented.  Edges are AFL-style (previous PC ^ this PC) into a 64 KB map that
 * fuzz.c moves to shared memory, so a forked child's coverage is visible to the parent. */
#include <stdint.h>
static uint8_t fz_cov0[1 << 16];
uint8_t *fz_cov = fz_cov0;
static __thread uintptr_t fz_prev;
void __sanitizer_cov_trace_pc(void) {
    uintptr_t pc = (uintptr_t)__builtin_return_address(0);
    fz_cov[(pc ^ fz_prev) & 0xffff]++; fz_prev = pc >> 1;
}
/* a sanitizer report ends the child with 99, so it is told apart from die()'s 1 */
const char *__asan_default_options(void) { return "exitcode=99:detect_leaks=0:abort_on_error=0:allocator_may_return_null=1"; }
const char *__ubsan_default_options(void) { return "halt_on_error=1:exitcode=99:print_stacktrace=1"; }
