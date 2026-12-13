/* OPEN: proved for HN = 10 before the Content-Length rewrite of PR #31; on the current code neither
 * backend finishes (docs/verify.md).
 * CBMC harness: process() (src/http.c), the HTTP/1.1 request splitter, unchanged, on every input up to
 * HN bytes.  The connection buffer is modelled as serve_loop leaves it: nin bytes from the client, then
 * 1..4 bytes of slack whose contents are unconstrained (realloc'd or stale).  handle_one is replaced
 * (goto-instrument --replace-calls handle_one:check_handle) by a check that every slice process() hands
 * it lies inside the bytes received; respond_raw's body is removed (it only appends to c->out). */
#define main pure_main
#include "../../src/pure.c"
#ifndef HN
#define HN 10
#endif
size_t nondet_size(void);
static char *buf_lo; static size_t buf_n;
static void in_buf(const char *p, size_t n) { __CPROVER_assert(p >= buf_lo && p <= buf_lo + buf_n && n <= (size_t)(buf_lo + buf_n - p), "slice inside the received bytes"); }
void check_handle(Conn *c, const char *m, size_t mn, const char *tgt, size_t tn, const char *hdr, size_t hl, const char *body, size_t bn) {
    (void)c; in_buf(m, mn); in_buf(tgt, tn); in_buf(hdr, hl); in_buf(body, bn);
}
void harness(void) {
    Conn c = { 0 };
    size_t n = nondet_size(), slack = nondet_size(); __CPROVER_assume(n <= HN && slack >= 1 && slack <= 4);
    c.capin = n + slack; c.in = malloc(c.capin); c.nin = n; buf_lo = c.in; buf_n = n;
    srv_health = 0;
    process(&c);
    __CPROVER_assert(c.nin <= n, "the buffer only shrinks");
}
