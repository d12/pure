/* ------------------------------------------------------------ pure serve: HTTP/1.1 over a pure handler
 * The handler is an ordinary definition (def h ((req R)) S ...) where R and S are records the
 * program declares. The server binds by field name, so the program, not the runtime, chooses
 * what a request carries: R's bytes fields `method`, `path`, `query` and `body` get those parts
 * of the request, and any other bytes field gets the header of that name (case-insensitive, so
 * (host bytes) is Host:, (content-type bytes) is Content-Type:), empty when absent. Int fields
 * are 0. From S the server reads `status` (int), `body` (bytes) and every other bytes field as a
 * response header of that name when non-empty. Requests are values built in the arena, the
 * arena is reset before each one, and nothing outlives a request but the bytes written back, so
 * a handler test calling (handle (new request ...)) runs exactly the code a live request does. */
#include <sys/socket.h>
#include <sys/epoll.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <fcntl.h>
#include <errno.h>
#include <setjmp.h>
typedef struct { int fd; char *in; size_t nin, capin; char *out; size_t nout, capout, sent; int close; } Conn;
static Def *srv_h, *srv_req, *srv_res;
/* a handler (def h ((d db) (req R)) S ...) whose S has a db field is a transaction: the server passes
 * the committed database, and after the call commits S's db (docs/db.md).  A trap aborts it. */
static int srv_dbf = -1; static i64 srv_db;
static sigjmp_buf srv_jmp; static volatile sig_atomic_t srv_in_handler;
static void srv_trap(int sig) { if (srv_in_handler) siglongjmp(srv_jmp, sig); _exit(3); }
static void cbuf(char **p, size_t *n, size_t *cap, const void *s, size_t k) {
    if (*n + k > *cap) { while (*n + k > *cap) *cap = *cap ? *cap * 2 : 4096; *p = realloc(*p, *cap); if (!*p) die("oom"); }
    memcpy(*p + *n, s, k); *n += k;
}
static int hname_eq(const char *h, size_t hn, const char *f) { size_t fn = strlen(f); if (hn != fn) return 0; for (size_t i = 0; i < hn; i++) if (tolower((u8)h[i]) != f[i]) return 0; return 1; }
static i64 mkbytes(const char *s, size_t n) { i64 p = arena_block(n, 1); memcpy((u8 *)p + 8, s, n); return p; }
static const char *reason(i64 s) {
    switch (s) { case 200: return "OK"; case 201: return "Created"; case 204: return "No Content"; case 301: return "Moved Permanently"; case 302: return "Found";
    case 303: return "See Other"; case 304: return "Not Modified"; case 400: return "Bad Request"; case 401: return "Unauthorized"; case 403: return "Forbidden";
    case 404: return "Not Found"; case 405: return "Method Not Allowed"; case 413: return "Payload Too Large"; case 422: return "Unprocessable Content"; case 500: return "Internal Server Error"; }
    return "Status";
}
static void respond_raw(Conn *c, int status, const char *body) {
    char h[256]; int n = snprintf(h, sizeof h, "HTTP/1.1 %d %s\r\ncontent-type: text/plain\r\ncontent-length: %zu\r\n%s\r\n", status, reason(status), strlen(body), c->close ? "connection: close\r\n" : "");
    cbuf(&c->out, &c->nout, &c->capout, h, n); cbuf(&c->out, &c->nout, &c->capout, body, strlen(body));
}
/* one complete request in c->in[0..len): build the record, call the handler, append the response */
static void handle_one(Conn *c, const char *m, size_t mn, const char *tgt, size_t tn, const char *hdr, size_t hl, const char *body, size_t bn) {
    const char *q = memchr(tgt, '?', tn); size_t pn = q ? (size_t)(q - tgt) : tn;
    arena_reset();
    i64 rq = arena_block(srv_req->nf, 0);
    for (int i = 0; i < srv_req->nf; i++) {
        const char *f = sym_name[srv_req->fname[i]]; i64 v = 0;
        if (srv_req->fty[i] == T_BYTES) {
            if (!strcmp(f, "method")) v = mkbytes(m, mn);
            else if (!strcmp(f, "path")) v = mkbytes(tgt, pn);
            else if (!strcmp(f, "query")) v = q ? mkbytes(q + 1, tn - pn - 1) : mkbytes("", 0);
            else if (!strcmp(f, "body")) v = mkbytes(body, bn);
            else { v = 0; for (const char *l = hdr, *e = hdr + hl; l < e && !v;) {
                    const char *nl = memchr(l, '\n', e - l); if (!nl) nl = e; const char *co = memchr(l, ':', nl - l);
                    if (co && hname_eq(l, co - l, f)) { const char *s = co + 1, *t = nl; while (s < t && (*s == ' ' || *s == '\t')) s++; while (t > s && (t[-1] == '\r' || t[-1] == ' ')) t--; v = mkbytes(s, t - s); }
                    l = nl + 1; }
                if (!v) v = mkbytes("", 0); }
        }
        ((i64 *)rq)[1 + i] = v;
    }
    i64 rs; int sig;
    if ((sig = sigsetjmp(srv_jmp, 1))) { srv_in_handler = 0; respond_raw(c, 500, "resource trap\n"); return; }
    srv_in_handler = 1; rs = srv_dbf < 0 ? ((i64(*)(i64))srv_h->code[0])(rq) : ((i64(*)(i64, i64))srv_h->code[0])(srv_db, rq); srv_in_handler = 0;
    if (srv_dbf >= 0) { i64 nd = ((i64 *)rs)[1 + srv_dbf]; if (nd != srv_db) { i64 k = db_keep(nd); db_release(srv_db); srv_db = k; } }
    i64 status = 200; const u8 *rb = (const u8 *)""; i64 rbn = 0; char h[4096]; int n = 0;
    for (int i = 0; i < srv_res->nf; i++) {
        const char *f = sym_name[srv_res->fname[i]]; i64 v = ((i64 *)rs)[1 + i];
        if (!strcmp(f, "status") && srv_res->fty[i] == T_INT) status = v;
        else if (srv_res->fty[i] == T_BYTES && !strcmp(f, "body")) { rbn = *(i64 *)v; rb = (u8 *)v + 8; }
        else if (srv_res->fty[i] == T_BYTES && *(i64 *)v && n < 3000) {
            i64 vn = *(i64 *)v; if (vn > 1000) vn = 1000; n += snprintf(h + n, sizeof h - n, "%s: ", f);
            for (i64 k = 0; k < vn; k++) { u8 ch = ((u8 *)v)[8 + k]; h[n++] = ch == '\r' || ch == '\n' ? ' ' : ch; } /* no header injection */
            h[n++] = '\r'; h[n++] = '\n'; }
    }
    if (status < 100 || status > 999) status = 500;
    char s[160]; int sn = snprintf(s, sizeof s, "HTTP/1.1 %d %s\r\ncontent-length: %lld\r\n%s", (int)status, reason(status), (long long)rbn, c->close ? "connection: close\r\n" : "");
    cbuf(&c->out, &c->nout, &c->capout, s, sn); cbuf(&c->out, &c->nout, &c->capout, h, n); cbuf(&c->out, &c->nout, &c->capout, "\r\n", 2);
    cbuf(&c->out, &c->nout, &c->capout, rb, rbn);
}
static u64 srv_requests;
/* parse every complete request in the input buffer (pipelining); returns -1 when the connection must close */
static int process(Conn *c) {
    size_t off = 0;
    while (!c->close) {
        char *p = c->in + off; size_t n = c->nin - off;
        char *end = memmem(p, n, "\r\n\r\n", 4);
        if (!end) { if (n > 65536) { c->close = 1; respond_raw(c, 413, "headers too large\n"); } break; }
        char *l1 = memchr(p, '\n', end - p + 2); size_t ln = l1 - p; if (ln && p[ln - 1] == '\r') ln--;
        char *sp1 = memchr(p, ' ', ln), *sp2 = sp1 ? memchr(sp1 + 1, ' ', p + ln - sp1 - 1) : 0;
        if (!sp1 || !sp2) { c->close = 1; respond_raw(c, 400, "bad request line\n"); break; }
        const char *ver = sp2 + 1; size_t vn = p + ln - ver;
        const char *hdr = l1 + 1; size_t hl = end + 2 > hdr ? (size_t)(end + 2 - hdr) : 0;
        i64 clen = 0; int conn_close = vn == 8 && !memcmp(ver, "HTTP/1.0", 8), conn_ka = 0;
        for (const char *l = hdr, *e = hdr + hl; l < e;) {
            const char *nl = memchr(l, '\n', e - l); if (!nl) nl = e; const char *co = memchr(l, ':', nl - l);
            if (co) { const char *s = co + 1; while (s < nl && *s == ' ') s++;
                if (hname_eq(l, co - l, "content-length")) clen = strtoll(s, 0, 10);
                else if (hname_eq(l, co - l, "connection")) { if (!strncasecmp(s, "close", 5)) conn_close = 1; else if (!strncasecmp(s, "keep-alive", 10)) conn_ka = 1; } }
            l = nl + 1; }
        if (conn_ka) conn_close = 0;
        if (clen < 0 || clen > (1 << 24)) { c->close = 1; respond_raw(c, 413, "body too large\n"); break; }
        size_t total = (end + 4 - p) + clen; if (n < total) break;
        c->close = conn_close;
        handle_one(c, p, sp1 - p, sp1 + 1, sp2 - sp1 - 1, hdr, hl, end + 4, clen);
        srv_requests++; off += total;
    }
    memmove(c->in, c->in + off, c->nin - off); c->nin -= off;
    return 0;
}
static int flush_out(Conn *c) {
    while (c->sent < c->nout) { ssize_t w = send(c->fd, c->out + c->sent, c->nout - c->sent, MSG_NOSIGNAL);
        if (w < 0) { if (errno == EAGAIN) return 1; return -1; } c->sent += w; }
    c->nout = c->sent = 0; return 0;
}
static void conn_free(int ep, Conn *c) { epoll_ctl(ep, EPOLL_CTL_DEL, c->fd, 0); close(c->fd); free(c->in); free(c->out); free(c); }
static void serve_loop(int ls) {
    int ep = epoll_create1(0); struct epoll_event ev = { .events = EPOLLIN, .data.ptr = 0 }; epoll_ctl(ep, EPOLL_CTL_ADD, ls, &ev);
    struct epoll_event evs[256];
    for (;;) {
        int k = epoll_wait(ep, evs, 256, -1); if (k < 0) { if (errno == EINTR) continue; die("epoll_wait"); }
        for (int i = 0; i < k; i++) {
            Conn *c = evs[i].data.ptr;
            if (!c) { for (;;) { int fd = accept4(ls, 0, 0, SOCK_NONBLOCK); if (fd < 0) break; int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                    c = xcalloc(1, sizeof *c); c->fd = fd; struct epoll_event e = { .events = EPOLLIN, .data.ptr = c }; epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e); } continue; }
            if (evs[i].events & EPOLLOUT) { int r = flush_out(c); if (r < 0 || (r == 0 && c->close)) { conn_free(ep, c); continue; }
                if (r == 0) { struct epoll_event e = { .events = EPOLLIN, .data.ptr = c }; epoll_ctl(ep, EPOLL_CTL_MOD, c->fd, &e); } continue; }
            int dead = 0;
            for (;;) { if (c->capin - c->nin < 4096) { c->capin = c->capin ? c->capin * 2 : 8192; c->in = realloc(c->in, c->capin); }
                ssize_t r = recv(c->fd, c->in + c->nin, c->capin - c->nin, 0);
                if (r > 0) { c->nin += r; continue; } if (r == 0 || errno != EAGAIN) dead = 1; break; }
            process(c);
            int r = flush_out(c);
            if (r < 0 || (r == 0 && (c->close || dead))) { conn_free(ep, c); continue; }
            if (r == 1) { struct epoll_event e = { .events = EPOLLOUT, .data.ptr = c }; epoll_ctl(ep, EPOLL_CTL_MOD, c->fd, &e); }
            else if (dead) conn_free(ep, c);
        }
    }
}
static int serve(const char *hname, int port, int workers) {
    srv_h = defs[intern(hname, strlen(hname))];
    int dbh = srv_h && srv_h->np == 2 && srv_h->pty[0] == T_DB;
    if (!srv_h || srv_h->kind != D_FN || srv_h->np != 1 + dbh || tkind[srv_h->pty[dbh]] != 3 || tkind[srv_h->rty] != 3) die("serve: %s must be (def %s ((req R)) S ...) or (def %s ((d db) (req R)) S ...) with records R and S", hname, hname, hname);
    srv_req = defs[telem[srv_h->pty[dbh]]]; srv_res = defs[telem[srv_h->rty]];
    if (dbh) { for (int i = 0; i < srv_res->nf; i++) if (srv_res->fty[i] == T_DB) srv_dbf = i;
        if (srv_dbf < 0) die("serve: %s takes a db, so its result needs a db field", hname);
        if (workers > 1) die("serve: a database handler runs in one worker (one committed database per process)"); }
    double tc; compile_all(0, &tc); pack_flush();
    struct sigaction sa = { 0 }; sa.sa_handler = srv_trap; sa.sa_flags = SA_NODEFER; sigaction(SIGILL, &sa, 0); sigaction(SIGTRAP, &sa, 0); sigaction(SIGSEGV, &sa, 0);
    signal(SIGPIPE, SIG_IGN);
    for (int w = 1; w < workers; w++) if (fork() == 0) break; /* each worker owns its arena copy and its own listening socket */
    int ls = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0), one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one); setsockopt(ls, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(ls, (struct sockaddr *)&a, sizeof a) || listen(ls, 1024)) die("serve: cannot listen on port %d", port);
    fprintf(stderr, "pure serve: %s on :%d (pid %d), %d defs compiled in %.3f ms\n", hname, port, getpid(), nall, tc * 1e3);
    serve_loop(ls); return 0;
}
