/* ------------------------------------------------------------ pure serve: HTTP/1.1 over a pure handler
 * The handler is an ordinary definition (def h ((req R)) S ...) where R and S are records the
 * program declares. The server binds by field name, so the program, not the runtime, chooses
 * what a request carries: R's bytes fields `method`, `path`, `query` and `body` get those parts
 * of the request, and any other bytes field gets the header of that name (case-insensitive, so
 * (host bytes) is Host:, (content-type bytes) is Content-Type:), empty when absent. Int fields
 * are 0, except (now int): wall-clock milliseconds since the epoch, and (entropy bytes) is 32 bytes from
 * getentropy, never a header.  Both are inputs, so the handler stays a pure function of its request and a
 * write that reruns after a race sees the same values.  From S the server reads `status` (int), `body` (bytes) and every other bytes field as a
 * response header of that name when non-empty. Requests are values built in the arena, the
 * arena is reset before each one, and nothing outlives a request but the bytes written back, so
 * a handler test calling (handle (new request ...)) runs exactly the code a live request does. */
#include <sys/socket.h>
#include <sys/random.h> /* getentropy, on Linux and macOS */
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <fcntl.h>
#include <errno.h>
#include <setjmp.h>
#include <arpa/inet.h>
typedef struct { int fd; char *in; size_t nin, capin; char *out; size_t nout, capout, sent; int close; } Conn;
static Def *srv_h, *srv_req, *srv_res;
/* a handler (def h ((d db) (req R)) S ...) whose S has a db field is a transaction: the server passes
 * the committed database, and after the call commits S's db (docs/db.md).  A trap aborts it. */
static int srv_dbf = -1; static u64 srv_need; static int srv_locked; /* src/dbstore.c: the shared database, a commit's sync target */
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

/* ---- flows: handlers that reach other services only through contracts (docs/effects.md)
 * A flow handler is (def step ((ev E)) N ...) over two sums the program declares. E has a variant
 * (start (req R)); N has (reply (res S)). Every other variant of N is named after a contract C and
 * holds (st T) (call Q), where Q is C's request record; E then has a variant C holding (st T) (o O),
 * where O is C's outcome sum. The runtime calls step on (start req); on a reply it answers; on C it
 * performs the HTTP call, fills C's raw record by field name, runs C's mold on it and calls step
 * again with (C st outcome). Code only ever sees outcomes, so tests pass outcomes as values and
 * proofs quantify over every variant; the runtime is the one place where bytes from outside become
 * a contract's outcome. A mold that answers `nonconforming` is logged as a ready-made Pure fixture. */
#include <netdb.h>
typedef struct { int nxv, evv, ncv; Def *c, *req, *raw, *out; struct sockaddr_in addr; } FlowK;
static FlowK fl_k[64]; static int fl_nk, fl_on, fl_start_v, fl_reply_v, fl_max = 16; static Def *fl_ev, *fl_nx;
static char *fl_end[64]; static int fl_nend; static FILE *fl_vlog; static u64 fl_calls, fl_viol;
static i64 sum_block(int tag, int nf) { i64 p = arena_block(1 + nf, 0); ((i64 *)p)[1] = tag; return p; }
static int variant_named(Def *s, const char *n) { for (int v = 0; v < s->nv; v++) if (!strcmp(sym_name[s->vname[v]], n)) return v; return -1; }
static int hdr_get(const char *hdr, size_t hl, const char *f, const char **vs, size_t *vn) {
    for (const char *l = hdr, *e = hdr + hl; l < e;) {
        const char *nl = memchr(l, '\n', e - l); if (!nl) nl = e; const char *co = memchr(l, ':', nl - l);
        if (co && hname_eq(l, co - l, f)) { const char *s = co + 1, *t = nl; while (s < t && (*s == ' ' || *s == '\t')) s++; while (t > s && (t[-1] == '\r' || t[-1] == ' ')) t--; *vs = s; *vn = t - s; return 1; }
        l = nl + 1; }
    return 0;
}
static void put_clean(char **p, size_t *n, size_t *cap, const u8 *s, i64 k) { for (i64 i = 0; i < k; i++) { char ch = s[i] == '\r' || s[i] == '\n' ? ' ' : s[i]; cbuf(p, n, cap, &ch, 1); } }
/* transport: 0 a response arrived, 1 could not connect (nothing sent), 2 timed out after sending (the call may have
 * taken effect), 3 broken (reset, truncated or not HTTP; may also have taken effect) */
static i64 fl_perform(FlowK *k, i64 call) {
    Def *Q = k->req; const u8 *mth = (const u8 *)"GET", *pth = (const u8 *)"/", *qry = 0, *bdy = (const u8 *)""; i64 nm = 3, np = 1, nq = 0, nb = 0, tmo = 5000;
    char *o = 0; size_t no = 0, co = 0;
    for (int i = 0; i < Q->nf; i++) { const char *f = sym_name[Q->fname[i]]; i64 v = ((i64 *)call)[1 + i];
        if (Q->fty[i] == T_INT) { if (!strcmp(f, "timeout-ms") && v > 0) tmo = v; continue; }
        if (Q->fty[i] != T_BYTES) continue; const u8 *s = (const u8 *)v + 8; i64 n = *(i64 *)v;
        if (!strcmp(f, "method")) { if (n) { mth = s; nm = n; } } else if (!strcmp(f, "path")) { if (n) { pth = s; np = n; } }
        else if (!strcmp(f, "query")) { qry = s; nq = n; } else if (!strcmp(f, "body")) { bdy = s; nb = n; } }
    put_clean(&o, &no, &co, mth, nm); cbuf(&o, &no, &co, " ", 1); put_clean(&o, &no, &co, pth, np);
    if (nq) { cbuf(&o, &no, &co, "?", 1); put_clean(&o, &no, &co, qry, nq); }
    char h[256]; int hn = snprintf(h, sizeof h, " HTTP/1.1\r\nhost: %s:%d\r\ncontent-length: %lld\r\nconnection: close\r\n", inet_ntoa(k->addr.sin_addr), ntohs(k->addr.sin_port), (long long)nb);
    cbuf(&o, &no, &co, h, hn);
    for (int i = 0; i < Q->nf; i++) { const char *f = sym_name[Q->fname[i]]; i64 v = ((i64 *)call)[1 + i];
        if (Q->fty[i] != T_BYTES || !*(i64 *)v || !strcmp(f, "method") || !strcmp(f, "path") || !strcmp(f, "query") || !strcmp(f, "body")) continue;
        cbuf(&o, &no, &co, f, strlen(f)); cbuf(&o, &no, &co, ": ", 2); put_clean(&o, &no, &co, (const u8 *)v + 8, *(i64 *)v); cbuf(&o, &no, &co, "\r\n", 2); }
    cbuf(&o, &no, &co, "\r\n", 2); cbuf(&o, &no, &co, bdy, nb);
    int tr = 0; char *in = 0; size_t nin = 0, cin = 0;
    int fd = socket(AF_INET, SOCK_STREAM, 0); os_nosigpipe(fd); struct timeval tv = { tmo / 1000, (tmo % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv); setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (connect(fd, (struct sockaddr *)&k->addr, sizeof k->addr)) tr = 1; /* nothing was sent, so even a non-idempotent call may be retried */
    for (size_t sent = 0; !tr && sent < no;) { ssize_t w = send(fd, o + sent, no - sent, MSG_NOSIGNAL); if (w <= 0) tr = errno == EAGAIN ? 2 : 3; else sent += w; }
    while (!tr) { char b[65536]; ssize_t r = recv(fd, b, sizeof b, 0); if (r == 0) break; if (r < 0) { tr = errno == EAGAIN ? 2 : 3; break; } cbuf(&in, &nin, &cin, b, r); if (nin > (1 << 24)) { tr = 3; break; } }
    close(fd); free(o); fl_calls++;
    i64 status = 0; const char *hdr = "", *rb = ""; size_t hl = 0, rbn = 0;
    if (!tr) { char *end = nin ? memmem(in, nin, "\r\n\r\n", 4) : 0;
        if (!end || nin < 12 || memcmp(in, "HTTP/1.", 7) || in[8] != ' ') tr = 3;
        else { status = strtoll(in + 9, 0, 10); char *l1 = memchr(in, '\n', end - in + 2); hdr = l1 + 1; hl = end + 2 > hdr ? (size_t)(end + 2 - hdr) : 0;
            rb = end + 4; rbn = in + nin - rb; const char *cl; size_t cln;
            if (hdr_get(hdr, hl, "content-length", &cl, &cln)) { i64 want = strtoll(cl, 0, 10); if (want < 0 || (size_t)want > rbn) tr = 3; else rbn = want; }
            if (status < 100 || status > 999) tr = 3; }
        if (tr) { status = 0; hl = 0; rbn = 0; } }
    Def *W = k->raw; i64 raw = arena_block(W->nf, 0);
    for (int i = 0; i < W->nf; i++) { const char *f = sym_name[W->fname[i]]; i64 v = 0;
        if (W->fty[i] == T_INT) v = !strcmp(f, "transport") ? tr : !strcmp(f, "status") ? status : 0;
        else if (W->fty[i] == T_BYTES) { const char *s = ""; size_t n = 0; if (!strcmp(f, "body")) { s = rb; n = rbn; } else hdr_get(hdr, hl, f, &s, &n); v = mkbytes(s, n); }
        ((i64 *)raw)[1 + i] = v; }
    free(in); return raw;
}
static void src_val(FILE *f, i64 v, int ty) { /* a value as Pure source, so a logged response is a fixture an agent can paste into a test */
    if (ty != T_BYTES) { fprintf(f, "%lld", (long long)v); return; }
    fputc('"', f); for (i64 i = 0, n = *(i64 *)v; i < n; i++) { u8 c = ((u8 *)v)[8 + i]; if (c == '"' || c == '\\') fprintf(f, "\\%c", c); else if (c >= 32 && c < 127) fputc(c, f); else fprintf(f, "\\x%02x", c); } fputc('"', f);
}
/* run a flow to its reply; 0 if it needs more than fl_max steps (a resource limit, like the arena) */
static i64 fl_run(i64 rq) {
    i64 ev = sum_block(fl_start_v, 1); ((i64 *)ev)[2] = rq;
    for (int n = 0; n < fl_max; n++) {
        i64 nx = ((i64(*)(i64))srv_h->code[0])(ev), tag = ((i64 *)nx)[1];
        if (tag == fl_reply_v) return ((i64 *)nx)[2];
        FlowK *k = 0; for (int j = 0; j < fl_nk; j++) if (fl_k[j].nxv == tag) k = &fl_k[j];
        i64 raw = fl_perform(k, ((i64 *)nx)[3]);
        i64 out = ((i64(*)(i64))defs[k->c->callees[2]]->code[0])(raw);
        if (((i64 *)out)[1] == k->ncv) { Def *W = k->raw; fl_viol++;
            fprintf(fl_vlog, "; contract %s: the mold answered nonconforming (pure serve, unix time %lld)\n(new %s", sym_name[k->c->sym], (long long)time(0), sym_name[W->sym]);
            for (int i = 0; i < W->nf; i++) { fputc(' ', fl_vlog); src_val(fl_vlog, ((i64 *)raw)[1 + i], W->fty[i]); } fputs(")\n", fl_vlog); fflush(fl_vlog); }
        ev = sum_block(k->evv, 2); ((i64 *)ev)[2] = ((i64 *)nx)[2]; ((i64 *)ev)[3] = out;
    }
    return 0;
}
static void fl_setup(const char *hname) {
    Def *E = defs[telem[srv_h->pty[0]]], *N = defs[telem[srv_h->rty]]; fl_ev = E; fl_nx = N; fl_on = 1;
    fl_start_v = variant_named(E, "start"); fl_reply_v = variant_named(N, "reply");
    if (fl_start_v < 0 || E->vnf[fl_start_v] != 1 || tkind[E->vfty[fl_start_v][0]] != 3) die("serve: flow %s: its event sum needs (start (req R)) with a record R", hname);
    if (fl_reply_v < 0 || N->vnf[fl_reply_v] != 1 || tkind[N->vfty[fl_reply_v][0]] != 3) die("serve: flow %s: its result sum needs (reply (res S)) with a record S", hname);
    srv_req = defs[telem[E->vfty[fl_start_v][0]]]; srv_res = defs[telem[N->vfty[fl_reply_v][0]]];
    for (int v = 0; v < N->nv; v++) { if (v == fl_reply_v) continue; const char *cn = sym_name[N->vname[v]]; Def *c = defs[N->vname[v]];
        if (!c || c->kind != D_CONTRACT) die("serve: flow %s: result variant %s names no contract", hname, cn);
        FlowK *k = &fl_k[fl_nk++]; k->c = c; k->nxv = v; k->req = defs[c->callees[0]]; k->out = defs[c->callees[1]]; k->raw = defs[telem[defs[c->callees[2]]->pty[0]]];
        k->ncv = variant_named(k->out, "nonconforming"); k->evv = variant_named(E, cn);
        if (N->vnf[v] != 2 || N->vfty[v][1] != rec_of(k->req->sym)) die("serve: flow %s: result variant %s must be (%s (st T) (call %s))", hname, cn, cn, sym_name[k->req->sym]);
        if (k->evv < 0 || E->vnf[k->evv] != 2 || E->vfty[k->evv][0] != N->vfty[v][0] || E->vfty[k->evv][1] != rec_of(k->out->sym))
            die("serve: flow %s: the event sum needs (%s (st T) (o %s)) with the same T as the result variant", hname, cn, sym_name[k->out->sym]);
        int found = 0; size_t cl = strlen(cn); const char *dot = strchr(cn, '.'); size_t pl = dot ? (size_t)(dot - cn) : cl;
        for (int j = fl_nend - 1; j >= 0 && !found; j--) { char *eq = strchr(fl_end[j], '='); if (!eq) die("--endpoint NAME=HOST:PORT"); size_t n = eq - fl_end[j];
            if ((n == cl && !memcmp(fl_end[j], cn, n)) || (n == pl && !memcmp(fl_end[j], cn, n))) {
                char host[256]; const char *colon = strrchr(eq + 1, ':'); if (!colon || colon - eq - 1 >= 256) die("--endpoint NAME=HOST:PORT");
                memcpy(host, eq + 1, colon - eq - 1); host[colon - eq - 1] = 0; struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *ai;
                if (getaddrinfo(host, colon + 1, &hints, &ai)) die("serve: cannot resolve %s", eq + 1); memcpy(&k->addr, ai->ai_addr, sizeof k->addr); freeaddrinfo(ai); found = 1; } }
        if (!found) die("serve: contract %s has no endpoint: pass --endpoint %.*s=HOST:PORT", cn, (int)pl, cn); }
    if (!fl_vlog) fl_vlog = stderr;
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
            else if (!strcmp(f, "entropy")) { u8 r[32]; if (getentropy(r, 32)) die("serve: getentropy"); v = mkbytes((const char *)r, 32); }
            else { v = 0; for (const char *l = hdr, *e = hdr + hl; l < e && !v;) {
                    const char *nl = memchr(l, '\n', e - l); if (!nl) nl = e; const char *co = memchr(l, ':', nl - l);
                    if (co && hname_eq(l, co - l, f)) { const char *s = co + 1, *t = nl; while (s < t && (*s == ' ' || *s == '\t')) s++; while (t > s && (t[-1] == '\r' || t[-1] == ' ')) t--; v = mkbytes(s, t - s); }
                    l = nl + 1; }
                if (!v) v = mkbytes("", 0); }
        }
        else if (srv_req->fty[i] == T_INT && !strcmp(f, "now")) { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); v = (i64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000; }
        ((i64 *)rq)[1 + i] = v;
    }
    i64 rs; int sig;
    if ((sig = sigsetjmp(srv_jmp, 1))) { srv_in_handler = 0; if (srv_dbf >= 0) { if (srv_locked) dbs_unlock(); srv_locked = 0; dbs_unpin(); } respond_raw(c, 500, "resource trap\n"); return; }
    if (fl_on) { srv_in_handler = 1; rs = fl_run(rq); srv_in_handler = 0; if (!rs) { respond_raw(c, 500, "flow exceeded its step limit\n"); return; } }
    else if (srv_dbf < 0) { srv_in_handler = 1; rs = ((i64(*)(i64))srv_h->code[0])(rq); srv_in_handler = 0; }
    else { /* run on a pinned snapshot with no lock; a write commits if nothing committed since, else reruns serially */
        typedef i64 (*hfn)(i64, i64); DbSnap v = dbs_snap();
        srv_in_handler = 1; rs = ((hfn)srv_h->code[0])(v.root, rq); srv_in_handler = 0; i64 nd = ((i64 *)rs)[1 + srv_dbf];
        if (nd != v.root) { dbs_lock(); srv_locked = 1;
            if (dbs_cur().tok != v.tok) { dbs->reruns++; v = dbs_cur(); srv_in_handler = 1; rs = ((hfn)srv_h->code[0])(v.root, rq); srv_in_handler = 0; nd = ((i64 *)rs)[1 + srv_dbf]; }
            u64 c = dbs_commit(v.root, nd); if (c) v.seq = c; srv_locked = 0; dbs_unlock(); }
        dbs_unpin(); if (v.seq > srv_need) srv_need = v.seq; }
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
/* --health PATH: a GET of exactly PATH is answered by the server, never by the program (opt-in, so a
 * program's routes are its own unless the operator reserves one).  200 means this worker's event loop runs
 * and, with a database, that it can pin the current version: the commit and how many are durable. */
static const char *srv_health; static size_t srv_healthn;
static void health(Conn *c) {
    char b[256]; int n = snprintf(b, sizeof b, "ok pid %d requests %llu", getpid(), (unsigned long long)srv_requests);
    if (srv_dbf >= 0) { DbSnap v = dbs_snap(); i64 r = v.root; n += snprintf(b + n, sizeof b - n, " commit %llu durable %llu keys %lld", (unsigned long long)v.seq, (unsigned long long)__atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE), (long long)db_count(r)); dbs_unpin(); }
    snprintf(b + n, sizeof b - n, "\n"); respond_raw(c, 200, b);
}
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
        i64 clen = 0; int bad_len = 0, conn_close = vn == 8 && !memcmp(ver, "HTTP/1.0", 8), conn_ka = 0;
        for (const char *l = hdr, *e = hdr + hl; l < e;) {
            const char *nl = memchr(l, '\n', e - l); if (!nl) nl = e; const char *co = memchr(l, ':', nl - l);
            if (co) { const char *s = co + 1; while (s < nl && *s == ' ') s++;
                /* digits only, within this line: strtoll skipped "\r\n" and read the next line or past the buffer (found by make fuzz) */
                if (hname_eq(l, co - l, "content-length")) { const char *t = s; clen = 0; while (t < nl && *t >= '0' && *t <= '9' && clen <= 1 << 24) clen = 10 * clen + (*t++ - '0');
                    while (t < nl && *t >= '0' && *t <= '9') { t++; clen = 1 << 25; } /* too large: 413 below */
                    int nd = t > s; while (t < nl && (*t == ' ' || *t == '\t' || *t == '\r')) t++; if (!nd || t != nl) bad_len = 1; }
                else if (hname_eq(l, co - l, "connection")) { if (nl - s >= 5 && !strncasecmp(s, "close", 5)) conn_close = 1; else if (nl - s >= 10 && !strncasecmp(s, "keep-alive", 10)) conn_ka = 1; } }
            l = nl + 1; }
        if (conn_ka) conn_close = 0;
        if (bad_len) { c->close = 1; respond_raw(c, 400, "bad content-length\n"); break; }
        if (clen < 0 || clen > (1 << 24)) { c->close = 1; respond_raw(c, 413, "body too large\n"); break; }
        size_t total = (end + 4 - p) + clen; if (n < total) break;
        c->close = conn_close;
        if (srv_health && sp1 - p == 3 && !memcmp(p, "GET", 3) && (size_t)(sp2 - sp1 - 1) == srv_healthn && !memcmp(sp1 + 1, srv_health, srv_healthn)) health(c);
        else handle_one(c, p, sp1 - p, sp1 + 1, sp2 - sp1 - 1, hdr, hl, end + 4, clen);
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
static void conn_free(int ep, Conn *c) { ev_del(ep, c->fd); close(c->fd); free(c->in); free(c->out); free(c); }
static void serve_loop(int ls) {
    int ep = ev_open(); ev_add(ep, ls, OS_IN, 0);
    OsEvent evs[256]; Conn *ready[256]; int rdead[256], nready = 0;
    for (;;) {
        int k = ev_wait(ep, evs, 256); if (k < 0) { if (errno == EINTR) continue; die("waiting for events"); }
        for (int i = 0; i < k; i++) {
            Conn *c = ev_ptr(&evs[i]);
            if (!c) { for (;;) { int fd = os_accept(ls); if (fd < 0) break; int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                    c = xcalloc(1, sizeof *c); c->fd = fd; ev_add(ep, fd, OS_IN, c); } continue; }
            if (ev_out(&evs[i])) { int r = flush_out(c); if (r < 0 || (r == 0 && c->close)) { conn_free(ep, c); continue; }
                if (r == 0) ev_mod(ep, c->fd, OS_IN, c); continue; }
            int dead = 0;
            for (;;) { if (c->capin - c->nin < 4096) { c->capin = c->capin ? c->capin * 2 : 8192; c->in = realloc(c->in, c->capin); }
                ssize_t r = recv(c->fd, c->in + c->nin, c->capin - c->nin, 0);
                if (r > 0) { c->nin += r; continue; } if (r == 0 || errno != EAGAIN) dead = 1; break; }
            process(c); ready[nready] = c; rdead[nready++] = dead;
        }
        /* group commit: no response leaves before the commits it reports, or the versions it read, are durable */
        if (srv_need) { dbs_sync(srv_need); srv_need = 0; }
        for (int i = 0; i < nready; i++) { Conn *c = ready[i]; int dead = rdead[i];
            int r = flush_out(c);
            if (r < 0 || (r == 0 && (c->close || dead))) { conn_free(ep, c); continue; }
            if (r == 1) ev_mod(ep, c->fd, OS_OUT, c);
            else if (dead) conn_free(ep, c);
        }
        nready = 0;
    }
}
static int srv_listen(int port) {
    int ls = os_listen_socket(), one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one); setsockopt(ls, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(ls, (struct sockaddr *)&a, sizeof a) || listen(ls, 1024)) die("serve: cannot listen on port %d", port);
    return ls;
}
static int serve(const char *hname, int port, int workers, const char *dbdir) {
    srv_h = defs[intern(hname, strlen(hname))];
    int dbh = srv_h && srv_h->np == 2 && srv_h->pty[0] == T_DB;
    if (srv_h && srv_h->kind == D_FN && srv_h->np == 1 && tkind[srv_h->pty[0]] == 3 && defs[telem[srv_h->pty[0]]]->nv && tkind[srv_h->rty] == 3 && defs[telem[srv_h->rty]]->nv) fl_setup(hname);
    else { if (!srv_h || srv_h->kind != D_FN || srv_h->np != 1 + dbh || tkind[srv_h->pty[dbh]] != 3 || tkind[srv_h->rty] != 3) die("serve: %s must be (def %s ((req R)) S ...), (def %s ((d db) (req R)) S ...) with records R and S, or a flow step (def %s ((ev E)) N ...) over sums (docs/effects.md)", hname, hname, hname, hname);
        srv_req = defs[telem[srv_h->pty[dbh]]]; srv_res = defs[telem[srv_h->rty]]; }
    if (dbh) { for (int i = 0; i < srv_res->nf; i++) if (srv_res->fty[i] == T_DB) srv_dbf = i;
        if (srv_dbf < 0) die("serve: %s takes a db, so its result needs a db field", hname);
        if (workers > DBS_MAXW) die("serve: at most %d workers", DBS_MAXW);
        dbstore_open(dbdir, 1, 1, 0, 0); } /* before the fork: every worker maps the same heap, control block and file */
    double tc; compile_all(0, &tc); pack_flush();
    struct sigaction sa = { 0 }; sa.sa_handler = srv_trap; sa.sa_flags = SA_NODEFER; sigaction(SIGILL, &sa, 0); sigaction(SIGTRAP, &sa, 0); sigaction(SIGSEGV, &sa, 0);
    signal(SIGPIPE, SIG_IGN);
#if defined(__APPLE__)
    int ls = srv_listen(port); /* BSD SO_REUSEPORT hands every connection to one socket: the workers share this one */
    for (int w = 1; w < workers; w++) if (fork() == 0) { dbs_w = w; break; }
#else
    for (int w = 1; w < workers; w++) if (fork() == 0) { dbs_w = w; break; } /* each worker owns its arena copy and its own listening socket */
    int ls = srv_listen(port); /* SO_REUSEPORT: the kernel balances connections over the workers' sockets */
#endif
    fprintf(stderr, "pure serve: %s on :%d (pid %d), %d defs compiled in %.3f ms%s\n", hname, port, getpid(), nall, tc * 1e3, fl_on ? ", flow over contracts" : "");
    serve_loop(ls); return 0;
}
