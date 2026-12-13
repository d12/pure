/* ------------------------------------------------------------ outgoing HTTP/1.1 (and HTTPS) for contracts
 * An endpoint is deployment configuration (`--endpoint NAME=https://HOST[:PORT]`, or HOST:PORT for plain
 * HTTP), as is how it authenticates (`--sign NAME=aws4:REGION:SERVICE | bearer:ENVVAR | oauth2:TOKEN_URL`).
 * Calls are non-blocking: an Out is one connection driven by the serve loop's epoll, so a flow waiting on S3
 * parks and its worker serves other requests.  Connections are kept alive and pooled per endpoint (TLS
 * handshakes are the expensive part).  Responses are framed by content-length, chunked encoding or EOF.
 * sync_call is the same client, blocking, for the runtime's own calls (OAuth token refresh, backups to S3). */
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <netdb.h>
#include <fcntl.h>
typedef struct Out Out;
typedef struct Endp {
    char name[64], host[256]; int port, tls; struct sockaddr_in addr; double resolved;
    int auth; char region[32], service[32], tokvar[64]; struct Endp *tokep; char tokpath[512]; char tok[4096]; double tokexp; /* auth: 0 none, 1 aws4, 2 bearer from env, 3 oauth2 refresh */
    Out *idle[16]; int nidle; u64 opened, reused;
} Endp;
struct Out {
    int kind, fd, st; Endp *e; Tls *t; /* kind 1 (a Conn is 0); st: 0 connecting, 1 TLS handshake, 2 request in flight, 3 idle in the pool */
    Buf req; size_t roff; Buf in; int reused, queued, sent, head, idem; double deadline, idle_since; void *f;
};
static int cl_ep = -1; static char cl_ca[1024]; static int cl_ca_loaded;
static void cl_ca_load(void) {
    if (cl_ca_loaded) return; cl_ca_loaded = 1;
    const char *p = cl_ca[0] ? cl_ca : getenv("SSL_CERT_FILE") ? getenv("SSL_CERT_FILE") : "/etc/ssl/certs/ca-certificates.crt";
    if (!tls_load_ca(p)) die("no CA certificates in %s (--ca FILE)", p);
}
/* "https://host[:port][/path]", "http://host[:port][/path]" or "host:port"; path (if any) into path */
static void parse_url(const char *s, Endp *e, char *path, size_t pn) {
    e->tls = 0; e->port = 80; const char *h = s;
    if (!strncmp(s, "https://", 8)) { e->tls = 1; e->port = 443; h = s + 8; } else if (!strncmp(s, "http://", 7)) h = s + 7;
    const char *sl = strchr(h, '/'); size_t hl = sl ? (size_t)(sl - h) : strlen(h); if (path) snprintf(path, pn, "%s", sl ? sl : "/");
    const char *co = memchr(h, ':', hl); size_t nl = co ? (size_t)(co - h) : hl; if (!nl || nl >= sizeof e->host) die("bad endpoint address %s", s);
    memcpy(e->host, h, nl); e->host[nl] = 0; if (co) e->port = atoi(co + 1); else if (h == s) die("endpoint %s: give https://HOST, http://HOST or HOST:PORT", s);
}
static int ep_resolve(Endp *e) {
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *ai; char port[16]; snprintf(port, sizeof port, "%d", e->port);
    if (getaddrinfo(e->host, port, &hints, &ai)) return 0; memcpy(&e->addr, ai->ai_addr, sizeof e->addr); freeaddrinfo(ai); e->resolved = now(); return 1;
}

/* ---- responses: 0 incomplete, 1 complete, -1 malformed.  1xx interim responses are skipped. */
typedef struct { int status, keep; const char *hdr; size_t hl; Buf body; } Resp;
static int chunked(const char *p, size_t n, Buf *out) { /* decode a whole chunked body; 0 if incomplete */
    size_t i = 0; out->n = 0;
    for (;;) { size_t sz = 0; int d = 0; while (i < n && isxdigit((u8)p[i])) { if (sz > (1u << 26)) return -1; sz = sz * 16 + (isdigit((u8)p[i]) ? p[i] - '0' : (tolower((u8)p[i]) - 'a' + 10)); i++; d++; }
        const char *nl = memchr(p + i, '\n', n - i); if (!nl) return 0; if (!d) return -1; i = nl - p + 1; /* chunk extensions ignored */
        if (!sz) { for (;;) { const char *e = memchr(p + i, '\n', n - i); if (!e) return 0; size_t ln = e - (p + i); i = e - p + 1; if (ln == 0 || (ln == 1 && p[i - 2] == '\r')) return 1; } } /* trailers */
        if (n - i < sz + 2) return 0; bput(out, p + i, sz); if (out->n > (1u << 25)) return -1; i += sz; if (p[i] == '\r') i++; if (p[i] != '\n') return -1; i++; }
}
static int resp_parse(const char *p, size_t n, int head, int eof, Resp *r) {
    for (;;) { char *end = n >= 4 ? memmem(p, n, "\r\n\r\n", 4) : 0; if (!end) return eof || n > 65536 ? -1 : 0;
        if (n < 12 || memcmp(p, "HTTP/1.", 7) || p[8] != ' ' || !isdigit((u8)p[9]) || !isdigit((u8)p[10]) || !isdigit((u8)p[11])) return -1;
        r->status = (p[9] - '0') * 100 + (p[10] - '0') * 10 + p[11] - '0'; if (r->status < 100) return -1;
        const char *l1 = memchr(p, '\n', end - p + 2); r->hdr = l1 + 1; r->hl = end + 2 > r->hdr ? (size_t)(end + 2 - r->hdr) : 0;
        if (r->status < 200 && r->status != 101) { size_t k = end + 4 - p; p += k; n -= k; continue; }
        const char *v; size_t vn; r->keep = p[7] == '1'; r->body.n = 0;
        if (hdr_get(r->hdr, r->hl, "connection", &v, &vn) && vn >= 5 && !strncasecmp(v, "close", 5)) r->keep = 0;
        const char *b = end + 4; size_t bn = p + n - b;
        if (head || r->status == 204 || r->status == 304) return 1;
        if (hdr_get(r->hdr, r->hl, "transfer-encoding", &v, &vn) && vn >= 7 && !strncasecmp(v + vn - 7, "chunked", 7)) { int c = chunked(b, bn, &r->body); return c ? c : eof ? -1 : 0; }
        if (hdr_get(r->hdr, r->hl, "content-length", &v, &vn)) { size_t want = 0; for (size_t i = 0; i < vn; i++) { if (!isdigit((u8)v[i]) || want > (1u << 25)) return -1; want = want * 10 + v[i] - '0'; }
            if (bn < want) return eof ? -1 : 0; bput(&r->body, b, want); return 1; }
        if (!eof) return bn > (1u << 25) ? -1 : 0; r->keep = 0; bput(&r->body, b, bn); return 1; }
}

/* ---- requests.  h: the program's header fields (lower-case names, CR/LF already cleaned). */
static int oauth_refresh(Endp *e);
static void build_req(Endp *e, const char *method, const u8 *path, size_t pn, const u8 *query, size_t qn, Hdr *h, int nh, const u8 *body, size_t bn, Buf *o) {
    Hdr all[80]; int na = 0; char hosth[300]; int hostn = (e->tls ? e->port == 443 : e->port == 80) ? snprintf(hosth, sizeof hosth, "%s", e->host) : snprintf(hosth, sizeof hosth, "%s:%d", e->host, e->port);
    all[na++] = (Hdr){ "host", 4, (u8 *)hosth, hostn };
    for (int i = 0; i < nh && na < 70; i++) all[na++] = h[i];
    char amz[20], ph[65], cl[24]; Buf auth = { 0 };
    if (bn || !strcmp(method, "POST") || !strcmp(method, "PUT") || !strcmp(method, "PATCH")) all[na++] = (Hdr){ "content-length", 14, (u8 *)cl, snprintf(cl, sizeof cl, "%zu", bn) };
    if (e->auth == 1) { time_t t = time(0); struct tm g; gmtime_r(&t, &g); strftime(amz, sizeof amz, "%Y%m%dT%H%M%SZ", &g); u8 d[32]; sha256(body, bn, d); hex_lower(d, 32, ph);
        all[na++] = (Hdr){ "x-amz-content-sha256", 20, (u8 *)ph, 64 }; all[na++] = (Hdr){ "x-amz-date", 10, (u8 *)amz, 16 };
        const char *tk = getenv("AWS_SESSION_TOKEN"); if (tk && *tk) all[na++] = (Hdr){ "x-amz-security-token", 20, (u8 *)tk, strlen(tk) };
        aws4_sign(getenv("AWS_ACCESS_KEY_ID"), getenv("AWS_SECRET_ACCESS_KEY"), e->region, e->service, amz, method, pn ? path : (u8 *)"/", pn ? pn : 1, query, qn, all, na, ph, &auth); }
    else if (e->auth >= 2) { if (e->auth == 3 && now() > e->tokexp - 60) oauth_refresh(e); if (e->tok[0]) bprintf(&auth, "authorization: Bearer %s\r\n", e->tok); }
    bput(o, method, strlen(method)); bput(o, " ", 1); if (pn) bput(o, path, pn); else bput(o, "/", 1); if (qn) { bput(o, "?", 1); bput(o, query, qn); } bput(o, " HTTP/1.1\r\n", 11);
    for (int i = 0; i < na; i++) { bput(o, all[i].n, all[i].nn); bput(o, ": ", 2); bput(o, all[i].v, all[i].vn); bput(o, "\r\n", 2); }
    if (auth.n) bput(o, auth.p, auth.n); bput(o, "\r\n", 2); bput(o, body, bn); free(auth.p);
}

/* ---- the blocking client (runtime calls only, never a flow's) */
static int sync_call(Endp *e, const char *method, Buf *req, int tmo_ms, Resp *r, Buf *raw) { /* 0 response, else transport 1/2/3 */
    if (e->tls) cl_ca_load(); if (!e->resolved && !ep_resolve(e)) return 1;
    int fd = socket(AF_INET, SOCK_STREAM, 0); struct timeval tv = { tmo_ms / 1000, (tmo_ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv); setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (connect(fd, (struct sockaddr *)&e->addr, sizeof e->addr)) { close(fd); return 1; }
    Tls *t = e->tls ? tls_new(e->host) : 0; int sent = 0, tr = 0, head = !strcmp(method, "HEAD"); raw->n = 0; u8 b[65536];
    if (!t) { for (size_t o = 0; o < req->n;) { ssize_t w = send(fd, req->p + o, req->n - o, MSG_NOSIGNAL); if (w <= 0) { tr = o ? 3 : 1; break; } o += w; sent = 1; } }
    for (int queued = 0; !tr;) {
        if (t) { if (t->st == 3 && !queued) { tls_send(t, req->p, req->n); queued = 1; }
            for (size_t o = 0; o < t->out.n;) { ssize_t w = send(fd, t->out.p + o, t->out.n - o, MSG_NOSIGNAL); if (w <= 0) { tr = queued ? 3 : 1; break; } o += w; if (queued) sent = 1; }
            t->out.n = 0; if (tr) break; }
        ssize_t n = recv(fd, b, sizeof b, 0);
        if (n < 0) { tr = errno == EAGAIN ? (sent ? 2 : 1) : (sent ? 3 : 1); break; }
        if (t) { if (n && tls_feed(t, b, n)) { tr = sent ? 3 : 1; if (getenv("PURE_TLS_DEBUG")) fprintf(stderr, "tls %s: %s\n", e->host, t->err); break; } if (t->app.n) { bput(raw, t->app.p, t->app.n); t->app.n = 0; } }
        else bput(raw, b, n);
        if (!sent && n == 0) { tr = 1; break; }
        int k = resp_parse(raw->p ? raw->p : "", raw->n, head, n == 0 || (t && t->st == 4), r); if (k < 0) { tr = 3; break; } if (k) break; }
    tls_free(t); close(fd); return tr;
}
/* oauth2: POST the refresh token to the token endpoint, keep the access token until it expires */
static int oauth_refresh(Endp *e) {
    const char *id = getenv("OAUTH_CLIENT_ID"), *sec = getenv("OAUTH_CLIENT_SECRET"), *rt = getenv("OAUTH_REFRESH_TOKEN");
    if (!id || !sec || !rt) { fprintf(stderr, "pure serve: %s: oauth2 needs OAUTH_CLIENT_ID, OAUTH_CLIENT_SECRET and OAUTH_REFRESH_TOKEN\n", e->name); return 0; }
    Buf body = { 0 }, rq = { 0 }, raw = { 0 }; bput(&body, "grant_type=refresh_token&client_id=", 35); uri_enc(&body, (u8 *)id, strlen(id), 0);
    bput(&body, "&client_secret=", 15); uri_enc(&body, (u8 *)sec, strlen(sec), 0); bput(&body, "&refresh_token=", 15); uri_enc(&body, (u8 *)rt, strlen(rt), 0);
    Hdr ct = { "content-type", 12, (u8 *)"application/x-www-form-urlencoded", 33 }; Endp *te = e->tokep;
    build_req(te, "POST", (u8 *)e->tokpath, strlen(e->tokpath), 0, 0, &ct, 1, (u8 *)body.p, body.n, &rq);
    Resp r = { 0 }; int tr = sync_call(te, "POST", &rq, 10000, &r, &raw), ok = 0;
    if (!tr && r.status == 200 && r.body.n) { bput(&r.body, "", 0); const char *a = strstr(r.body.p, "\"access_token\""), *x = strstr(r.body.p, "\"expires_in\"");
        if (a && (a = strchr(a + 14, '"')) && (a = a + 1)) { const char *z = strchr(a, '"'); if (z && (size_t)(z - a) < sizeof e->tok) { memcpy(e->tok, a, z - a); e->tok[z - a] = 0; ok = 1; } }
        double ex = 3600; if (x && (x = strchr(x + 12, ':'))) ex = atof(x + 1); e->tokexp = now() + ex; }
    if (!ok) { fprintf(stderr, "pure serve: %s: oauth2 token refresh failed (transport %d, status %d)\n", e->name, tr, r.status); e->tokexp = now() + 5; }
    free(body.p); free(rq.p); free(raw.p); free(r.body.p); return ok;
}
static void endpoint_sign(Endp *e, const char *spec) { /* aws4:REGION:SERVICE | bearer:ENVVAR | oauth2:TOKEN_URL */
    if (!strncmp(spec, "aws4:", 5)) { const char *c = strchr(spec + 5, ':'); if (!c || c - spec - 5 >= 32 || strlen(c + 1) >= 32) die("--sign NAME=aws4:REGION:SERVICE");
        memcpy(e->region, spec + 5, c - spec - 5); e->region[c - spec - 5] = 0; strcpy(e->service, c + 1); e->auth = 1;
        if (!getenv("AWS_ACCESS_KEY_ID") || !getenv("AWS_SECRET_ACCESS_KEY")) die("--sign %s=aws4: set AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY", e->name); }
    else if (!strncmp(spec, "bearer:", 7)) { const char *v = getenv(spec + 7); if (!v || strlen(v) >= sizeof e->tok) die("--sign %s=bearer:%s: the variable is not set", e->name, spec + 7); strcpy(e->tok, v); e->auth = 2; }
    else if (!strncmp(spec, "oauth2:", 7)) { e->tokep = xcalloc(1, sizeof(Endp)); snprintf(e->tokep->name, sizeof e->tokep->name, "%s-token", e->name); parse_url(spec + 7, e->tokep, e->tokpath, sizeof e->tokpath); e->auth = 3; }
    else die("--sign NAME=aws4:REGION:SERVICE | bearer:ENVVAR | oauth2:TOKEN_URL");
}

/* ---- the non-blocking client */
static void out_close(Out *o) { if (o->fd >= 0) { epoll_ctl(cl_ep, EPOLL_CTL_DEL, o->fd, 0); close(o->fd); } tls_free(o->t); free(o->req.p); free(o->in.p); free(o); }
static void out_watch(Out *o) { int want_out = o->st == 0 || (o->t ? o->t->out.n > 0 : (o->st == 2 && o->roff < o->req.n));
    struct epoll_event ev = { .events = EPOLLIN | (want_out ? EPOLLOUT : 0), .data.ptr = o }; epoll_ctl(cl_ep, EPOLL_CTL_MOD, o->fd, &ev); }
static Out *out_new(Endp *e) {
    if (now() - e->resolved > 60) ep_resolve(e); /* addresses move (S3 rotates them); blocking, at most once a minute */
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0), one = 1; if (fd < 0) return 0; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (connect(fd, (struct sockaddr *)&e->addr, sizeof e->addr) && errno != EINPROGRESS) { close(fd); return 0; }
    Out *o = xcalloc(1, sizeof *o); o->kind = 1; o->fd = fd; o->e = e; e->opened++;
    struct epoll_event ev = { .events = EPOLLIN | EPOLLOUT, .data.ptr = o }; epoll_ctl(cl_ep, EPOLL_CTL_ADD, fd, &ev); return o;
}
static Out *out_get(Endp *e) { /* a pooled connection the server has not closed and that has been idle under 4 s, or a new one */
    while (e->nidle) { Out *o = e->idle[--e->nidle]; if (now() - o->idle_since < 4) { e->reused++; o->reused = 1; return o; } out_close(o); }
    return out_new(e);
}
static int out_flush(Out *o) { /* -1 on a write error */
    const char *p; size_t n, *off; size_t z = 0; if (o->t) { p = o->t->out.p; n = o->t->out.n; off = &z; } else { if (o->st != 2) return 0; p = o->req.p; n = o->req.n; off = &o->roff; }
    while (*off < n) { ssize_t w = send(o->fd, p + *off, n - *off, MSG_NOSIGNAL); if (w < 0) { if (errno == EAGAIN) break; return -1; } *off += w; if (o->t ? o->queued : 1) o->sent = 1; }
    if (o->t) { memmove(o->t->out.p, o->t->out.p + z, n - z); o->t->out.n = n - z; }
    return 0;
}
static void out_start(Out *o, void *f, Buf *req, const char *method, int tmo_ms) {
    o->f = f; o->req = *req; *req = (Buf){ 0 }; o->roff = 0; o->in.n = 0; o->queued = o->sent = 0; o->deadline = now() + tmo_ms / 1000.0;
    o->head = !strcmp(method, "HEAD"); o->idem = !strcmp(method, "GET") || o->head || !strcmp(method, "PUT") || !strcmp(method, "DELETE") || !strcmp(method, "OPTIONS");
    if (o->st == 3) { o->st = 2; if (o->t) { tls_send(o->t, o->req.p, o->req.n); o->queued = 1; } out_flush(o); out_watch(o); }
}
/* the flow side: a finished call (tr 0 with r filled, else transport 1-3) */
static void flow_call_done(void *f, Out *o, int tr, Resp *r);
static void out_finish(Out *o, int tr, Resp *r) {
    void *f = o->f; Endp *e = o->e; o->f = 0;
    if (tr && o->reused && !o->in.n && o->idem && !(o->t && o->t->app.n)) { /* a pooled connection the server had closed: replay an idempotent request once, fresh */
        Out *n = out_new(e); if (n) { n->f = f; n->req = o->req; o->req = (Buf){ 0 }; n->deadline = o->deadline; n->head = o->head; n->idem = 1; out_close(o); flow_call_done(f, n, -1, 0); return; } }
    int keep = !tr && r->keep && !(o->t && o->t->st != 3) && e->nidle < 16;
    if (keep) { o->st = 3; o->idle_since = now(); o->reused = 0; free(o->req.p); o->req = (Buf){ 0 }; e->idle[e->nidle++] = o; out_watch(o); }
    flow_call_done(f, 0, tr, r);
    if (!keep) out_close(o);
}
static void out_event(Out *o, u32 ev) {
    if (o->st == 3) { /* idle in the pool: the server closed it or sent something unasked */
        Endp *e = o->e; for (int i = 0; i < e->nidle; i++) if (e->idle[i] == o) { e->idle[i] = e->idle[--e->nidle]; break; } out_close(o); return; }
    if (o->st == 0) { int err = 0; socklen_t l = sizeof err; getsockopt(o->fd, SOL_SOCKET, SO_ERROR, &err, &l);
        if (err || (ev & (EPOLLERR | EPOLLHUP))) { out_finish(o, 1, 0); return; }
        if (!(ev & EPOLLOUT)) return;
        if (o->e->tls) { o->t = tls_new(o->e->host); o->st = 1; } else o->st = 2; }
    if (o->st == 1 && o->t->st == 3) { tls_send(o->t, o->req.p, o->req.n); o->queued = 1; o->st = 2; }
    if (out_flush(o)) { out_finish(o, o->sent ? 3 : 1, 0); return; }
    if (ev & (EPOLLIN | EPOLLHUP | EPOLLERR)) {
        u8 b[65536]; int eof = 0;
        for (;;) { ssize_t n = recv(o->fd, b, sizeof b, 0); if (n == 0) { eof = 1; break; } if (n < 0) { if (errno == EAGAIN) break; eof = 2; break; }
            if (o->t) { if (tls_feed(o->t, b, n)) { if (getenv("PURE_TLS_DEBUG")) fprintf(stderr, "tls %s: %s\n", o->e->host, o->t->err); out_finish(o, o->sent ? 3 : 1, 0); return; }
                if (o->t->app.n) { bput(&o->in, o->t->app.p, o->t->app.n); o->t->app.n = 0; } if (o->t->st == 4) { eof = 1; break; } }
            else bput(&o->in, b, n);
            if (o->in.n > (1u << 25) + 65536) break; }
        if (o->st == 1 && o->t->st == 3) { tls_send(o->t, o->req.p, o->req.n); o->queued = 1; o->st = 2; if (out_flush(o)) { out_finish(o, 3, 0); return; } }
        if (o->st == 2) { Resp r = { 0 }; int k = resp_parse(o->in.p ? o->in.p : "", o->in.n, o->head, eof != 0, &r);
            if (k > 0) { out_finish(o, 0, &r); free(r.body.p); return; } free(r.body.p);
            if (k < 0 || eof) { out_finish(o, o->in.n || o->sent ? 3 : 1, 0); return; } }
        else if (eof) { out_finish(o, 1, 0); return; } }
    out_watch(o);
}
