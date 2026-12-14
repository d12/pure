/* ------------------------------------------------------------ TLS over the vetted library (docs/foreign.md)
 * The same sans-I/O interface src/client.c drives (tls_new, tls_feed, tls_send, tls_close, tls_free; t->out holds
 * bytes to write, t->app decrypted data, t->st the state), served by AWS-LC's libssl over two memory BIOs.  Policy:
 * TLS 1.3, or TLS 1.2 with ECDHE and an AEAD only (forward secrecy, no CBC, no RSA key exchange); the server chain
 * verified to the PEM trust store, the host name checked (no partial wildcards), SNI and ALPN http/1.1 as before.
 * PURE_CRYPTO=own runs src/tls.c's in-tree engine behind the same interface (the old behaviour, TLS 1.3 only). */
#ifdef PURE_OWN_CRYPTO
typedef OwnTls Tls;
#define tls_load_ca own_tls_load_ca
#define tls_new own_tls_new
#define tls_feed own_tls_feed
#define tls_send own_tls_send
#define tls_close own_tls_close
#define tls_free own_tls_free
#else
typedef struct { char host[256]; int st; const char *err; Buf app, out; SSL *ssl; BIO *rb, *wb; OwnTls *own; char why[160]; } Tls;
static SSL_CTX *fx_ctx;
static int tls_load_ca(const char *path) { /* how many certificates the trust store holds */
    if (fxm() == 1) return own_tls_load_ca(path);
    if (fx_ctx) SSL_CTX_free(fx_ctx); fx_ctx = SSL_CTX_new(TLS_method()); if (!fx_ctx) fx_broke("TLS", "no context");
    SSL_CTX_set_min_proto_version(fx_ctx, TLS1_2_VERSION); SSL_CTX_set_max_proto_version(fx_ctx, TLS1_3_VERSION);
    if (!SSL_CTX_set_strict_cipher_list(fx_ctx, "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-RSA-AES256-GCM-SHA384:ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305"))
        fx_broke("TLS", "refused the cipher list");
    SSL_CTX_set_verify(fx_ctx, SSL_VERIFY_PEER, NULL); SSL_CTX_set_alpn_protos(fx_ctx, (const u8 *)"\x08http/1.1", 9);
    if (!SSL_CTX_load_verify_locations(fx_ctx, path, NULL)) { ERR_clear_error(); return 0; }
    return (int)sk_X509_OBJECT_num(X509_STORE_get0_objects(SSL_CTX_get_cert_store(fx_ctx)));
}
static void fx_own_sync(Tls *t) { /* the in-tree engine's buffers into ours */
    OwnTls *o = t->own; if (o->out.n) { bput(&t->out, o->out.p, o->out.n); o->out.n = 0; } if (o->app.n) { bput(&t->app, o->app.p, o->app.n); o->app.n = 0; }
    t->st = o->st; t->err = o->err;
}
static int fx_tls_fail(Tls *t, const char *e) { if (t->st != -1) t->err = e; t->st = -1; return -1; }
static void fx_drain(Tls *t) { u8 b[16384]; int n; while ((n = BIO_read(t->wb, b, sizeof b)) > 0) bput(&t->out, b, n); }
static const char *fx_verify_err(long v) {
    switch (v) {
    case X509_V_ERR_HOSTNAME_MISMATCH: case X509_V_ERR_IP_ADDRESS_MISMATCH: return "certificate does not name the host";
    case X509_V_ERR_CERT_HAS_EXPIRED: case X509_V_ERR_CERT_NOT_YET_VALID: return "certificate expired or not yet valid";
    case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY: case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT: case X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN:
    case X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT: case X509_V_ERR_UNABLE_TO_VERIFY_LEAF_SIGNATURE: return "certificate not signed by a trusted root";
    default: return 0; }
}
static int fx_err(Tls *t, int r, const char *what) { /* 0: wants more input; -1: failed */
    int e = SSL_get_error(t->ssl, r); if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) { ERR_clear_error(); return 0; }
    if (e == SSL_ERROR_ZERO_RETURN) { t->st = 4; return 0; }
    long v = SSL_get_verify_result(t->ssl); const char *ve = v != X509_V_OK ? fx_verify_err(v) : 0;
    if (!ve && v != X509_V_OK) { snprintf(t->why, sizeof t->why, "certificate rejected: %s", X509_verify_cert_error_string(v)); ve = t->why; }
    if (!ve) { unsigned long c = ERR_peek_error(); if (c) { snprintf(t->why, sizeof t->why, "%s: %s", what, ERR_reason_error_string(c)); ve = t->why; } else ve = what; }
    ERR_clear_error(); return fx_tls_fail(t, ve);
}
static int fx_step(Tls *t) {
    if (t->st == 1) { int r = SSL_do_handshake(t->ssl); if (r == 1) t->st = 3; else if (fx_err(t, r, "handshake failed")) { fx_drain(t); return -1; } }
    while (t->st == 3) { u8 b[16384]; int r = SSL_read(t->ssl, b, sizeof b); if (r > 0) { bput(&t->app, b, r); continue; } if (fx_err(t, r, "bad record")) { fx_drain(t); return -1; } break; }
    fx_drain(t); return 0;
}
static int fx_is_ip(const char *h) { struct in6_addr a; return inet_pton(AF_INET, h, &a) == 1 || inet_pton(AF_INET6, h, &a) == 1; }
static Tls *tls_new(const char *host) {
    Tls *t = xcalloc(1, sizeof *t); snprintf(t->host, sizeof t->host, "%s", host); t->st = 1;
    if (fxm() == 1) { t->own = own_tls_new(host); fx_own_sync(t); return t; }
    if (!fx_ctx) fx_broke("TLS", "no trust store loaded");
    t->ssl = SSL_new(fx_ctx); t->rb = BIO_new(BIO_s_mem()); t->wb = BIO_new(BIO_s_mem()); if (!t->ssl || !t->rb || !t->wb) fx_broke("TLS", "out of memory");
    BIO_set_mem_eof_return(t->rb, -1); SSL_set_bio(t->ssl, t->rb, t->wb); SSL_set_connect_state(t->ssl);
    X509_VERIFY_PARAM *vp = SSL_get0_param(t->ssl); X509_VERIFY_PARAM_set_hostflags(vp, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
    if (fx_is_ip(host)) X509_VERIFY_PARAM_set1_ip_asc(vp, host); else { SSL_set_tlsext_host_name(t->ssl, host); X509_VERIFY_PARAM_set1_host(vp, host, strlen(host)); }
    fx_step(t); return t;
}
/* bytes from the socket; -1 on a failed handshake or a bad record (t->err says why) */
static int tls_feed(Tls *t, const u8 *p, size_t n) {
    if (t->st < 0) return -1;
    if (t->own) { int r = own_tls_feed(t->own, p, n); fx_own_sync(t); return r; }
    if (n && BIO_write(t->rb, p, (int)n) != (int)n) fx_broke("TLS", "memory BIO refused bytes"); return fx_step(t);
}
static void tls_send(Tls *t, const void *p, size_t n) {
    if (t->own) { own_tls_send(t->own, p, n); fx_own_sync(t); return; }
    if (t->st != 3) return; const u8 *q = p;
    while (n) { int k = n > (1 << 30) ? 1 << 30 : (int)n, r = SSL_write(t->ssl, q, k); if (r <= 0) { fx_err(t, r, "write failed"); break; } q += r; n -= r; }
    fx_drain(t);
}
static void tls_close(Tls *t) {
    if (t->own) { own_tls_close(t->own); fx_own_sync(t); return; }
    if (t->st == 3) { SSL_shutdown(t->ssl); ERR_clear_error(); fx_drain(t); }
}
static void tls_free(Tls *t) { if (!t) return; if (t->own) own_tls_free(t->own); if (t->ssl) SSL_free(t->ssl); free(t->app.p); free(t->out.p); free(t); }
#endif
/* ---- TLS for the database's own connections (src/dbnet.c, docs/db-server.md).  Both ends are Pure, so the policy
 * is the narrowest: TLS 1.3 only, the server's chain verified to the --tls-ca store and its name (or IP) checked, no
 * session tickets (a ticket arriving on an idle connection would look like the server talking out of turn).  Sockets
 * are driven directly (SSL_set_fd): blocking on the clients, non-blocking on the server's event loop. */
#ifndef PURE_OWN_CRYPTO
static SSL_CTX *fx_dbs_ctx, *fx_dbc_ctx;
static SSL_CTX *fx_db_ctx(void) { SSL_CTX *c = SSL_CTX_new(TLS_method()); if (!c) fx_broke("TLS", "no context");
    SSL_CTX_set_min_proto_version(c, TLS1_3_VERSION); SSL_CTX_set_max_proto_version(c, TLS1_3_VERSION); SSL_CTX_set_options(c, SSL_OP_NO_TICKET); return c; }
static const char *dbtls_server(const char *cert, const char *key) {
    fx_dbs_ctx = fx_db_ctx(); SSL_CTX_set_session_cache_mode(fx_dbs_ctx, SSL_SESS_CACHE_OFF);
    if (SSL_CTX_use_certificate_chain_file(fx_dbs_ctx, cert) != 1) { ERR_clear_error(); return "cannot read the certificate chain"; }
    if (SSL_CTX_use_PrivateKey_file(fx_dbs_ctx, key, SSL_FILETYPE_PEM) != 1) { ERR_clear_error(); return "cannot read the private key"; }
    if (SSL_CTX_check_private_key(fx_dbs_ctx) != 1) { ERR_clear_error(); return "the key does not match the certificate"; }
    return 0;
}
static const char *dbtls_client(const char *ca) {
    fx_dbc_ctx = fx_db_ctx(); SSL_CTX_set_verify(fx_dbc_ctx, SSL_VERIFY_PEER, NULL);
    if (!SSL_CTX_load_verify_locations(fx_dbc_ctx, ca, NULL)) { ERR_clear_error(); return "cannot read the trust store"; }
    return 0;
}
static int dbtls_on_server(void) { return fx_dbs_ctx != 0; }
static int dbtls_on_client(void) { return fx_dbc_ctx != 0; }
static void *dbtls_accept(int fd) { SSL *s = SSL_new(fx_dbs_ctx); if (!s || !SSL_set_fd(s, fd)) fx_broke("TLS", "out of memory"); SSL_set_accept_state(s); return s; }
static void *dbtls_connect(int fd, const char *host, char *err, size_t en) { /* blocking: the handshake and the server's chain and name */
    SSL *s = SSL_new(fx_dbc_ctx); if (!s || !SSL_set_fd(s, fd)) fx_broke("TLS", "out of memory");
    X509_VERIFY_PARAM *vp = SSL_get0_param(s); X509_VERIFY_PARAM_set_hostflags(vp, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
    if (fx_is_ip(host)) X509_VERIFY_PARAM_set1_ip_asc(vp, host); else { SSL_set_tlsext_host_name(s, host); X509_VERIFY_PARAM_set1_host(vp, host, strlen(host)); }
    if (SSL_connect(s) == 1) return s;
    long v = SSL_get_verify_result(s); if (v == X509_V_ERR_INVALID_CALL) v = X509_V_OK; /* never verified: the peer is not TLS */ const char *ve = v != X509_V_OK ? fx_verify_err(v) : 0; unsigned long c = ERR_peek_error();
    snprintf(err, en, "TLS: %s", ve ? ve : v != X509_V_OK ? X509_verify_cert_error_string(v) : "handshake failed (does the server have --tls-cert?)"); (void)c;
    ERR_clear_error(); SSL_free(s); return 0;
}
/* the same checks, without blocking: the handshake goes on inside dbtls_io as the event loop reads and writes */
static void *dbtls_connect_nb(int fd, const char *host) {
    SSL *s = SSL_new(fx_dbc_ctx); if (!s || !SSL_set_fd(s, fd)) fx_broke("TLS", "out of memory");
    X509_VERIFY_PARAM *vp = SSL_get0_param(s); X509_VERIFY_PARAM_set_hostflags(vp, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
    if (fx_is_ip(host)) X509_VERIFY_PARAM_set1_ip_asc(vp, host); else { SSL_set_tlsext_host_name(s, host); X509_VERIFY_PARAM_set1_host(vp, host, strlen(host)); }
    SSL_set_connect_state(s); return s;
}
static void dbtls_kick(void *s) { SSL_do_handshake(s); ERR_clear_error(); }
/* read(2)/write(2) semantics: > 0 bytes, 0 closed, -1 with errno (EAGAIN: try again; *rd set when it waits to read) */
static int dbtls_io(void *s, void *p, int n, int wr, int *rd) {
    int r = wr ? SSL_write(s, p, n) : SSL_read(s, p, n); if (r > 0) return r; int e = SSL_get_error(s, r); ERR_clear_error();
    if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) { if (rd) *rd = e == SSL_ERROR_WANT_READ; errno = EAGAIN; return -1; }
    if (e == SSL_ERROR_ZERO_RETURN) return 0; if (e == SSL_ERROR_SYSCALL && errno == EINTR) return -1; errno = EIO; return -1;
}
static int dbtls_pending(void *s) { return SSL_pending(s) > 0; }
static void dbtls_free(void *s) { SSL_free(s); }
#else
static const char *dbtls_server(const char *c, const char *k) { (void)c; (void)k; return "TLS needs AWS-LC (this build has -DPURE_OWN_CRYPTO)"; }
static const char *dbtls_client(const char *c) { (void)c; return "TLS needs AWS-LC (this build has -DPURE_OWN_CRYPTO)"; }
static int dbtls_on_server(void) { return 0; } static int dbtls_on_client(void) { return 0; }
static void *dbtls_accept(int fd) { (void)fd; return 0; } static void *dbtls_connect_nb(int fd, const char *h) { (void)fd; (void)h; return 0; } static void dbtls_kick(void *s) { (void)s; } static void *dbtls_connect(int fd, const char *h, char *e, size_t n) { (void)fd; (void)h; (void)e; (void)n; return 0; }
static int dbtls_io(void *s, void *p, int n, int wr, int *rd) { (void)s; (void)p; (void)n; (void)wr; (void)rd; errno = EIO; return -1; }
static int dbtls_pending(void *s) { (void)s; return 0; } static void dbtls_free(void *s) { (void)s; }
#endif
