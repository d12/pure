/* Wycheproof known-answer tests (C2SP) for every primitive behind src/foreign.c, run on AWS-LC and on the in-tree
 * code of src/crypto.c, which is kept as the oracle.  `make foreign-check` fetches the pinned vectors, converts them
 * (tests/wycheproof.py) and runs this on the lines: valid vectors must pass, invalid ones must be refused, acceptable
 * ones may go either way.  Exit status: nonzero if the vetted library fails any vector; the in-tree results are
 * reported (they were never reviewed, which is why the library is in front of them). */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <ctype.h>
#include <time.h>
#include <unistd.h>
#include <openssl/aead.h>
#include <openssl/bn.h>
#include <openssl/curve25519.h>
#include <openssl/ec.h>
#include <openssl/ec_key.h>
#include <openssl/ecdh.h>
#include <openssl/ecdsa.h>
#include <openssl/err.h>
#include <openssl/hkdf.h>
#include <openssl/hmac.h>
#include <openssl/nid.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>
typedef int64_t i64; typedef uint64_t u64; typedef uint32_t u32; typedef uint16_t u16; typedef uint8_t u8;
static void die(const char *f, ...) { va_list a; va_start(a, f); vfprintf(stderr, f, a); va_end(a); fputc('\n', stderr); exit(1); }
static void *xmalloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) die("oom"); return p; }
static void *xcalloc(size_t n, size_t s) { void *p = calloc(n ? n : 1, s); if (!p) die("oom"); return p; }
typedef struct { char *p; size_t n, cap; } Buf;
#include "../src/crypto.c"
#include "../src/foreign.c"
static size_t hx(const char *s, u8 **o) { if (!strcmp(s, "-")) { *o = xmalloc(1); return 0; } size_t n = strlen(s) / 2; *o = xmalloc(n + 1); unhex(*o, s, n); return n; }
/* 1 if the primitive accepted the vector and produced the expected output */
static int run(char **f, int nf) {
    const char *k = f[0];
    if (!strcmp(k, "ed25519")) { u8 *pub, *m, *sg; size_t pn = hx(f[3], &pub), mn = hx(f[4], &m), sn = hx(f[5], &sg); int ok = pn == 32 && sn == 64 && ed25519_verify(pub, m, mn, sg); free(pub); free(m); free(sg); return ok; }
    if (!strcmp(k, "gcm")) { u8 *key, *iv, *aad, *m, *ct, *tag; size_t kn = hx(f[3], &key), ivn = hx(f[4], &iv), an = hx(f[5], &aad), mn = hx(f[6], &m), cn = hx(f[7], &ct), tn = hx(f[8], &tag);
        Gcm g; if (kn == 16) gcm_init(&g, key); else gcm_init256(&g, key); u8 *c = xmalloc(cn + tn + 1), *o = xmalloc(mn + 16), *p = xmalloc(cn + 1); memcpy(c, ct, cn); memcpy(c + cn, tag, tn);
        int ok = ivn == 12 && tn == 16 && gcm_open(&g, iv, aad, an, c, cn + 16, p) && cn == mn && !memcmp(p, m, mn);
        if (ok) { gcm_seal(&g, iv, aad, an, m, mn, o); ok = !memcmp(o, c, mn + 16); }
        free(key); free(iv); free(aad); free(m); free(ct); free(tag); free(c); free(o); free(p); return ok; }
    if (!strcmp(k, "hmac")) { u8 *key, *m, *t, o[32]; size_t kn = hx(f[3], &key), mn = hx(f[4], &m), tn = hx(f[5], &t); hmac256(key, kn, m, mn, o); int ok = tn == 32 && !memcmp(o, t, 32); free(key); free(m); free(t); return ok; }
    if (!strncmp(k, "hkdf", 4)) { int hl = atoi(k + 4); u8 *ikm, *s, *in, *okm; size_t a = hx(f[3], &ikm), b = hx(f[4], &s), c = hx(f[5], &in); size_t sz = atoi(f[6]); hx(f[7], &okm);
        if (sz > 255 * (size_t)hl) return 0; /* outside the contract: the caller never asks (src/db.c dech_prim) */
        u8 *o = xmalloc(sz + 1); hkdf_n(hl, ikm, a, s, b, in, c, o, sz); int ok = !memcmp(o, okm, sz); free(o); free(ikm); free(s); free(in); free(okm); return ok; }
    if (!strncmp(k, "ecdsa", 5)) { int cv = k[5] - '0', B = cv ? 48 : 32; u8 *pub, *m, *sg, h[64]; size_t pn = hx(f[3], &pub), mn = hx(f[4], &m), sn = hx(f[5], &sg); hash_n(B, m, mn, h);
        int ok = sn == (size_t)(2 * B) && ecdsa_verify(cv, pub, pn, h, B, sg, B, sg + B, B); free(pub); free(m); free(sg); return ok; }
    if (!strcmp(k, "ecdh")) { u8 *q, *d, *z, o[32], d32[32] = { 0 }; size_t qn = hx(f[4], &q), dn = hx(f[5], &d), zn = hx(f[6], &z); size_t i = 0; while (i < dn && dn - i > 32 && !d[i]) i++;
        int ok = dn - i <= 32 && (memcpy(d32 + 32 - (dn - i), d + i, dn - i), p256_ecdh(d32, q, qn, o)) && zn == 32 && !memcmp(o, z, 32); free(q); free(d); free(z); return ok; }
    if (!strncmp(k, "rsa", 3)) { int hl = atoi(k + 3); u8 *n, *e, *m, *sg, h[64]; size_t nn = hx(f[3], &n), en = hx(f[4], &e), mn = hx(f[5], &m), sn = hx(f[6], &sg); hash_n(hl, m, mn, h);
        size_t z = 0; while (z < nn && !n[z]) z++; int ok = rsa_pkcs1_verify(n + z, nn - z, e, en, hl, h, sg, sn); free(n); free(e); free(m); free(sg); return ok; }
    die("unknown vector kind %s", k); return 0;
}
int main(int argc, char **argv) {
    FILE *in = argc > 1 ? fopen(argv[1], "r") : stdin; if (!in) die("cannot open %s", argv[1]);
    static char line[1 << 16]; char *kinds[32]; int nk = 0, tot[32] = { 0 }, bad[2][32] = { { 0 } }, vbad = 0; char ex[2][32][160] = { { { 0 } } };
    while (fgets(line, sizeof line, in)) {
        line[strcspn(line, "\n")] = 0; char *f[12]; int nf = 0; for (char *s = strtok(line, " "); s && nf < 12; s = strtok(0, " ")) f[nf++] = s; if (nf < 4) continue;
        int ki = 0; while (ki < nk && strcmp(kinds[ki], f[0])) ki++; if (ki == nk) kinds[nk++] = strdup(f[0]); tot[ki]++;
        int want = !strcmp(f[2], "valid") ? 1 : !strcmp(f[2], "invalid") ? 0 : -1;
        for (int m = 0; m < 2; m++) { fx_mode = m; int got = run(f, nf); if (want >= 0 && got != want) { bad[m][ki]++; size_t l = strlen(ex[m][ki]); if (l < 120) snprintf(ex[m][ki] + l, 160 - l, " %s%s", f[1], want ? "(refused)" : "(accepted)"); } } }
    printf("%-8s %7s  %-24s %s\n", "vectors", "count", "AWS-LC", "in-tree (src/crypto.c)");
    for (int i = 0; i < nk; i++) { vbad += bad[0][i]; char a[64], b[64]; snprintf(a, sizeof a, bad[0][i] ? "%d FAILED" : "all pass", bad[0][i]); snprintf(b, sizeof b, bad[1][i] ? "%d FAILED:" : "all pass", bad[1][i]);
        printf("%-8s %7d  %-24s %s%s\n", kinds[i], tot[i], a, b, bad[1][i] ? ex[1][i] : ""); if (bad[0][i]) printf("         AWS-LC failures:%s\n", ex[0][i]); }
    printf("foreign-check (Wycheproof): %s\n", vbad ? "AWS-LC FAILED vectors" : "AWS-LC passes every vector"); return vbad != 0;
}
