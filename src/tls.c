/* ------------------------------------------------------------ TLS 1.3 client (RFC 8446), in-tree
 * Only what outgoing calls to services like S3 and Google APIs need, and nothing a server can steer
 * into a weaker mode: TLS 1.3 only, TLS_AES_128_GCM_SHA256 (the suite every TLS 1.3 server must
 * offer), X25519 key exchange, server certificates signed with RSA (PKCS#1 v1.5 or PSS) or ECDSA on
 * P-256/P-384, verified to a PEM trust store (default: the system bundle), with the host name
 * checked against subjectAltName and every certificate's validity checked against the clock.
 * No resumption, 0-RTT, client certificates or renegotiation.  A HelloRetryRequest (a server that
 * wants another group) fails the handshake: nothing has been sent, so the call reports transport 1.
 *
 * The engine does no I/O ("sans-I/O"): tls_feed takes bytes read from the socket, t->out holds bytes
 * to write, t->app collects decrypted application data.  The same engine therefore serves the
 * non-blocking epoll client in src/client.c and the blocking one used by `pure backup` (src/s3.c). */
typedef struct { const u8 *p; size_t n; } Der;
static int der_next(Der *in, int *tag, Der *v) { /* one TLV from the front of in; 0 if malformed */
    if (in->n < 2) return 0; *tag = in->p[0]; size_t l = in->p[1], h = 2;
    if (l & 0x80) { int k = l & 0x7f; if (k < 1 || k > 3 || in->n < 2 + (size_t)k) return 0; l = 0; for (int i = 0; i < k; i++) l = l << 8 | in->p[2 + i]; h += k; }
    if (in->n - h < l) return 0; v->p = in->p + h; v->n = l; in->p += h + l; in->n -= h + l; return 1;
}
static int der_want(Der *in, int tag, Der *v) { int t; return der_next(in, &t, v) && t == tag; }
static int oid_is(Der o, const char *hex) { size_t n = strlen(hex) / 2; u8 b[32]; unhex(b, hex, n); return o.n == n && !memcmp(o.p, b, n); }
#define OID_RSA      "2a864886f70d010101"
#define OID_RSA256   "2a864886f70d01010b"
#define OID_RSA384   "2a864886f70d01010c"
#define OID_RSA512   "2a864886f70d01010d"
#define OID_RSAPSS   "2a864886f70d01010a"
#define OID_EC       "2a8648ce3d0201"
#define OID_ECDSA256 "2a8648ce3d040302"
#define OID_ECDSA384 "2a8648ce3d040303"
#define OID_P256     "2a8648ce3d030107"
#define OID_P384     "2b81040022"
#define OID_SAN      "551d11"
#define OID_BASIC    "551d13"
/* a public key: RSA (n, e) or an EC point on curve 0 (P-256) or 1 (P-384) */
typedef struct { int kind, curve; Der n, e, pt; } PubKey; /* kind 1 RSA, 2 EC */
typedef struct { Der tbs, issuer, subject, san, sigalg, sig; PubKey key; i64 nb, na; int ca; } Cert;
static i64 der_time(Der t, int tag) { /* UTCTime YYMMDDHHMMSSZ or GeneralizedTime YYYYMMDDHHMMSSZ, to unix seconds */
    const u8 *p = t.p; int i = 0, y; if (tag == 0x17) { if (t.n != 13) return -1; y = (p[0] - '0') * 10 + p[1] - '0'; y += y < 50 ? 2000 : 1900; i = 2; }
    else { if (t.n != 15) return -1; y = 0; for (; i < 4; i++) y = y * 10 + p[i] - '0'; }
    int f[5]; for (int k = 0; k < 5; k++, i += 2) f[k] = (p[i] - '0') * 10 + p[i + 1] - '0';
    int m = f[0], d = f[1]; i64 yy = y - (m <= 2), era = yy / 400, yoe = yy - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (era * 146097 + doe - 719468) * 86400 + f[2] * 3600 + f[3] * 60 + f[4];
}
static int spki_parse(Der spki, PubKey *k) {
    Der alg, bits, oid, par; if (!der_want(&spki, 0x30, &alg) || !der_want(&spki, 0x03, &bits) || !bits.n || bits.p[0]) return 0; bits.p++; bits.n--;
    if (!der_want(&alg, 0x06, &oid)) return 0;
    if (oid_is(oid, OID_RSA)) { Der seq, rk = bits; if (!der_want(&rk, 0x30, &seq) || !der_want(&seq, 0x02, &k->n) || !der_want(&seq, 0x02, &k->e)) return 0; k->kind = 1; return 1; }
    if (oid_is(oid, OID_EC) && der_want(&alg, 0x06, &par)) { k->kind = 2; k->pt = bits; k->curve = oid_is(par, OID_P256) ? 0 : oid_is(par, OID_P384) ? 1 : -1; return k->curve >= 0; }
    return 0;
}
static int cert_parse(const u8 *p, size_t n, Cert *c) {
    memset(c, 0, sizeof *c); Der in = { p, n }, cert, tbs, x, alg; int tag;
    if (!der_want(&in, 0x30, &cert)) return 0; Der whole = cert;
    if (cert.n < 4) return 0; { Der t = cert; const u8 *s = t.p; if (!der_want(&t, 0x30, &tbs)) return 0; c->tbs.p = s; c->tbs.n = t.p - s; } /* tbs with its header: what the issuer signed */
    cert.p += c->tbs.n; cert.n -= c->tbs.n;
    if (!der_want(&cert, 0x30, &alg) || !der_want(&alg, 0x06, &c->sigalg) || !der_want(&cert, 0x03, &c->sig) || !c->sig.n || c->sig.p[0]) return 0; c->sig.p++; c->sig.n--; (void)whole;
    if (!der_next(&tbs, &tag, &x)) return 0; if (tag == 0xa0 && !der_next(&tbs, &tag, &x)) return 0; /* version, serial */
    if (!der_want(&tbs, 0x30, &x)) return 0; /* signature algorithm (repeated) */
    { const u8 *s = tbs.p; if (!der_want(&tbs, 0x30, &x)) return 0; c->issuer.p = s; c->issuer.n = tbs.p - s; }
    Der val, t1, t2; int g1, g2; if (!der_want(&tbs, 0x30, &val) || !der_next(&val, &g1, &t1) || !der_next(&val, &g2, &t2)) return 0;
    c->nb = der_time(t1, g1); c->na = der_time(t2, g2);
    { const u8 *s = tbs.p; if (!der_want(&tbs, 0x30, &x)) return 0; c->subject.p = s; c->subject.n = tbs.p - s; }
    Der spki; if (!der_want(&tbs, 0x30, &spki) || !spki_parse(spki, &c->key)) { if (c->key.kind == 0) c->key.kind = -1; }
    while (tbs.n) { if (!der_next(&tbs, &tag, &x)) return 0; if (tag != 0xa3) continue;
        Der exts, e; if (!der_want(&x, 0x30, &exts)) return 0;
        while (exts.n) { if (!der_want(&exts, 0x30, &e)) return 0; Der oid, v; if (!der_want(&e, 0x06, &oid) || !der_next(&e, &tag, &v)) return 0;
            if (tag == 0x01 && !der_next(&e, &tag, &v)) return 0; if (tag != 0x04) return 0; /* critical flag, then the value */
            if (oid_is(oid, OID_SAN)) { Der s = v; if (!der_want(&s, 0x30, &c->san)) return 0; }
            else if (oid_is(oid, OID_BASIC)) { Der s = v, b, f; if (der_want(&s, 0x30, &b) && der_next(&b, &tag, &f) && tag == 0x01 && f.n == 1 && f.p[0]) c->ca = 1; } } }
    return 1;
}
/* does the signature on c verify with key k?  hash and padding from c's signature algorithm */
static int cert_sig_ok(const Cert *c, const PubKey *k) {
    int hl = oid_is(c->sigalg, OID_RSA256) || oid_is(c->sigalg, OID_ECDSA256) ? 32 : oid_is(c->sigalg, OID_RSA384) || oid_is(c->sigalg, OID_ECDSA384) ? 48 : oid_is(c->sigalg, OID_RSA512) ? 64 : 0;
    if (!hl) return 0; u8 h[64]; hash_n(hl, c->tbs.p, c->tbs.n, h);
    if (k->kind == 1 && (oid_is(c->sigalg, OID_RSA256) || oid_is(c->sigalg, OID_RSA384) || oid_is(c->sigalg, OID_RSA512))) return rsa_pkcs1_verify(k->n.p, k->n.n, k->e.p, k->e.n, hl, h, c->sig.p, c->sig.n);
    if (k->kind == 2 && (oid_is(c->sigalg, OID_ECDSA256) || oid_is(c->sigalg, OID_ECDSA384))) {
        Der s = c->sig, seq, r, ss; if (!der_want(&s, 0x30, &seq) || !der_want(&seq, 0x02, &r) || !der_want(&seq, 0x02, &ss)) return 0;
        return ecdsa_verify(k->curve, k->pt.p, k->pt.n, h, hl, r.p, r.n, ss.p, ss.n); }
    return 0;
}

/* ---- trust store: PEM certificates, kept as parsed DER */
typedef struct { u8 *der; size_t n; Cert c; } Anchor;
static Anchor *anchors; static int nanchors; static char tls_ca_path[1024];
static size_t b64dec(const char *s, size_t n, u8 *o) {
    size_t k = 0; u32 acc = 0; int bits = 0;
    for (size_t i = 0; i < n; i++) { int c = s[i], v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1;
        if (v < 0) continue; acc = acc << 6 | v; bits += 6; if (bits >= 8) { bits -= 8; o[k++] = acc >> bits; } }
    return k;
}
static int tls_load_ca(const char *path) { /* returns how many certificates were loaded */
    FILE *f = fopen(path, "rb"); if (!f) return 0; fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *s = xmalloc(n + 1); if (fread(s, 1, n, f) != (size_t)n) n = 0; s[n] = 0; fclose(f);
    for (char *p = s; (p = strstr(p, "-----BEGIN CERTIFICATE-----"));) { p += 27; char *e = strstr(p, "-----END CERTIFICATE-----"); if (!e) break;
        u8 *d = xmalloc(e - p); size_t dn = b64dec(p, e - p, d); Cert c;
        if (cert_parse(d, dn, &c) && c.key.kind > 0) { anchors = realloc(anchors, (nanchors + 1) * sizeof *anchors); anchors[nanchors++] = (Anchor){ d, dn, c }; } else free(d);
        p = e; }
    free(s); snprintf(tls_ca_path, sizeof tls_ca_path, "%s", path); return nanchors;
}
static int host_match(const char *host, const u8 *pat, size_t pn) { /* case-insensitive; "*." matches exactly one leftmost label */
    size_t hn = strlen(host);
    if (pn > 2 && pat[0] == '*' && pat[1] == '.') { const char *dot = strchr(host, '.'); if (!dot || dot == host) return 0; host = dot; hn = strlen(dot); pat++; pn--; }
    if (hn != pn) return 0; for (size_t i = 0; i < pn; i++) if (tolower((u8)host[i]) != tolower(pat[i])) return 0; return 1;
}
static int cert_names(const Cert *c, const char *host) {
    Der s = c->san, v; int tag; struct in_addr ip; int isip = inet_pton(AF_INET, host, &ip) == 1;
    while (s.n && der_next(&s, &tag, &v)) { if (tag == 0x82 && !isip && host_match(host, v.p, v.n)) return 1; if (tag == 0x87 && isip && v.n == 4 && !memcmp(v.p, &ip, 4)) return 1; }
    return 0;
}
/* verify a server chain (leaf first) for host at time now; returns 0 or an error */
static const char *chain_verify(Cert *cs, int n, const char *host, i64 now) {
    if (!n) return "no certificate"; if (!cert_names(&cs[0], host)) return "certificate does not name the host";
    for (int i = 0; i < n && i < 10; i++) { Cert *c = &cs[i];
        if (now < c->nb || now > c->na) return i ? "an intermediate certificate is expired or not yet valid" : "certificate expired or not yet valid";
        if (i && !c->ca) return "an intermediate is not a CA";
        for (int a = 0; a < nanchors; a++) if (anchors[a].c.subject.n == c->issuer.n && !memcmp(anchors[a].c.subject.p, c->issuer.p, c->issuer.n) && cert_sig_ok(c, &anchors[a].c.key)) return 0;
        if (i + 1 >= n) break;
        if (cs[i + 1].subject.n != c->issuer.n || memcmp(cs[i + 1].subject.p, c->issuer.p, c->issuer.n)) return "chain out of order";
        if (!cert_sig_ok(c, &cs[i + 1].key)) return "bad certificate signature"; }
    return "certificate not signed by a trusted root";
}

/* ---- the connection */
typedef struct { Gcm g; u8 iv[12]; u64 seq; } Dir;
typedef struct {
    char host[256]; int st; const char *err; /* st: 1 awaiting ServerHello, 2 encrypted handshake, 3 established, 4 closed by close_notify, -1 failed */
    u8 priv[32], hs[32], chs[32], shs[32], cats[32], sats[32]; Sha256 tr; Dir rd, wr; int rd_on;
    Buf in, hsb, app, out; size_t in_off, app_off; /* in: undecoded records; hsb: handshake bytes not yet a whole message */
    Cert chain[10]; int nchain; u8 *certmsg; int verified;
} Tls;
static void dir_set(Dir *d, const u8 *secret) { u8 k[16]; hkdf_label(secret, "key", 0, 0, k, 16); hkdf_label(secret, "iv", 0, 0, d->iv, 12); gcm_init(&d->g, k); d->seq = 0; }
static void nonce(const Dir *d, u8 *n) { memcpy(n, d->iv, 12); for (int i = 0; i < 8; i++) n[4 + i] ^= d->seq >> (56 - 8 * i); }
static void rec_send(Tls *t, int type, const u8 *p, size_t n) { /* encrypted under wr */
    while (n || type != 23) { size_t k = n > 16384 ? 16384 : n; u8 hdr[5] = { 23, 3, 3, (k + 17) >> 8, (u8)(k + 17) }, nn[12], *buf = xmalloc(k + 1 + 16);
        memcpy(buf, p, k); buf[k] = type; u8 *ct = xmalloc(k + 17); nonce(&t->wr, nn); gcm_seal(&t->wr.g, nn, hdr, 5, buf, k + 1, ct); t->wr.seq++;
        bput(&t->out, hdr, 5); bput(&t->out, ct, k + 17); free(buf); free(ct); p += k; n -= k; if (type != 23) break; }
}
static int tls_fail(Tls *t, const char *e) { if (t->st != -1) t->err = e; t->st = -1; return -1; }
static Tls *tls_new(const char *host) {
    Tls *t = xcalloc(1, sizeof *t); snprintf(t->host, sizeof t->host, "%s", host); t->st = 1; sha256_init(&t->tr);
    u8 rnd[32], sid[32], pub[32], nine[32] = { 9 }; rand_bytes(rnd, 32); rand_bytes(sid, 32); rand_bytes(t->priv, 32); x25519(pub, t->priv, nine);
    u8 m[512]; size_t n = 4; size_t hn = strlen(t->host);
#define P8(v) m[n++] = (u8)(v)
#define P16(v) (m[n++] = (u8)((v) >> 8), m[n++] = (u8)(v))
#define PB(p, k) (memcpy(m + n, p, k), n += k)
    P16(0x0303); PB(rnd, 32); P8(32); PB(sid, 32); P16(2); P16(0x1301); P8(1); P8(0);
    size_t el = n; n += 2;
    P16(0); P16(hn + 5); P16(hn + 3); P8(0); P16(hn); PB(t->host, hn);                                  /* server_name */
    P16(10); P16(4); P16(2); P16(0x001d);                                                              /* supported_groups: x25519 */
    static const u16 sa[] = { 0x0403, 0x0503, 0x0804, 0x0805, 0x0806, 0x0401, 0x0501, 0x0601 };    /* signature_algorithms */
    P16(13); P16(2 + 2 * 8); P16(2 * 8); for (int i = 0; i < 8; i++) P16(sa[i]);
    P16(43); P16(3); P8(2); P16(0x0304);                                                               /* supported_versions: 1.3 */
    P16(51); P16(38); P16(36); P16(0x001d); P16(32); PB(pub, 32);                                      /* key_share */
    P16(16); P16(11); P16(9); P8(8); PB("http/1.1", 8);                                                 /* ALPN */
    m[el] = (n - el - 2) >> 8; m[el + 1] = n - el - 2;
    m[0] = 1; m[1] = (n - 4) >> 16; m[2] = (n - 4) >> 8; m[3] = n - 4; sha256_up(&t->tr, m, n);
    u8 hdr[5] = { 22, 3, 1, n >> 8, (u8)n }; bput(&t->out, hdr, 5); bput(&t->out, m, n);
#undef P8
#undef P16
#undef PB
    return t;
}
static void tls_free(Tls *t) { if (!t) return; free(t->in.p); free(t->hsb.p); free(t->app.p); free(t->out.p); free(t->certmsg); free(t); }
static const u8 HRR[32] = { 0xCF,0x21,0xAD,0x74,0xE5,0x9A,0x61,0x11,0xBE,0x1D,0x8C,0x02,0x1E,0x65,0xB8,0x91,0xC2,0xA2,0x11,0x16,0x7A,0xBB,0x8C,0x5E,0x07,0x9E,0x09,0xE2,0xC8,0xA8,0x33,0x9C };
static int on_server_hello(Tls *t, const u8 *b, size_t n) {
    if (n < 2 + 32 + 1) return tls_fail(t, "short ServerHello"); if (!memcmp(b + 2, HRR, 32)) return tls_fail(t, "server asked for another key exchange group (HelloRetryRequest)");
    size_t o = 34, sl = b[o++]; o += sl; if (o + 3 + 2 > n) return tls_fail(t, "short ServerHello");
    if (b[o] != 0x13 || b[o + 1] != 0x01) return tls_fail(t, "server chose another cipher suite"); o += 3;
    size_t el = b[o] << 8 | b[o + 1]; o += 2; if (o + el > n) return tls_fail(t, "short ServerHello");
    const u8 *spub = 0; int v13 = 0;
    for (size_t e = o; e + 4 <= o + el;) { int ty = b[e] << 8 | b[e + 1]; size_t ln = b[e + 2] << 8 | b[e + 3]; const u8 *d = b + e + 4; if (e + 4 + ln > o + el) return tls_fail(t, "bad extension");
        if (ty == 43 && ln == 2 && d[0] == 3 && d[1] == 4) v13 = 1;
        if (ty == 51 && ln == 36 && d[0] == 0 && d[1] == 0x1d && d[2] == 0 && d[3] == 32) spub = d + 4;
        e += 4 + ln; }
    if (!v13) return tls_fail(t, "server does not speak TLS 1.3"); if (!spub) return tls_fail(t, "no X25519 key share");
    u8 ss[32], z[32] = { 0 }, early[32], der[32], h0[32], th[32]; x25519(ss, t->priv, spub); u8 acc = 0; for (int i = 0; i < 32; i++) acc |= ss[i]; if (!acc) return tls_fail(t, "degenerate key share");
    sha256("", 0, h0); hkdf_extract(z, 32, z, 32, early); hkdf_label(early, "derived", h0, 32, der, 32); hkdf_extract(der, 32, ss, 32, t->hs);
    sha256_fin(&t->tr, th); hkdf_label(t->hs, "c hs traffic", th, 32, t->chs, 32); hkdf_label(t->hs, "s hs traffic", th, 32, t->shs, 32);
    dir_set(&t->rd, t->shs); dir_set(&t->wr, t->chs); t->rd_on = 1; t->st = 2; return 0;
}
static int on_certificate(Tls *t, const u8 *b, size_t n) {
    if (n < 4) return tls_fail(t, "bad Certificate"); size_t o = 1 + b[0]; if (o + 3 > n) return tls_fail(t, "bad Certificate");
    size_t ll = b[o] << 16 | b[o + 1] << 8 | b[o + 2]; o += 3; if (o + ll > n) return tls_fail(t, "bad Certificate");
    free(t->certmsg); t->certmsg = xmalloc(n); memcpy(t->certmsg, b, n); b = t->certmsg; t->nchain = 0; /* the chain points into this copy */
    for (size_t e = o; e + 3 <= o + ll && t->nchain < 10;) { size_t cl = b[e] << 16 | b[e + 1] << 8 | b[e + 2]; e += 3; if (e + cl + 2 > o + ll) return tls_fail(t, "bad Certificate");
        if (!cert_parse(b + e, cl, &t->chain[t->nchain++])) return tls_fail(t, "unparseable certificate"); e += cl; size_t xl = b[e] << 8 | b[e + 1]; e += 2 + xl; }
    const char *err = chain_verify(t->chain, t->nchain, t->host, time(0)); if (err) return tls_fail(t, err);
    if (t->chain[0].key.kind <= 0) return tls_fail(t, "unsupported server key"); t->verified = 1; return 0;
}
static int on_cert_verify(Tls *t, const u8 *b, size_t n, const u8 *th) {
    if (n < 4 || !t->verified) return tls_fail(t, "CertificateVerify out of order"); int alg = b[0] << 8 | b[1]; size_t sl = b[2] << 8 | b[3]; if (4 + sl != n) return tls_fail(t, "bad CertificateVerify");
    u8 msg[64 + 34 + 32]; memset(msg, 32, 64); memcpy(msg + 64, "TLS 1.3, server CertificateVerify", 34); memcpy(msg + 98, th, 32);
    const PubKey *k = &t->chain[0].key; int hl = alg == 0x0403 || alg == 0x0804 ? 32 : alg == 0x0503 || alg == 0x0805 ? 48 : alg == 0x0806 ? 64 : 0; u8 h[64];
    if (!hl) return tls_fail(t, "unsupported CertificateVerify algorithm"); hash_n(hl, msg, sizeof msg, h); int ok = 0;
    if (k->kind == 1 && alg >= 0x0804) ok = rsa_pss_verify(k->n.p, k->n.n, k->e.p, k->e.n, hl, h, b + 4, sl);
    if (k->kind == 2 && (alg == 0x0403 || alg == 0x0503) && k->curve == (alg == 0x0503)) { Der s = { b + 4, sl }, seq, r, ss;
        if (der_want(&s, 0x30, &seq) && der_want(&seq, 0x02, &r) && der_want(&seq, 0x02, &ss)) ok = ecdsa_verify(k->curve, k->pt.p, k->pt.n, h, hl, r.p, r.n, ss.p, ss.n); }
    return ok ? (t->verified = 2, 0) : tls_fail(t, "server signature does not verify");
}
static int on_finished(Tls *t, const u8 *b, size_t n, const u8 *th) {
    if (t->verified != 2) return tls_fail(t, "Finished before CertificateVerify");
    u8 fk[32], want[32]; hkdf_label(t->shs, "finished", 0, 0, fk, 32); hmac256(fk, 32, th, 32, want); u8 d = n != 32; for (size_t i = 0; i < 32 && i < n; i++) d |= want[i] ^ b[i];
    if (d) return tls_fail(t, "server Finished does not verify");
    return 0;
}
static void after_finished(Tls *t) { /* transcript now runs through the server Finished */
    u8 th[32], fk[32], vd[32], der[32], ms[32], h0[32], z[32] = { 0 }; sha256_fin(&t->tr, th);
    sha256("", 0, h0); hkdf_label(t->hs, "derived", h0, 32, der, 32); hkdf_extract(der, 32, z, 32, ms);
    hkdf_label(ms, "c ap traffic", th, 32, t->cats, 32); hkdf_label(ms, "s ap traffic", th, 32, t->sats, 32);
    hkdf_label(t->chs, "finished", 0, 0, fk, 32); hmac256(fk, 32, th, 32, vd);
    u8 fin[36] = { 20, 0, 0, 32 }; memcpy(fin + 4, vd, 32); static const u8 ccs[6] = { 20, 3, 3, 0, 1, 1 }; bput(&t->out, ccs, 6); /* middlebox compatibility */
    rec_send(t, 22, fin, 36); dir_set(&t->rd, t->sats); dir_set(&t->wr, t->cats); t->st = 3;
}
static int on_handshake_msgs(Tls *t) {
    while (t->hsb.n >= 4) { const u8 *m = (const u8 *)t->hsb.p; size_t ln = m[1] << 16 | m[2] << 8 | m[3]; if (ln > (1 << 18)) return tls_fail(t, "handshake message too large"); if (t->hsb.n < 4 + ln) break;
        int ty = m[0]; u8 th[32]; sha256_fin(&t->tr, th); /* transcript before this message */
        if (t->st == 1) { if (ty != 2) return tls_fail(t, "expected ServerHello"); sha256_up(&t->tr, m, 4 + ln); if (on_server_hello(t, m + 4, ln)) return -1; }
        else if (t->st == 2) { sha256_up(&t->tr, m, 4 + ln);
            if (ty == 8) {} else if (ty == 11) { if (on_certificate(t, m + 4, ln)) return -1; } else if (ty == 15) { if (on_cert_verify(t, m + 4, ln, th)) return -1; }
            else if (ty == 20) { if (on_finished(t, m + 4, ln, th)) return -1; after_finished(t); }
            else if (ty == 13) return tls_fail(t, "server wants a client certificate"); else return tls_fail(t, "unexpected handshake message"); }
        else { if (ty == 4) {} /* NewSessionTicket: no resumption */
            else if (ty == 24 && ln == 1) { hkdf_label(t->sats, "traffic upd", 0, 0, t->sats, 32); dir_set(&t->rd, t->sats);
                if (m[4] == 1) { u8 ku[5] = { 24, 0, 0, 1, 0 }; rec_send(t, 22, ku, 5); hkdf_label(t->cats, "traffic upd", 0, 0, t->cats, 32); dir_set(&t->wr, t->cats); } }
            else return tls_fail(t, "unexpected post-handshake message"); }
        memmove(t->hsb.p, t->hsb.p + 4 + ln, t->hsb.n - 4 - ln); t->hsb.n -= 4 + ln; }
    return 0;
}
/* bytes from the socket; -1 on a failed handshake or a bad record (t->err says why) */
static int tls_feed(Tls *t, const u8 *p, size_t n) {
    if (t->st < 0) return -1; bput(&t->in, p, n);
    while (t->in.n - t->in_off >= 5) { u8 *h = (u8 *)t->in.p + t->in_off; size_t ln = h[3] << 8 | h[4]; if (ln > 16384 + 256) return tls_fail(t, "record too large"); if (t->in.n - t->in_off < 5 + ln) break;
        int ty = h[0]; u8 *body = h + 5; t->in_off += 5 + ln;
        if (ty == 20) continue; /* change_cipher_spec: compatibility noise */
        if (ty == 21 && !t->rd_on) return tls_fail(t, "alert from server");
        if (ty == 23 && t->rd_on) { u8 nn[12], *pt = xmalloc(ln); nonce(&t->rd, nn); if (!gcm_open(&t->rd.g, nn, h, 5, body, ln, pt)) { free(pt); return tls_fail(t, "record does not authenticate"); }
            t->rd.seq++; size_t k = ln - 16; while (k && !pt[k - 1]) k--; if (!k) { free(pt); return tls_fail(t, "empty inner record"); } ty = pt[--k];
            if (ty == 23) { if (t->st != 3) { free(pt); return tls_fail(t, "data before the handshake finished"); } bput(&t->app, pt, k); }
            else if (ty == 22) { bput(&t->hsb, pt, k); if (on_handshake_msgs(t)) { free(pt); return -1; } }
            else if (ty == 21) { int desc = k >= 2 ? pt[1] : -1; free(pt); if (desc == 0) { t->st = 4; return 0; } return tls_fail(t, "alert from server"); }
            else { free(pt); return tls_fail(t, "unexpected record type"); }
            free(pt); continue; }
        if (ty == 22 && !t->rd_on) { bput(&t->hsb, body, ln); if (on_handshake_msgs(t)) return -1; continue; }
        return tls_fail(t, "unexpected record"); }
    if (t->in_off == t->in.n) t->in.n = t->in_off = 0; else if (t->in_off > 65536) { memmove(t->in.p, t->in.p + t->in_off, t->in.n - t->in_off); t->in.n -= t->in_off; t->in_off = 0; }
    return 0;
}
static void tls_send(Tls *t, const void *p, size_t n) { rec_send(t, 23, p, n); }
static void tls_close(Tls *t) { if (t->st == 3) { u8 a[2] = { 1, 0 }; rec_send(t, 21, a, 2); } }
