/* ------------------------------------------------------------ request signing: AWS Signature Version 4
 * Signing is done by the runtime, not by Pure code, for two reasons that are properties rather than taste:
 * a signature needs the secret key and the clock, and neither may become a value.  A key that is a value
 * can reach a response, a violation-log fixture or a test; a clock that is a value breaks "a test is a
 * function of the code it ran".  So a contract's request record says what to call, `--sign NAME=aws4:REGION:SERVICE`
 * says how the deployment authenticates, and the program never sees either.
 * The program writes the path and query already percent-encoded (RFC 3986), as it would on the wire; S3
 * signs the path as sent, other services sign it encoded once more (the SigV4 rules). */
typedef struct { const char *n; size_t nn; const u8 *v; size_t vn; } Hdr;
static void hex_lower(const u8 *p, size_t n, char *o) { static const char d[] = "0123456789abcdef"; for (size_t i = 0; i < n; i++) { o[2 * i] = d[p[i] >> 4]; o[2 * i + 1] = d[p[i] & 15]; } o[2 * n] = 0; }
static void uri_enc(Buf *b, const u8 *s, size_t n, int keep_slash) {
    for (size_t i = 0; i < n; i++) { u8 c = s[i]; if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || (keep_slash && c == '/')) bput(b, &c, 1); else bprintf(b, "%%%02X", c); }
}
typedef struct { const char *k; size_t kn; const char *v; size_t vn; } QPar;
static int qpar_cmp(const void *a, const void *b) {
    const QPar *x = a, *y = b; size_t n = x->kn < y->kn ? x->kn : y->kn; int c = memcmp(x->k, y->k, n); if (c) return c; if (x->kn != y->kn) return x->kn < y->kn ? -1 : 1;
    n = x->vn < y->vn ? x->vn : y->vn; c = memcmp(x->v, y->v, n); return c ? c : (x->vn > y->vn) - (x->vn < y->vn);
}
static int hdr_cmp(const void *a, const void *b) { const Hdr *x = a, *y = b; size_t n = x->nn < y->nn ? x->nn : y->nn; int c = memcmp(x->n, y->n, n); return c ? c : (x->nn > y->nn) - (x->nn < y->nn); }
/* h: every header that will be sent (names lower case), host included.  amzdate is YYYYMMDDTHHMMSSZ.
 * Appends "authorization: ..." to out; the caller has already put x-amz-date and x-amz-content-sha256 in h. */
static void aws4_sign(const char *akid, const char *secret, const char *region, const char *service, const char *amzdate,
                      const char *method, const u8 *path, size_t pn, const u8 *query, size_t qn, Hdr *h, int nh, const char *payload_hex, Buf *out) {
    Buf cr = { 0 }; bprintf(&cr, "%s\n", method);
    if (!strcmp(service, "s3")) bput(&cr, path, pn); else uri_enc(&cr, path, pn, 1);
    bput(&cr, "\n", 1);
    QPar qp[128]; int nq = 0;
    for (size_t i = 0; i < qn && nq < 128;) { size_t j = i; while (j < qn && query[j] != '&') j++;
        if (j > i) { const char *s = (const char *)query + i, *eq = memchr(s, '=', j - i); qp[nq++] = eq ? (QPar){ s, eq - s, eq + 1, (const char *)query + j - eq - 1 } : (QPar){ s, j - i, "", 0 }; }
        i = j + 1; }
    qsort(qp, nq, sizeof *qp, qpar_cmp);
    for (int i = 0; i < nq; i++) { if (i) bput(&cr, "&", 1); bput(&cr, qp[i].k, qp[i].kn); bput(&cr, "=", 1); bput(&cr, qp[i].v, qp[i].vn); }
    bput(&cr, "\n", 1);
    Hdr *s = xmalloc(nh * sizeof *s); memcpy(s, h, nh * sizeof *s); qsort(s, nh, sizeof *s, hdr_cmp); Buf sh = { 0 };
    for (int i = 0; i < nh; i++) { bput(&cr, s[i].n, s[i].nn); bput(&cr, ":", 1); /* value trimmed, inner runs of spaces collapsed */
        const u8 *v = s[i].v, *e = v + s[i].vn; while (v < e && *v == ' ') v++; while (e > v && e[-1] == ' ') e--;
        for (; v < e; v++) { if (*v == ' ' && v + 1 < e && v[1] == ' ') continue; bput(&cr, v, 1); } bput(&cr, "\n", 1);
        if (i) bput(&sh, ";", 1); bput(&sh, s[i].n, s[i].nn); }
    bprintf(&cr, "\n%s\n%s", sh.p, payload_hex);
    u8 d[32]; char dh[65], scope[160]; sha256(cr.p, cr.n, d); hex_lower(d, 32, dh);
    snprintf(scope, sizeof scope, "%.8s/%s/%s/aws4_request", amzdate, region, service);
    Buf sts = { 0 }; bprintf(&sts, "AWS4-HMAC-SHA256\n%s\n%s\n%s", amzdate, scope, dh);
    char k0[256]; int kn = snprintf(k0, sizeof k0, "AWS4%s", secret); u8 k[32];
    hmac256((u8 *)k0, kn, amzdate, 8, k); hmac256(k, 32, region, strlen(region), k); hmac256(k, 32, service, strlen(service), k); hmac256(k, 32, "aws4_request", 12, k);
    hmac256(k, 32, sts.p, sts.n, d); hex_lower(d, 32, dh);
    bprintf(out, "authorization: AWS4-HMAC-SHA256 Credential=%s/%s, SignedHeaders=%s, Signature=%s\r\n", akid, scope, sh.p, dh);
    if (getenv("PURE_SIGV4_DEBUG")) fprintf(stderr, "-- canonical request\n%s\n-- string to sign\n%s\n", cr.p, sts.p);
    free(cr.p); free(sh.p); free(sts.p); free(s);
}
