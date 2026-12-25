/* ------------------------------------------------------------ outgoing HTTP/1.1 (and HTTPS) for contracts
 * An endpoint is deployment configuration (`--endpoint NAME=https://HOST[:PORT]`, or HOST:PORT for plain
 * HTTP), as is how it authenticates (`--sign NAME=aws4:REGION:SERVICE | bearer:ENVVAR | oauth2:TOKEN_URL |
 * oauth2-basic:TOKEN_URL`).
 * Calls are non-blocking: an Out is one connection driven by the serve loop's epoll (kqueue on macOS, src/os.c), so a flow waiting on S3
 * parks and its worker serves other requests.  Connections are kept alive and pooled per endpoint (TLS
 * handshakes are the expensive part).  Responses are framed by content-length, chunked encoding or EOF.
 * sync_call is the same client, blocking, for the runtime's own calls (OAuth token refresh, backups to S3). */
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <fcntl.h>
typedef struct Out Out;
typedef struct Endp {
    char name[64], host[256]; int port, tls; struct sockaddr_in addr; double resolved, tried;
    int auth, basic; char region[32], service[32], tokvar[64]; struct Endp *tokep; char tokpath[512]; char tok[4096]; double tokexp; /* auth: 0 none, 1 aws4, 2 bearer from env, 3 oauth2 refresh, 4 gcp-sa, 5 tokvar: tok (a header of its own), 6 tokvar=tok appended to a form body, 7 tokvar: tok added to a JSON object body */
    Out *idle[16]; int nidle; u64 opened, reused;
    int pub, dyn, refs; double dns_exp; struct Endp *tmpl; PKey *sa; char saemail[256], sascope[256], saaud[512]; /* pub: --endpoint NAME=public; dyn: one host reached through it; sa: gcp-sa key */
} Endp;
struct Out {
    int kind, fd, st; Endp *e; Tls *t; /* kind 1 (a Conn is 0); st: 0 connecting, 1 TLS handshake, 2 request in flight, 3 idle in the pool, 4 resolving its host (UDP to the name servers) */
    u16 qid;
    Buf req; size_t roff; Buf in; int reused, queued, sent, head, idem; double deadline, idle_since; void *f;
};
static int cl_ep = -1; static int cl_ca_loaded; /* cl_ca (--ca) is declared in src/backup.c */
static void cl_ca_load(void) {
    if (cl_ca_loaded) return; cl_ca_loaded = 1;
    const char *p = cl_ca[0] ? cl_ca : getenv("SSL_CERT_FILE") ? getenv("SSL_CERT_FILE") : "/etc/ssl/certs/ca-certificates.crt";
    if (!cl_ca[0] && !getenv("SSL_CERT_FILE") && access(p, R_OK) && !access("/etc/ssl/cert.pem", R_OK)) p = "/etc/ssl/cert.pem"; /* not Debian/Ubuntu: macOS's bundle */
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
    e->tried = now(); if (getaddrinfo(e->host, port, &hints, &ai)) return 0; memcpy(&e->addr, ai->ai_addr, sizeof e->addr); freeaddrinfo(ai); e->resolved = now(); return 1;
}

/* ---- addresses that come from data (--endpoint NAME=public; docs/effects.md, "Calls to addresses from data")
 * The request record's `origin` ("https://HOST[:PORT]" or "http://...") names the server.  Users choose these (webhook
 * URLs, Web Push endpoints), so the runtime refuses, as transport 4 with nothing sent, an origin that is malformed or
 * whose host resolves to any private, loopback, link-local, shared, documentation, benchmarking, multicast or reserved
 * address, unless --allow-net CIDR admits it.  The host is resolved once (A records only: the client is IPv4) and the
 * connection goes to the address that was checked, so DNS cannot answer differently between the check and the connect
 * (rebinding); the answer is kept for its TTL (30 s to 5 min) and pooled connections stay on it.  Resolution does not
 * block: an Out starts by asking the name servers of /etc/resolv.conf over UDP from the serve loop.  Each host gets its
 * own Endp (pool, signing copied from the template), up to DYN_MAX per worker; redirects are never followed. */
#define DYN_MAX 512
static u32 net_ok[16][2]; static int net_nok; static Endp *dyn_eps[DYN_MAX]; static int dyn_n; static struct sockaddr_in dns_srv[3]; static int dns_n = -1;
static u32 cidr_mask(int b) { return b <= 0 ? 0 : b >= 32 ? ~0u : ~0u << (32 - b); }
static void net_allow(const char *spec) { /* --allow-net A.B.C.D/N */
    char a[64]; int b = 32; const char *sl = strchr(spec, '/'); snprintf(a, sizeof a, "%.*s", sl ? (int)(sl - spec) : (int)strlen(spec), spec); if (sl) b = atoi(sl + 1);
    struct in_addr ia; if (net_nok >= 16 || inet_pton(AF_INET, a, &ia) != 1 || b < 0 || b > 32) die("--allow-net A.B.C.D/N (at most 16)");
    net_ok[net_nok][0] = ntohl(ia.s_addr) & cidr_mask(b); net_ok[net_nok++][1] = b;
}
static int ip_blocked(u32 a) { /* host order */
    static const u32 R[][2] = { { 0x00000000, 8 }, { 0x0a000000, 8 }, { 0x64400000, 10 }, { 0x7f000000, 8 }, { 0xa9fe0000, 16 }, { 0xac100000, 12 }, { 0xc0000000, 24 },
        { 0xc0000200, 24 }, { 0xc0586300, 24 }, { 0xc0a80000, 16 }, { 0xc6120000, 15 }, { 0xc6336400, 24 }, { 0xcb007100, 24 }, { 0xe0000000, 4 }, { 0xf0000000, 4 } };
    for (int i = 0; i < net_nok; i++) if (((a ^ net_ok[i][0]) & cidr_mask(net_ok[i][1])) == 0) return 0;
    for (size_t i = 0; i < sizeof R / sizeof R[0]; i++) if (((a ^ R[i][0]) & cidr_mask(R[i][1])) == 0) return 1;
    return 0;
}
/* "https://host[:port]", lower-cased into host; 0 unless well formed: letters, digits, '-' and '.' only (IDNs arrive as
 * punycode), no userinfo, path or trailing dot, a port in 1..65535, and a host of digits and dots only if a dotted quad */
static int origin_parse(const u8 *s, size_t n, int *tls, char *host, int *port) {
    if (n > 8 && !memcmp(s, "https://", 8)) { *tls = 1; *port = 443; s += 8; n -= 8; } else if (n > 7 && !memcmp(s, "http://", 7)) { *tls = 0; *port = 80; s += 7; n -= 7; } else return 0;
    size_t i = 0; int digits_only = 1;
    for (; i < n && s[i] != ':'; i++) { u8 c = s[i]; if (!(isalnum(c) || c == '-' || c == '.') || i >= 253) return 0; if (!isdigit(c) && c != '.') digits_only = 0; host[i] = tolower(c); }
    host[i] = 0; if (!i || host[0] == '.' || host[0] == '-' || host[i - 1] == '.' || strstr(host, "..")) return 0;
    if (i < n) { if (i + 1 == n || n - i > 6) return 0; int p = 0; for (size_t j = i + 1; j < n; j++) { if (!isdigit(s[j])) return 0; p = p * 10 + s[j] - '0'; } if (p < 1 || p > 65535) return 0; *port = p; }
    struct in_addr ia; if (digits_only && inet_pton(AF_INET, host, &ia) != 1) return 0;
    return 1;
}
static void dns_servers(void) {
    dns_n = 0; FILE *f = fopen("/etc/resolv.conf", "r"); char l[256];
    while (f && fgets(l, sizeof l, f) && dns_n < 3) { char a[64]; struct in_addr ia; if (sscanf(l, " nameserver %63s", a) == 1 && inet_pton(AF_INET, a, &ia) == 1) {
        dns_srv[dns_n] = (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = htons(53), .sin_addr = ia }; dns_n++; } }
    if (f) fclose(f);
}
static int dns_query(Out *o) { /* sends one A query to every name server; 0 on failure */
    if (dns_n < 0) dns_servers(); if (!dns_n) return 0;
    int fd = os_nonblock(socket(AF_INET, SOCK_DGRAM, 0)); if (fd < 0) return 0; u8 q[300], r[2]; size_t n = 12; rand_bytes(r, 2); o->qid = r[0] << 8 | r[1];
    memset(q, 0, 12); q[0] = r[0]; q[1] = r[1]; q[2] = 1; q[5] = 1; /* recursion desired, one question */
    for (const char *h = o->e->host; *h;) { const char *d = strchr(h, '.'); size_t l = d ? (size_t)(d - h) : strlen(h); if (!l || l > 63) { close(fd); return 0; } q[n++] = l; memcpy(q + n, h, l); n += l; h += l + !!d; }
    q[n++] = 0; q[n++] = 0; q[n++] = 1; q[n++] = 0; q[n++] = 1; int sent = 0;
    for (int i = 0; i < dns_n; i++) sent += sendto(fd, q, n, 0, (struct sockaddr *)&dns_srv[i], sizeof dns_srv[i]) == (ssize_t)n;
    if (!sent) { close(fd); return 0; } o->fd = fd; o->st = 4; ev_add(cl_ep, fd, OS_IN, o); return 1;
}
static size_t dns_skip(const u8 *p, size_t n, size_t i) { /* past a (possibly compressed) name; n+1 if malformed */
    for (int k = 0; k < 128 && i < n; k++) { u8 l = p[i]; if (!l) return i + 1; if ((l & 0xc0) == 0xc0) return i + 2 <= n ? i + 2 : n + 1; if (l & 0xc0) return n + 1; i += 1 + l; }
    return n + 1;
}
/* an answer: 1 resolved to an allowed address (into e), 4 no address or any address refused, 0 not ours or not usable yet */
static int dns_answer(Out *o, const u8 *p, size_t n) {
    if (n < 12 || (p[0] << 8 | p[1]) != o->qid || !(p[2] & 0x80)) return 0; int rc = p[3] & 15; if (rc == 3) return 4; if (rc) return 0;
    int qd = p[4] << 8 | p[5], an = p[6] << 8 | p[7]; size_t i = 12; for (int k = 0; k < qd; k++) { i = dns_skip(p, n, i) + 4; if (i > n) return 0; }
    u32 pick = 0, ttl = 300; int got = 0;
    for (int k = 0; k < an; k++) { i = dns_skip(p, n, i); if (i + 10 > n) return 0; int ty = p[i] << 8 | p[i + 1], cl = p[i + 2] << 8 | p[i + 3]; u32 t = be32(p + i + 4); size_t rl = p[i + 8] << 8 | p[i + 9]; i += 10; if (i + rl > n) return 0;
        if (ty == 1 && cl == 1 && rl == 4) { u32 a = be32(p + i); if (ip_blocked(a)) return 4; if (!got++) pick = a; if (t < ttl) ttl = t; } i += rl; }
    if (!got) return 4;
    o->e->addr.sin_family = AF_INET; o->e->addr.sin_port = htons(o->e->port); o->e->addr.sin_addr.s_addr = htonl(pick); o->e->resolved = now(); o->e->dns_exp = now() + (ttl < 30 ? 30 : ttl);
    return 1;
}
/* the Endp for one host behind a public template, made on first use; 0 when the table is full of hosts in use */
static void out_close(Out *o);
static Endp *dyn_endp(Endp *t, int tls, const char *host, int port) {
    for (int i = 0; i < dyn_n; i++) { Endp *e = dyn_eps[i]; if (e->tmpl == t && e->tls == tls && e->port == port && !strcmp(e->host, host)) return e; }
    int slot = dyn_n < DYN_MAX ? dyn_n++ : -1;
    for (int i = 0; slot < 0 && i < DYN_MAX; i++) { Endp *e = dyn_eps[i]; while (e->nidle) out_close(e->idle[--e->nidle]); if (!e->refs) { free(e); slot = i; } }
    if (slot < 0) return 0;
    Endp *e = xmalloc(sizeof *e); *e = *t; e->nidle = 0; e->opened = e->reused = 0; e->refs = 0; e->pub = 0; e->dyn = 1; e->tmpl = t; e->tls = tls; e->port = port; snprintf(e->host, sizeof e->host, "%s", host);
    e->resolved = 0; e->dns_exp = 0; struct in_addr ia;
    if (inet_pton(AF_INET, host, &ia) == 1) { e->addr = (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = htons(port), .sin_addr = ia }; e->resolved = now(); e->dns_exp = 1e18; }
    if (tls) cl_ca_load(); dyn_eps[slot] = e; return e;
}
/* where a call goes: the contract's endpoint, or for a public one the host its request names; 0 with *why = 4 if refused */
static Endp *call_endp(Endp *t, const u8 *origin, size_t on, int *why) {
    *why = 0; if (!t->pub) return t; int tls, port; char host[256];
    if (!origin_parse(origin, on, &tls, host, &port)) { *why = 4; return 0; }
    size_t hn = strlen(host); int local = !strcmp(host, "localhost") || (hn > 10 && !strcmp(host + hn - 10, ".localhost")); /* RFC 6761: loopback, never asked of DNS */
    if (local && ip_blocked(0x7f000001)) { *why = 4; return 0; }
    Endp *e = dyn_endp(t, tls, host, port); if (!e) { *why = 1; return 0; }
    if (local) { e->addr = (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(0x7f000001) }; e->resolved = now(); e->dns_exp = 1e18; }
    if (e->dns_exp > 1e17 && ip_blocked(ntohl(e->addr.sin_addr.s_addr))) { *why = 4; return 0; } /* literal and loopback addresses: checked on every call */
    return e;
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

/* ---- AWS credentials: AWS_ACCESS_KEY_ID / AWS_SECRET_ACCESS_KEY (/ AWS_SESSION_TOKEN) from the environment, or else the
 * EC2 instance role through IMDSv2, refreshed five minutes before they expire (a blocking call, a few times a day).
 * The role is how a node should hold keys: nothing on disk, and they rotate. $PURE_IMDS=HOST:PORT points elsewhere (tests). */
static char aws_id[256], aws_secret[256], aws_token[4096]; static double aws_exp;
static int sync_call(Endp *e, const char *method, Buf *req, int tmo_ms, Resp *r, Buf *raw);
static int json_get(const char *s, const char *k, char *out, size_t on) { /* "k" : "value" (no escapes in what IMDS returns) */
    char pat[64]; snprintf(pat, sizeof pat, "\"%s\"", k); const char *p = strstr(s, pat); if (!p) return 0; p = strchr(p + strlen(pat), '"'); if (!p) return 0; p++;
    const char *z = strchr(p, '"'); if (!z || (size_t)(z - p) >= on) return 0; memcpy(out, p, z - p); out[z - p] = 0; return 1;
}
static int aws_creds(void) {
    const char *id = getenv("AWS_ACCESS_KEY_ID"), *sec = getenv("AWS_SECRET_ACCESS_KEY");
    if (id && sec) { snprintf(aws_id, sizeof aws_id, "%s", id); snprintf(aws_secret, sizeof aws_secret, "%s", sec); const char *t = getenv("AWS_SESSION_TOKEN"); snprintf(aws_token, sizeof aws_token, "%s", t ? t : ""); aws_exp = 1e18; return 1; }
    if (aws_id[0] && now() < aws_exp - 300) return 1;
    Endp m = { 0 }; parse_url(getenv("PURE_IMDS") ? getenv("PURE_IMDS") : "169.254.169.254:80", &m, 0, 0); Resp r = { 0 }; Buf raw = { 0 }, rq = { 0 }; char tok[256] = "", role[256], path[400]; int ok = 0;
    bprintf(&rq, "PUT /latest/api/token HTTP/1.1\r\nhost: %s\r\nx-aws-ec2-metadata-token-ttl-seconds: 21600\r\ncontent-length: 0\r\n\r\n", m.host);
    if (!sync_call(&m, "PUT", &rq, 2000, &r, &raw) && r.status == 200 && r.body.n < sizeof tok) { memcpy(tok, r.body.p, r.body.n); tok[r.body.n] = 0; }
    for (int step = 0; tok[0] && step < 2; step++) { rq.n = 0; raw.n = 0; free(r.body.p); r = (Resp){ 0 };
        snprintf(path, sizeof path, "/latest/meta-data/iam/security-credentials/%s", step ? role : "");
        bprintf(&rq, "GET %s HTTP/1.1\r\nhost: %s\r\nx-aws-ec2-metadata-token: %s\r\n\r\n", path, m.host, tok);
        if (sync_call(&m, "GET", &rq, 2000, &r, &raw) || r.status != 200) break; bput(&r.body, "", 0);
        if (!step) { size_t n = strcspn(r.body.p, "\r\n"); if (!n || n >= sizeof role) break; memcpy(role, r.body.p, n); role[n] = 0; continue; }
        char ex[64] = ""; ok = json_get(r.body.p, "AccessKeyId", aws_id, sizeof aws_id) && json_get(r.body.p, "SecretAccessKey", aws_secret, sizeof aws_secret) && json_get(r.body.p, "Token", aws_token, sizeof aws_token);
        json_get(r.body.p, "Expiration", ex, sizeof ex); struct tm t = { 0 }; aws_exp = now() + 3600;
        if (strptime(ex, "%Y-%m-%dT%H:%M:%S", &t)) aws_exp = now() + (double)(timegm(&t) - time(0)); }
    free(rq.p); free(raw.p); free(r.body.p);
    if (!ok) { fprintf(stderr, "pure: no AWS credentials: set AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY, or run on EC2 with an instance role\n"); aws_exp = now() + 310; }
    return ok;
}

/* ---- requests.  h: the program's header fields (lower-case names, CR/LF already cleaned). */
static int oauth_refresh(Endp *e);
static int sa_refresh(Endp *e);
static void build_req(Endp *e, const char *method, const u8 *path, size_t pn, const u8 *query, size_t qn, Hdr *h, int nh, const u8 *body, size_t bn, Buf *o) {
    Buf fb = { 0 }; if (e->auth == 6) { /* the secret as one more form field (Turnstile's secret=): appended here, so it never becomes a value */
        bput(&fb, body, bn); if (bn) bput(&fb, "&", 1); bput(&fb, e->tokvar, strlen(e->tokvar)); bput(&fb, "=", 1);
        for (const u8 *q = (u8 *)e->tok; *q; q++) if (isalnum(*q) || strchr("-._~", *q)) bput(&fb, q, 1); else bprintf(&fb, "%%%02X", *q);
        body = (u8 *)fb.p; bn = fb.n; }
    else if (e->auth == 7 && bn >= 2 && body[bn - 1] == '}') { /* the same as one more member of a JSON object */
        bput(&fb, body, bn - 1); if (body[bn - 2] != '{') bput(&fb, ",", 1); bprintf(&fb, "\"%s\":\"", e->tokvar);
        for (const u8 *q = (u8 *)e->tok; *q; q++) if (*q == '"' || *q == '\\') bprintf(&fb, "\\%c", *q); else if (*q < 32) bprintf(&fb, "\\u%04x", *q); else bput(&fb, q, 1);
        bput(&fb, "\"}", 2); body = (u8 *)fb.p; bn = fb.n; }
    Hdr all[80]; int na = 0; char hosth[300]; int hostn = (e->tls ? e->port == 443 : e->port == 80) ? snprintf(hosth, sizeof hosth, "%s", e->host) : snprintf(hosth, sizeof hosth, "%s:%d", e->host, e->port);
    all[na++] = (Hdr){ "host", 4, (u8 *)hosth, hostn };
    for (int i = 0; i < nh && na < 70; i++) all[na++] = h[i];
    char amz[20], ph[65], cl[24]; Buf auth = { 0 };
    if (bn || !strcmp(method, "POST") || !strcmp(method, "PUT") || !strcmp(method, "PATCH")) all[na++] = (Hdr){ "content-length", 14, (u8 *)cl, snprintf(cl, sizeof cl, "%zu", bn) };
    if (e->auth == 1) { time_t t = time(0); struct tm g; gmtime_r(&t, &g); strftime(amz, sizeof amz, "%Y%m%dT%H%M%SZ", &g); u8 d[32]; sha256(body, bn, d); hex_lower(d, 32, ph);
        all[na++] = (Hdr){ "x-amz-content-sha256", 20, (u8 *)ph, 64 }; all[na++] = (Hdr){ "x-amz-date", 10, (u8 *)amz, 16 };
        aws_creds(); if (aws_token[0]) all[na++] = (Hdr){ "x-amz-security-token", 20, (u8 *)aws_token, strlen(aws_token) };
        aws4_sign(aws_id, aws_secret, e->region, e->service, amz, method, pn ? path : (u8 *)"/", pn ? pn : 1, query, qn, all, na, ph, &auth); }
    else if (e->auth >= 2 && e->auth < 6) { if (e->auth == 3 && now() > e->tokexp - 60) oauth_refresh(e); if (e->auth == 4 && now() > e->tokexp - 60) sa_refresh(e); if (e->auth == 5) bprintf(&auth, "%s: %s\r\n", e->tokvar, e->tok); else if (e->tok[0]) bprintf(&auth, "authorization: Bearer %s\r\n", e->tok); }
    bput(o, method, strlen(method)); bput(o, " ", 1); if (pn) bput(o, path, pn); else bput(o, "/", 1); if (qn) { bput(o, "?", 1); bput(o, query, qn); } bput(o, " HTTP/1.1\r\n", 11);
    for (int i = 0; i < na; i++) { bput(o, all[i].n, all[i].nn); bput(o, ": ", 2); bput(o, all[i].v, all[i].vn); bput(o, "\r\n", 2); }
    if (auth.n) bput(o, auth.p, auth.n); bput(o, "\r\n", 2); bput(o, body, bn); free(auth.p); free(fb.p);
}

/* ---- the blocking client (runtime calls only, never a flow's) */
static int sync_call(Endp *e, const char *method, Buf *req, int tmo_ms, Resp *r, Buf *raw) { /* 0 response, else transport 1/2/3 */
    if (e->tls) cl_ca_load(); if (!e->resolved && !ep_resolve(e)) return 1;
    int fd = socket(AF_INET, SOCK_STREAM, 0); os_nosigpipe(fd); struct timeval tv = { tmo_ms / 1000, (tmo_ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv); setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (connect(fd, (struct sockaddr *)&e->addr, sizeof e->addr)) { close(fd); return 1; }
    Tls *t = e->tls ? tls_new(e->host) : 0; int sent = 0, tr = 0, head = !strcmp(method, "HEAD"); raw->n = 0; u8 b[65536];
    if (!t) { for (size_t o = 0; o < req->n;) { ssize_t w = send(fd, req->p + o, req->n - o, MSG_NOSIGNAL); if (w <= 0) { tr = o ? 3 : 1; break; } o += w; sent = 1; } }
    for (int queued = 0; !tr;) {
        if (t) { if (t->st == 3 && !queued) { tls_send(t, req->p, req->n); queued = 1; }
            for (size_t o = 0; o < t->out.n;) { ssize_t w = send(fd, t->out.p + o, t->out.n - o, MSG_NOSIGNAL); if (w <= 0) { tr = queued ? 3 : 1; break; } o += w; if (queued) sent = 1; }
            t->out.n = 0; if (tr) break; }
        os_quickack(fd); ssize_t n = recv(fd, b, sizeof b, 0);
        if (n < 0) { tr = errno == EAGAIN ? (sent ? 2 : 1) : (sent ? 3 : 1); break; }
        if (t) { if (n && tls_feed(t, b, n)) { tr = sent ? 3 : 1; if (getenv("PURE_TLS_DEBUG")) fprintf(stderr, "tls %s: %s\n", e->host, t->err); break; } if (t->app.n) { bput(raw, t->app.p, t->app.n); t->app.n = 0; } }
        else bput(raw, b, n);
        if (!sent && n == 0) { tr = 1; break; }
        int k = resp_parse(raw->p ? raw->p : "", raw->n, head, n == 0 || (t && t->st == 4), r); if (k < 0) { tr = 3; break; } if (k) break; }
    tls_free(t); close(fd); return tr;
}
/* oauth2: POST the refresh token to the token endpoint, keep the access token until it expires */
static const char *oauth_env(Endp *e, const char *var) { /* VAR_NAME for endpoint NAME (gmail.second: _GMAIL_SECOND), so two endpoints can be two accounts, else VAR */
    char k[256]; int n = snprintf(k, sizeof k, "%s_", var); for (const char *p = e->name; *p && n < (int)sizeof k - 1; p++) k[n++] = isalnum((u8)*p) ? toupper((u8)*p) : '_'; k[n] = 0;
    const char *v = getenv(k); return v && *v ? v : getenv(var);
}
static int oauth_refresh(Endp *e) {
    const char *id = oauth_env(e, "OAUTH_CLIENT_ID"), *sec = oauth_env(e, "OAUTH_CLIENT_SECRET"), *rt = oauth_env(e, "OAUTH_REFRESH_TOKEN");
    if (!id || !sec || !rt) { fprintf(stderr, "pure serve: %s: oauth2 needs OAUTH_CLIENT_ID, OAUTH_CLIENT_SECRET and OAUTH_REFRESH_TOKEN\n", e->name); return 0; }
    Buf body = { 0 }, rq = { 0 }, raw = { 0 }, ba = { 0 }; bput(&body, "grant_type=refresh_token", 24); const char *ua = oauth_env(e, "OAUTH_USER_AGENT");
    if (!e->basic) { bput(&body, "&client_id=", 11); uri_enc(&body, (u8 *)id, strlen(id), 0); bput(&body, "&client_secret=", 15); uri_enc(&body, (u8 *)sec, strlen(sec), 0); }
    else { Buf p = { 0 }; bprintf(&p, "%s:%s", id, sec); bput(&ba, "Basic ", 6); static const char b[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (size_t i = 0; i < p.n; i += 3) { u32 w = (u32)(u8)p.p[i] << 16 | (i + 1 < p.n ? (u32)(u8)p.p[i + 1] << 8 : 0) | (i + 2 < p.n ? (u8)p.p[i + 2] : 0);
            char q[4] = { b[w >> 18 & 63], b[w >> 12 & 63], i + 1 < p.n ? b[w >> 6 & 63] : '=', i + 2 < p.n ? b[w & 63] : '=' }; bput(&ba, q, 4); } free(p.p); }
    bput(&body, "&refresh_token=", 15); uri_enc(&body, (u8 *)rt, strlen(rt), 0);
    Hdr hs[3] = { { "content-type", 12, (u8 *)"application/x-www-form-urlencoded", 33 } }; int nh = 1; Endp *te = e->tokep;
    if (e->basic) hs[nh++] = (Hdr){ "authorization", 13, (u8 *)ba.p, ba.n };
    if (ua && *ua) hs[nh++] = (Hdr){ "user-agent", 10, (u8 *)ua, strlen(ua) };
    build_req(te, "POST", (u8 *)e->tokpath, strlen(e->tokpath), 0, 0, hs, nh, (u8 *)body.p, body.n, &rq); free(ba.p);
    Resp r = { 0 }; int tr = sync_call(te, "POST", &rq, 10000, &r, &raw), ok = 0;
    if (!tr && r.status == 200 && r.body.n) { bput(&r.body, "", 0); const char *a = strstr(r.body.p, "\"access_token\""), *x = strstr(r.body.p, "\"expires_in\"");
        if (a && (a = strchr(a + 14, '"')) && (a = a + 1)) { const char *z = strchr(a, '"'); if (z && (size_t)(z - a) < sizeof e->tok) { memcpy(e->tok, a, z - a); e->tok[z - a] = 0; ok = 1; } }
        double ex = 3600; if (x && (x = strchr(x + 12, ':'))) ex = atof(x + 1); e->tokexp = now() + ex; }
    if (!ok) { fprintf(stderr, "pure serve: %s: oauth2 token refresh failed (transport %d, status %d)\n", e->name, tr, r.status); e->tokexp = now() + 5; }
    free(body.p); free(rq.p); free(raw.p); free(r.body.p); return ok;
}
/* gcp-sa: a Google service account (the JSON file Google issues).  The runtime signs an RS256 JWT with its private key,
 * trades it at token_uri for an access token (RFC 7523) and keeps that until a minute before it expires, like oauth2. */
static void b64url_put(Buf *b, const u8 *p, size_t n) {
    static const char A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    for (size_t i = 0; i < n; i += 3) { u32 w = p[i] << 16 | (i + 1 < n ? p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0); char c[4] = { A[w >> 18 & 63], A[w >> 12 & 63], A[w >> 6 & 63], A[w & 63] }; bput(b, c, i + 2 < n ? 4 : i + 1 < n ? 3 : 2); }
}
static int json_str_esc(const char *s, const char *k, char *out, size_t on) { /* "k": "value" with \n, \/, \", \\ undone */
    char pat[64]; snprintf(pat, sizeof pat, "\"%s\"", k); const char *p = strstr(s, pat); if (!p) return 0; p += strlen(pat); while (*p == ' ' || *p == ':' || *p == '\n' || *p == '\t') p++; if (*p++ != '"') return 0;
    size_t n = 0; for (; *p && *p != '"'; p++) { char c = *p; if (c == '\\') { c = *++p; c = c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c; if (!c) return 0; } if (n + 1 >= on) return 0; out[n++] = c; }
    out[n] = 0; return *p == '"';
}
static int sa_refresh(Endp *e) {
    Endp *te = e->tokep; Buf j = { 0 }, c = { 0 }, body = { 0 }, rq = { 0 }, raw = { 0 }; long t = (long)time(0); u8 sig[512]; size_t sn;
    b64url_put(&j, (const u8 *)"{\"alg\":\"RS256\",\"typ\":\"JWT\"}", 27); bput(&j, ".", 1);
    bprintf(&c, "{\"iss\":\"%s\",\"scope\":\"%s\",\"aud\":\"%s\",\"iat\":%ld,\"exp\":%ld}", e->saemail, e->sascope, e->saaud, t, t + 3600);
    b64url_put(&j, (u8 *)c.p, c.n); int ok = rsa_sign256(e->sa, (u8 *)j.p, j.n, sig, &sn);
    bput(&j, ".", 1); b64url_put(&j, sig, sn);
    bput(&body, "grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Ajwt-bearer&assertion=", 75); bput(&body, j.p, j.n);
    Hdr ct = { "content-type", 12, (u8 *)"application/x-www-form-urlencoded", 33 }; build_req(te, "POST", (u8 *)e->tokpath, strlen(e->tokpath), 0, 0, &ct, 1, (u8 *)body.p, body.n, &rq);
    Resp r = { 0 }; int tr = ok ? sync_call(te, "POST", &rq, 10000, &r, &raw) : 1; ok = 0;
    if (!tr && r.status == 200 && r.body.n) { bput(&r.body, "", 0); double ex = 3600; const char *x = strstr(r.body.p, "\"expires_in\"");
        if (json_str_esc(r.body.p, "access_token", e->tok, sizeof e->tok)) ok = 1; if (x && (x = strchr(x + 12, ':'))) ex = atof(x + 1); e->tokexp = now() + ex; }
    if (!ok) { fprintf(stderr, "pure serve: %s: service-account token exchange failed (transport %d, status %d)\n", e->name, tr, r.status); e->tokexp = now() + 5; }
    free(j.p); free(c.p); free(body.p); free(rq.p); free(raw.p); free(r.body.p); return ok;
}
static void endpoint_sign(Endp *e, const char *spec) { /* aws4:REGION:SERVICE | bearer:ENVVAR | oauth2:TOKEN_URL | gcp-sa:FILE[:SCOPE] */
    if (!strncmp(spec, "gcp-sa:", 7)) { char path[1024], *sc; snprintf(path, sizeof path, "%s", spec + 7); if ((sc = strstr(path, ":https://"))) *sc++ = 0;
        snprintf(e->sascope, sizeof e->sascope, "%s", sc ? sc : "https://www.googleapis.com/auth/cloud-platform");
        FILE *f = fopen(path, "rb"); if (!f) die("--sign %s=gcp-sa:%s: cannot open the service-account file", e->name, path);
        static char b[16384]; size_t n = fread(b, 1, sizeof b - 1, f); fclose(f); b[n] = 0; static char pem[8192]; char uri[512];
        if (!json_str_esc(b, "client_email", e->saemail, sizeof e->saemail) || !json_str_esc(b, "private_key", pem, sizeof pem)) die("--sign %s=gcp-sa: %s lacks client_email or private_key", e->name, path);
        if (!json_str_esc(b, "token_uri", uri, sizeof uri)) strcpy(uri, "https://oauth2.googleapis.com/token"); snprintf(e->saaud, sizeof e->saaud, "%s", uri);
        e->sa = xcalloc(1, sizeof(PKey)); if (!pkey_parse((u8 *)pem, strlen(pem), e->sa) || e->sa->kind != 1) die("--sign %s=gcp-sa: the private_key in %s is not an RSA key", e->name, path);
        memset(b, 0, sizeof b); memset(pem, 0, sizeof pem);
        e->tokep = xcalloc(1, sizeof(Endp)); snprintf(e->tokep->name, sizeof e->tokep->name, "%s-token", e->name); parse_url(uri, e->tokep, e->tokpath, sizeof e->tokpath); e->auth = 4; return; }
    if (!strncmp(spec, "aws4:", 5)) { const char *c = strchr(spec + 5, ':'); if (!c || c - spec - 5 >= 32 || strlen(c + 1) >= 32) die("--sign NAME=aws4:REGION:SERVICE");
        memcpy(e->region, spec + 5, c - spec - 5); e->region[c - spec - 5] = 0; strcpy(e->service, c + 1); e->auth = 1;
        if (!aws_creds()) die("--sign %s=aws4: no credentials", e->name); }
    else if (!strncmp(spec, "bearer:", 7)) { const char *v = getenv(spec + 7); if (!v || strlen(v) >= sizeof e->tok) die("--sign %s=bearer:%s: the variable is not set", e->name, spec + 7); strcpy(e->tok, v); e->auth = 2; }
    else if (!strncmp(spec, "header:", 7)) { const char *c = strchr(spec + 7, ':'), *v = c ? getenv(c + 1) : 0; /* a fixed token in a header of its own (Postmark's X-Postmark-Server-Token) */
        if (!c || c == spec + 7 || c - spec - 7 >= (long)sizeof e->tokvar) die("--sign NAME=header:HEADER:ENVVAR");
        for (const char *q = spec + 7; q < c; q++) if (!(isalnum((u8)*q) || *q == '-')) die("--sign %s=header: the header name may hold letters, digits and '-' only", e->name);
        if (!v || strlen(v) >= sizeof e->tok || strpbrk(v, "\r\n")) die("--sign %s=header:...:%s: the variable is not set (or holds a line break)", e->name, c + 1);
        memcpy(e->tokvar, spec + 7, c - spec - 7); e->tokvar[c - spec - 7] = 0; strcpy(e->tok, v); e->auth = 5; }
    else if (!strncmp(spec, "form:", 5)) { const char *c = strchr(spec + 5, ':'), *v = c ? getenv(c + 1) : 0; /* a fixed secret as a form field of the body */
        if (!c || c == spec + 5 || c - spec - 5 >= (long)sizeof e->tokvar) die("--sign NAME=form:FIELD:ENVVAR");
        for (const char *q = spec + 5; q < c; q++) if (!(isalnum((u8)*q) || *q == '-' || *q == '_')) die("--sign %s=form: the field name may hold letters, digits, '-' and '_' only", e->name);
        if (!v || strlen(v) >= sizeof e->tok) die("--sign %s=form:...:%s: the variable is not set", e->name, c + 1);
        memcpy(e->tokvar, spec + 5, c - spec - 5); e->tokvar[c - spec - 5] = 0; strcpy(e->tok, v); e->auth = 6; }
    else if (!strncmp(spec, "json:", 5)) { const char *c = strchr(spec + 5, ':'), *v = c ? getenv(c + 1) : 0; /* a fixed secret as a member of the JSON body */
        if (!c || c == spec + 5 || c - spec - 5 >= (long)sizeof e->tokvar) die("--sign NAME=json:FIELD:ENVVAR");
        for (const char *q = spec + 5; q < c; q++) if (!(isalnum((u8)*q) || *q == '-' || *q == '_')) die("--sign %s=json: the field name may hold letters, digits, '-' and '_' only", e->name);
        if (!v || strlen(v) >= sizeof e->tok) die("--sign %s=json:...:%s: the variable is not set", e->name, c + 1);
        memcpy(e->tokvar, spec + 5, c - spec - 5); e->tokvar[c - spec - 5] = 0; strcpy(e->tok, v); e->auth = 7; }
    else if (!strncmp(spec, "oauth2:", 7)) { e->tokep = xcalloc(1, sizeof(Endp)); snprintf(e->tokep->name, sizeof e->tokep->name, "%s-token", e->name); parse_url(spec + 7, e->tokep, e->tokpath, sizeof e->tokpath); e->auth = 3; }
    else if (!strncmp(spec, "oauth2-basic:", 13)) { e->basic = 1; char s[1024]; snprintf(s, sizeof s, "oauth2:%s", spec + 13); endpoint_sign(e, s); } /* client id and secret in an Authorization: Basic header (RFC 6749, 2.3.1) */
    else die("--sign NAME=aws4:REGION:SERVICE | bearer:ENVVAR | header:HEADER:ENVVAR | form:FIELD:ENVVAR | json:FIELD:ENVVAR | oauth2:TOKEN_URL | oauth2-basic:TOKEN_URL | gcp-sa:FILE[:SCOPE]");
}

/* ---- the non-blocking client */
static void out_close(Out *o) { if (o->fd >= 0) { ev_del(cl_ep, o->fd); close(o->fd); } o->e->refs--; tls_free(o->t); free(o->req.p); free(o->in.p); free(o); }
static void out_watch(Out *o) { if (o->st == 4) return; int want_out = o->st == 0 || (o->t ? o->t->out.n > 0 : (o->st == 2 && o->roff < o->req.n));
    ev_mod(cl_ep, o->fd, OS_IN | (want_out ? OS_OUT : 0), o); }
static int out_connect(Out *o) { /* 0 if no connection could be started */
    Endp *e = o->e; int fd = os_nonblock(socket(AF_INET, SOCK_STREAM, 0)), one = 1; if (fd < 0) return 0; os_nosigpipe(fd); setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (connect(fd, (struct sockaddr *)&e->addr, sizeof e->addr) && errno != EINPROGRESS) { close(fd); return 0; }
    o->fd = fd; o->st = 0; e->opened++; ev_add(cl_ep, fd, OS_IN | OS_OUT, o); return 1;
}
static Out *out_new(Endp *e) {
    /* addresses move (S3 rotates them); blocking, at most once a minute (while resolving fails: the last address, or a refusal, and another try after 60 or 5 s) */
    if (!e->dyn && now() - e->resolved > 60 && now() - e->tried > (e->resolved ? 60 : 5)) ep_resolve(e);
    if (!e->dyn && !e->resolved) return 0;
    Out *o = xcalloc(1, sizeof *o); o->kind = 1; o->fd = -1; o->e = e; e->refs++;
    if (e->dyn && now() > e->dns_exp ? !dns_query(o) : !out_connect(o)) { out_close(o); return 0; }
    return o;
}
static Out *out_get(Endp *e) { /* a pooled connection the server has not closed and that has been idle under 4 s, or a new one */
    while (e->nidle) { Out *o = e->idle[--e->nidle]; if (now() - o->idle_since < 4) { e->reused++; o->reused = 1; return o; } out_close(o); }
    return out_new(e);
}
static int out_flush(Out *o) { /* -1 on a write error */
    const char *p; size_t n, *off; size_t z = 0; if (o->t) { p = o->t->out.p; n = o->t->out.n; off = &z; } else { if (o->st != 2) return 0; p = o->req.p; n = o->req.n; off = &o->roff; }
    while (*off < n) { ssize_t w = send(o->fd, p + *off, n - *off, MSG_NOSIGNAL); if (w < 0) { if (errno == EAGAIN) break; return -1; } *off += w; if (o->t ? o->queued : 1) o->sent = 1; }
    if (o->t) { memmove(o->t->out.p, o->t->out.p + z, n - z); o->t->out.n = n - z; }
    if (z || o->roff) os_quickack(o->fd); /* the answer's first segment is ACKed at once (os_quickack) */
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
    if (o->st == 4) { u8 b[1500]; int r = 0; ssize_t n; while (!r && (n = recv(o->fd, b, sizeof b, 0)) > 0) r = dns_answer(o, b, n);
        if (!r) return; ev_del(cl_ep, o->fd); close(o->fd); o->fd = -1; if (r == 4 || !out_connect(o)) out_finish(o, r == 4 ? 4 : 1, 0); return; }
    if (o->st == 3) { /* idle in the pool: the server closed it or sent something unasked */
        Endp *e = o->e; for (int i = 0; i < e->nidle; i++) if (e->idle[i] == o) { e->idle[i] = e->idle[--e->nidle]; break; } out_close(o); return; }
    if (o->st == 0) { int err = 0; socklen_t l = sizeof err; getsockopt(o->fd, SOL_SOCKET, SO_ERROR, &err, &l);
        if (err || ((ev & EV_HUP) && !(ev & EV_OUTB))) { out_finish(o, 1, 0); return; }
        if (!(ev & EV_OUTB)) return;
        if (o->e->tls) { o->t = tls_new(o->e->host); o->st = 1; } else o->st = 2; }
    if (o->st == 1 && o->t->st == 3) { tls_send(o->t, o->req.p, o->req.n); o->queued = 1; o->st = 2; }
    if (out_flush(o)) { out_finish(o, o->sent ? 3 : 1, 0); return; }
    if (ev & (EV_IN | EV_HUP)) {
        u8 b[65536]; int eof = 0; os_quickack(o->fd);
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

/* ---- backups to S3 (`pure backup ship DIR URL`, `pure backup fetch URL DIR`; docs/backup.md)
 * URL: https://BUCKET.s3.REGION.amazonaws.com/PREFIX.  Files are immutable once written, so shipping is upload-only:
 * every file the bucket lacks, oldest first, so a base always lands before the incrementals on top of it.  Each
 * upload carries x-amz-checksum-sha256, so S3 refuses a damaged transfer; restore re-verifies the BLAKE3 frames. */
static int s3_call(Endp *e, const char *method, const char *path, const char *query, Hdr *h, int nh, const u8 *body, size_t bn, Resp *r, Buf *raw) {
    for (int a = 0;; a++) { Buf rq = { 0 }; build_req(e, method, (const u8 *)path, strlen(path), (const u8 *)query, strlen(query), h, nh, body, bn, &rq);
        int tr = sync_call(e, method, &rq, 120000, r, raw); free(rq.p);
        int again = (tr == 1 || (!tr && (r->status == 500 || r->status == 503 || r->status == 429)) || ((tr == 2 || tr == 3) && strcmp(method, "POST")));
        if (!again || a == 4) return tr; /* every call here is idempotent: a PUT of the same immutable bytes, a GET, a list */
        free(r->body.p); r->body = (Buf){ 0 }; sleep(1 << a); }
}
static void s3_endpoint(const char *url, Endp *e, char *prefix, size_t pn) {
    char path[1024]; memset(e, 0, sizeof *e); strcpy(e->name, "backup"); parse_url(url, e, path, sizeof path);
    const char *h = strstr(e->host, ".s3."), *region = getenv("AWS_REGION");
    char rg[32] = "us-east-1"; if (region) snprintf(rg, sizeof rg, "%s", region); else if (h) { const char *s = h + 4, *d = strchr(s, '.'); if (d && d - s < 32 && strncmp(s, "amazonaws", 9)) { memcpy(rg, s, d - s); rg[d - s] = 0; } }
    char spec[80]; snprintf(spec, sizeof spec, "aws4:%s:s3", rg); endpoint_sign(e, spec);
    const char *p = path; while (*p == '/') p++; snprintf(prefix, pn, "%s", p); size_t l = strlen(prefix); while (l && prefix[l - 1] == '/') prefix[--l] = 0;
}
typedef struct { char *name; u64 size; } S3Obj;
static int s3_list(Endp *e, const char *prefix, const char *after, S3Obj **objs) { /* objects under PREFIX/ (ListObjectsV2, every page), from the name AFTER (0: all), in name order; -1 on failure */
    int n = 0, cap = 0; char tok[1024] = ""; *objs = 0;
    for (;;) { Buf q = { 0 }; char pf[1100]; snprintf(pf, sizeof pf, "%s%s", prefix, *prefix ? "/" : "");
        if (tok[0]) { bput(&q, "continuation-token=", 19); uri_enc(&q, (u8 *)tok, strlen(tok), 0); bput(&q, "&", 1); }
        bput(&q, "list-type=2&prefix=", 19); uri_enc(&q, (u8 *)pf, strlen(pf), 0);
        if (after && !tok[0]) { bput(&q, "&start-after=", 13); uri_enc(&q, (u8 *)pf, strlen(pf), 0); uri_enc(&q, (u8 *)after, strlen(after), 0); }
        Resp r = { 0 }; Buf raw = { 0 }; int tr = s3_call(e, "GET", "/", q.p, 0, 0, (u8 *)"", 0, &r, &raw); free(q.p);
        if (tr || r.status != 200) { fprintf(stderr, "list %s: transport %d, status %d\n", prefix, tr, r.status); free(raw.p); free(r.body.p); return -1; }
        bput(&r.body, "", 0); char *s = r.body.p;
        for (char *k = s; (k = strstr(k, "<Key>"));) { k += 5; char *z = strstr(k, "</Key>"); if (!z) break; const char *b = k + strlen(pf); char *x = strstr(z, "<Key>"), *sz = strstr(z, "<Size>"); if (sz && x && sz > x) sz = 0;
            if ((size_t)(z - k) > strlen(pf) && !memchr(b, '/', z - b)) { if (n == cap) *objs = realloc(*objs, (cap = cap ? cap * 2 : 64) * sizeof(S3Obj)); (*objs)[n++] = (S3Obj){ strndup(b, z - b), sz ? strtoull(sz + 6, 0, 10) : 0 }; } k = z; }
        char *t = strstr(s, "<NextContinuationToken>"); int more = strstr(s, "<IsTruncated>true</IsTruncated>") != 0; tok[0] = 0;
        if (more && t) { t += 23; char *z = strstr(t, "</"); if (z && z - t < (long)sizeof tok) { memcpy(tok, t, z - t); tok[z - t] = 0; } }
        free(raw.p); free(r.body.p); if (!more || !tok[0]) return n; }
}
/* A file moves in parts of S3_PART, so memory stays at a part or two whatever the file's size, and a retry repeats one part.
 * $PURE_S3_PART (tests): the part's size; S3 itself wants at least 5 MB for every part but the last, and at most 10,000 parts. */
static u64 s3_part(u64 n) { const char *v = getenv("PURE_S3_PART"); u64 p = v ? strtoull(v, 0, 10) : 16u << 20; if (!p) p = 16u << 20; while (n / p >= 10000) p *= 2; return p; }
static void s3_key(Buf *kb, const char *prefix, const char *name) { char key[2200]; bput(kb, "/", 1); snprintf(key, sizeof key, "%s%s%s", prefix, *prefix ? "/" : "", name); uri_enc(kb, (u8 *)key, strlen(key), 1); }
static int s3_put(Endp *e, const char *path, const char *query, const u8 *d, size_t n, Resp *r, Buf *raw) { /* the checksum makes S3 refuse a damaged transfer */
    u8 h[32]; sha256(d, n, h); static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"; char c64[48]; int o = 0;
    for (int k = 0; k < 33; k += 3) { u32 w = h[k] << 16 | (k + 1 < 32 ? h[k + 1] << 8 : 0) | (k + 2 < 32 ? h[k + 2] : 0); c64[o++] = b64[w >> 18 & 63]; c64[o++] = b64[w >> 12 & 63]; c64[o++] = k + 1 < 32 ? b64[w >> 6 & 63] : '='; c64[o++] = k + 2 < 32 ? b64[w & 63] : '='; }
    c64[o] = 0; Hdr hd[2] = { { "content-type", 12, (u8 *)"application/octet-stream", 24 }, { "x-amz-checksum-sha256", 21, (u8 *)c64, 44 } };
    return s3_call(e, "PUT", path, query, *query ? hd + 1 : hd, *query ? 1 : 2, d, n, r, raw);
}
/* one file to PATH: a PUT, or a multipart upload that S3 shows as an object only once it is complete */
static int s3_upload(Endp *e, const char *path, const char *name, int fd, u64 n) {
    u64 P = s3_part(n); u8 *d = xmalloc(n < P ? n + 1 : P); Buf raw = { 0 }, done = { 0 }; Resp r = { 0 }; char id[1024] = "", q[3400]; int ok = 0, tr = 0;
    if (n > P) { Hdr hd[2] = { { "content-type", 12, (u8 *)"application/octet-stream", 24 }, { "x-amz-checksum-algorithm", 24, (u8 *)"SHA256", 6 } };
        tr = s3_call(e, "POST", path, "uploads=", hd, 2, (u8 *)"", 0, &r, &raw); if (tr || r.status != 200) goto out;
        bput(&r.body, "", 0); char *a = strstr(r.body.p, "<UploadId>"), *z = a ? strstr(a, "</UploadId>") : 0; if (!z || z - a - 10 >= (long)sizeof id) goto out; memcpy(id, a + 10, z - a - 10); id[z - a - 10] = 0;
        bprintf(&done, "<CompleteMultipartUpload xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\">"); }
    for (u64 at = 0, k = 1; at < n || !n; at += P, k++) { size_t m = n - at < P ? n - at : P;
        for (size_t g = 0; g < m;) { ssize_t x = pread(fd, d + g, m - g, at + g); if (x <= 0) { fprintf(stderr, "%s: short read\n", name); goto out; } g += x; }
        q[0] = 0; if (id[0]) { Buf u = { 0 }; uri_enc(&u, (u8 *)id, strlen(id), 0); bput(&u, "", 0); snprintf(q, sizeof q, "partNumber=%llu&uploadId=%s", (unsigned long long)k, u.p); free(u.p); }
        free(raw.p); free(r.body.p); raw = (Buf){ 0 }; r = (Resp){ 0 }; tr = s3_put(e, path, q, d, m, &r, &raw); if (tr || r.status != 200) goto out;
        if (id[0]) { const char *v; size_t vn; u8 h[32]; sha256(d, m, h); if (!hdr_get(r.hdr, r.hl, "etag", &v, &vn)) goto out; const char *cs; size_t cn; int hc = hdr_get(r.hdr, r.hl, "x-amz-checksum-sha256", &cs, &cn);
            bprintf(&done, "<Part>"); if (hc) bprintf(&done, "<ChecksumSHA256>%.*s</ChecksumSHA256>", (int)cn, cs); bprintf(&done, "<ETag>%.*s</ETag><PartNumber>%llu</PartNumber></Part>", (int)vn, v, (unsigned long long)k); }
        if (!n) break; }
    if (id[0]) { bprintf(&done, "</CompleteMultipartUpload>"); Buf u = { 0 }; uri_enc(&u, (u8 *)id, strlen(id), 0); bput(&u, "", 0); snprintf(q, sizeof q, "uploadId=%s", u.p); free(u.p); Hdr hd = { "content-type", 12, (u8 *)"application/xml", 15 };
        free(raw.p); free(r.body.p); raw = (Buf){ 0 }; r = (Resp){ 0 }; tr = s3_call(e, "POST", path, q, &hd, 1, (u8 *)done.p, done.n, &r, &raw); bput(&r.body, "", 0);
        if (tr || r.status != 200 || !strstr(r.body.p, "<CompleteMultipartUploadResult")) goto out; } /* S3 may answer 200 with an error in the body */
    ok = 1;
out: if (!ok) fprintf(stderr, "upload %s: transport %d, status %d %.*s\n", name, tr, r.status, (int)(r.body.n < 300 ? r.body.n : 300), r.body.p ? r.body.p : "");
    free(d); free(raw.p); free(r.body.p); free(done.p); return ok;
}
static int bk_ship(const char *dir, const char *url) {
    Endp e; char prefix[1024]; s3_endpoint(url, &e, prefix, sizeof prefix); BkFile *fl; int nf = bk_list(dir, &fl); S3Obj *have; char from[32] = "";
    if (nf) snprintf(from, sizeof from, "%.21s", fl[0].name); /* "SEQ.": nothing older than what is here needs listing, however much the bucket keeps */
    int nh = nf ? s3_list(&e, prefix, from, &have) : 0;
    if (nh < 0) return 1; int up = 0, bad = 0; u64 bytes = 0; double t0 = now();
    for (int i = 0; i < nf; i++) { int there = 0; for (int j = 0; j < nh && !there; j++) there = !strcmp(have[j].name, fl[i].name); if (there) continue;
        char p[4200]; snprintf(p, sizeof p, "%s/%s", dir, fl[i].name); int fd = open(p, O_RDONLY); struct stat st; if (fd < 0 || fstat(fd, &st)) { if (fd >= 0) close(fd); bad++; continue; }
        Buf kb = { 0 }; s3_key(&kb, prefix, fl[i].name); int ok = s3_upload(&e, kb.p, fl[i].name, fd, st.st_size); close(fd); free(kb.p);
        if (!ok) { bad++; break; } /* stop: later files depend on this one */
        up++; bytes += st.st_size; }
    printf("shipped %d of %d files (%llu bytes) to %s in %.2f s; %d already there%s\n", up, nf, (unsigned long long)bytes, url, now() - t0, nf - up - bad, bad ? "; FAILED" : "");
    return bad != 0;
}
/* What restoring needs: the newest full at or below TO and every incremental after it up to TO (ALL: every file).  The parts of
 * all files are one list of work for FETCHERS processes, each with its own connections, so neither one big file nor a day of
 * small ones waits for the rest. */
enum { FETCHERS = 16 };
static int bk_fetch(const char *url, const char *dir, u64 to, int all) {
    Endp e; char prefix[1024]; s3_endpoint(url, &e, prefix, sizeof prefix); S3Obj *o; int no = s3_list(&e, prefix, 0, &o), n = 0, lo = 0; if (no < 0) return 1; double t0 = now();
    for (int i = 0; i < no; i++) { unsigned long long s; char k[8]; int len; if (sscanf(o[i].name, "%20llu.%4[a-z].pbk%n", &s, k, &len) != 2 || o[i].name[len] || (!all && s > to)) continue; if (!all && !strcmp(k, "full")) lo = n; o[n++] = o[i]; }
    typedef struct { int f; u64 at, n; } Unit; Unit *w = 0; int nw = 0, cap = 0, files = 0; u64 bytes = 0; mkdir(dir, 0755); char p[4200], tmp[4300];
    for (int i = lo; i < n; i++) { snprintf(p, sizeof p, "%s/%s", dir, o[i].name); if (!access(p, F_OK)) { o[i].size = 0; continue; }
        snprintf(tmp, sizeof tmp, "%s.part", p); int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600); if (fd < 0 || ftruncate(fd, o[i].size)) die("cannot write %s", tmp); close(fd); files++; bytes += o[i].size; u64 P = s3_part(o[i].size);
        for (u64 at = 0; at < o[i].size; at += P) { if (nw == cap) w = realloc(w, (cap = cap ? cap * 2 : 256) * sizeof *w); w[nw++] = (Unit){ i, at, o[i].size - at < P ? o[i].size - at : P }; } }
    int bad = 0, np = nw < FETCHERS ? nw : FETCHERS; int *next = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0); if (next == MAP_FAILED) die("mmap");
    if (np) { aws_creds(); if (e.tls) cl_ca_load(); if (!e.resolved) ep_resolve(&e); } fflush(0);
    for (int c = 0; c < np; c++) if (!fork()) { int fail = 0;
        for (int k; !fail && (k = __atomic_fetch_add(next, 1, __ATOMIC_RELAXED)) < nw;) { Unit *u = w + k; S3Obj *x = o + u->f; char rg[64]; Buf kb = { 0 }, raw = { 0 }; Resp r = { 0 }; s3_key(&kb, prefix, x->name);
            Hdr hd = { "range", 5, (u8 *)rg, snprintf(rg, sizeof rg, "bytes=%llu-%llu", (unsigned long long)u->at, (unsigned long long)(u->at + u->n - 1)) };
            int tr = s3_call(&e, "GET", kb.p, "", &hd, 1, (u8 *)"", 0, &r, &raw); snprintf(tmp, sizeof tmp, "%s/%s.part", dir, x->name);
            if (tr || r.status != 206 || r.body.n != u->n) { fprintf(stderr, "download %s at %llu: transport %d, status %d, %zu of %llu bytes\n", x->name, (unsigned long long)u->at, tr, r.status, r.body.n, (unsigned long long)u->n); fail = 1; }
            else { int fd = open(tmp, O_WRONLY); for (size_t g = 0; !fail && g < u->n;) { ssize_t m = fd < 0 ? -1 : pwrite(fd, r.body.p + g, u->n - g, u->at + g); if (m <= 0) { fprintf(stderr, "cannot write %s\n", tmp); fail = 1; } else g += m; } if (fd >= 0) close(fd); }
            free(kb.p); free(raw.p); free(r.body.p); }
        _exit(fail); }
    for (int st; wait(&st) > 0;) bad += !WIFEXITED(st) || WEXITSTATUS(st);
    for (int i = lo; i < n; i++) if (o[i].size) { snprintf(p, sizeof p, "%s/%s", dir, o[i].name); snprintf(tmp, sizeof tmp, "%s.part", p); if (bad ? unlink(tmp) : rename(tmp, p)) bad++; }
    printf("fetched %d of %d files (%llu bytes) from %s into %s in %.2f s%s\n", bad ? 0 : files, n - lo, (unsigned long long)bytes, url, dir, now() - t0, bad ? "; FAILED" : ""); return bad != 0;
}
