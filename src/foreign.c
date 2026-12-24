/* ------------------------------------------------------------ the foreign boundary: vetted crypto (docs/foreign.md)
 * Every cryptographic primitive the runtime uses, in TLS, request signing and the crypto primitives of the
 * language, goes through the functions below, which call AWS-LC (Amazon's fork of BoringSSL: s2n-bignum's
 * HOL Light proofs cover its P-256, P-384, X25519 and RSA arithmetic on ARM64 and x86-64; SAW proofs cover
 * SHA-2, HMAC, HKDF and AES-GCM) instead of the in-tree code in src/crypto.c.
 *
 * The library is foreign code: nothing here assumes it is right.  Proofs see each primitive as an uninterpreted
 * function constrained only by its contract (fx_contracts, below: lengths, ranges, round trips), and every
 * call checks the part of the contract the prover uses before the value reaches Pure code, so a library bug
 * stops the program with "foreign ... broke its contract" instead of falsifying a proof.  The in-tree
 * implementations stay as an oracle: PURE_CRYPTO=check computes every deterministic result both ways and dies
 * on a difference; PURE_CRYPTO=own uses only the in-tree code (and src/tls.c's engine).  Built with
 * -DPURE_OWN_CRYPTO (make verify, the fuzzer) the names map straight to the in-tree code and no library is linked. */
static void fx_broke(const char *fn, const char *what) { fprintf(stderr, "pure: foreign %s broke its contract: %s\n", fn, what); fflush(stderr); abort(); }
#ifdef PURE_OWN_CRYPTO
typedef OwnSha256 Sha256; typedef OwnGcm Gcm;
#define sha256_init own_sha256_init
#define sha256_up own_sha256_up
#define sha256_fin own_sha256_fin
#define sha256 own_sha256
#define hash_n own_hash_n
#define hmac256 own_hmac256
#define hkdf_n own_hkdf_n
#define scrypt_kdf own_scrypt
#define md_hash own_md
#define hmac_md own_hmac_md
#define gcm_init own_gcm_init
#define gcm_init256 own_gcm_init256
#define gcm_seal own_gcm_seal
#define gcm_open own_gcm_open
#define ecdsa_verify own_ecdsa_verify
#define rsa_pkcs1_verify own_rsa_pkcs1_verify
#define ed25519_verify own_ed25519_verify
#define p256_pub own_p256_pub
#define p256_ecdh own_p256_ecdh
#define p256_scalar_ok own_p256_scalar_ok
static int fx_hedged;
static int p256_sign(const u8 *d, const u8 *msg, size_t mn, u8 *sig) { return own_p256_sign(d, msg, mn, sig); }
static int rsa_sign256(const PKey *k, const u8 *msg, size_t mn, u8 *sig, size_t *sn) { return own_rsa_pkcs1_sign(k->n, k->nn, k->d, k->dn, msg, mn, sig, sn); }
static const char *fx_name(void) { return "in-tree (PURE_OWN_CRYPTO build)"; }
#else
static int fx_mode = -1; /* 0 vetted (AWS-LC), 1 own (src/crypto.c), 2 check (both, compared) */
static int fxm(void) {
    if (fx_mode >= 0) return fx_mode; const char *e = getenv("PURE_CRYPTO");
    fx_mode = !e || !*e || !strcmp(e, "vetted") ? 0 : !strcmp(e, "own") ? 1 : !strcmp(e, "check") ? 2 : -1;
    if (fx_mode < 0) { fprintf(stderr, "PURE_CRYPTO=%s: vetted (default), own or check\n", e); exit(2); } return fx_mode;
}
static const char *fx_name(void) { return fxm() == 1 ? "in-tree (PURE_CRYPTO=own)" : fxm() == 2 ? "AWS-LC " AWSLC_VERSION_NUMBER_STRING ", checked against the in-tree code" : "AWS-LC " AWSLC_VERSION_NUMBER_STRING; }
static void fx_differ(const char *fn) { fprintf(stderr, "pure: PURE_CRYPTO=check: %s differs between AWS-LC and the in-tree code\n", fn); fflush(stderr); abort(); }
/* pure serve with real keys: ECDSA nonces are hedged (random, mixed with the key and message, as AWS-LC does).
 * Elsewhere the keys are test keys derived from public names, and a signature must be a function of the key and
 * the message (tests are pure functions of the code they run), so the nonce is RFC 6979's. */
static int fx_hedged;

/* ---- SHA-2 */
typedef struct { SHA256_CTX c; OwnSha256 o; } Sha256;
static void sha256_init(Sha256 *s) { int m = fxm(); if (m != 1) SHA256_Init(&s->c); if (m) own_sha256_init(&s->o); }
static void sha256_up(Sha256 *s, const void *p, size_t n) { int m = fxm(); if (m != 1) SHA256_Update(&s->c, p, n); if (m) own_sha256_up(&s->o, p, n); }
static void sha256_fin(Sha256 *s, u8 *out) { /* s is left as is: a running transcript can be finished more than once */
    int m = fxm(); if (m == 1) { own_sha256_fin(&s->o, out); return; }
    SHA256_CTX c = s->c; SHA256_Final(out, &c); if (m == 2) { u8 o[32]; own_sha256_fin(&s->o, o); if (memcmp(o, out, 32)) fx_differ("SHA-256"); }
}
static void sha256(const void *p, size_t n, u8 *out) {
    int m = fxm(); if (m == 1) { own_sha256(p, n, out); return; }
    u8 o[32]; if (m == 2) own_sha256(p, n, o); /* first: out may be an input */
    SHA256(p, n, out); if (m == 2 && memcmp(o, out, 32)) fx_differ("SHA-256");
}
static void hash_n(int hl, const void *p, size_t n, u8 *out) { /* SHA-256, SHA-384 or SHA-512 by output length */
    int m = fxm(); if (m == 1) { own_hash_n(hl, p, n, out); return; }
    u8 o[64]; if (m == 2) own_hash_n(hl, p, n, o);
    if (hl == 32) SHA256(p, n, out); else if (hl == 48) SHA384(p, n, out); else if (hl == 64) SHA512(p, n, out); else fx_broke("hash", "no SHA-2 of that length");
    if (m == 2 && memcmp(o, out, hl)) fx_differ("SHA-2");
}
static const EVP_MD *fx_md(int hl) { return hl == 32 ? EVP_sha256() : hl == 48 ? EVP_sha384() : hl == 64 ? EVP_sha512() : NULL; }
static void hmac256(const u8 *key, size_t kn, const void *msg, size_t mn, u8 *out) {
    int m = fxm(); if (m == 1) { own_hmac256(key, kn, msg, mn, out); return; }
    u8 o[32]; if (m == 2) own_hmac256(key, kn, msg, mn, o); /* first: out may be the key or the message */
    unsigned ol = 0; if (!HMAC(EVP_sha256(), key, kn, msg, mn, out, &ol) || ol != 32) fx_broke("HMAC-SHA256", "no 32-byte tag");
    if (m == 2 && memcmp(o, out, 32)) fx_differ("HMAC-SHA256");
}
static void md_hash(int alg, const void *p, size_t n, u8 *out) { /* MD5 (alg 16) or SHA-1 (20) */
    int m = fxm(); if (m == 1) { own_md(alg, p, n, out); return; }
    u8 o[20]; if (m == 2) own_md(alg, p, n, o);
    if (alg == 16) MD5(p, n, out); else if (alg == 20) SHA1(p, n, out); else fx_broke("hash", "no MD5/SHA-1 of that length");
    if (m == 2 && memcmp(o, out, alg)) fx_differ(alg == 16 ? "MD5" : "SHA-1");
}
static void hmac_md(int alg, const u8 *key, size_t kn, const void *msg, size_t mn, u8 *out) {
    int m = fxm(); if (m == 1) { own_hmac_md(alg, key, kn, msg, mn, out); return; }
    u8 o[20]; if (m == 2) own_hmac_md(alg, key, kn, msg, mn, o);
    unsigned ol = 0; if (!HMAC(alg == 16 ? EVP_md5() : EVP_sha1(), key, kn, msg, mn, out, &ol) || ol != (unsigned)alg) fx_broke(alg == 16 ? "HMAC-MD5" : "HMAC-SHA1", "a tag of the wrong length");
    if (m == 2 && memcmp(o, out, alg)) fx_differ(alg == 16 ? "HMAC-MD5" : "HMAC-SHA1");
}
static void hkdf_n(int hl, const u8 *ikm, size_t in, const u8 *salt, size_t sn, const u8 *info, size_t inn, u8 *out, size_t on) { /* RFC 5869 */
    int m = fxm(); if (m == 1) { own_hkdf_n(hl, ikm, in, salt, sn, info, inn, out, on); return; }
    u8 *o = 0; if (m == 2) { o = xmalloc(on); own_hkdf_n(hl, ikm, in, salt, sn, info, inn, o, on); }
    if (!fx_md(hl) || !HKDF(out, on, fx_md(hl), ikm, in, salt, sn, info, inn)) fx_broke("HKDF", "refused a length RFC 5869 allows");
    if (o) { if (memcmp(o, out, on)) fx_differ("HKDF"); free(o); }
}

static void scrypt_kdf(const u8 *pw, size_t pn, const u8 *salt, size_t sn, int ln, int r, int p, u8 *out, size_t on) { /* RFC 7914; parameters checked by scrypt_ok */
    int m = fxm(); if (m == 1) { own_scrypt(pw, pn, salt, sn, ln, r, p, out, on); return; }
    u8 o[64]; if (m == 2) own_scrypt(pw, pn, salt, sn, ln, r, p, o, on);
    if (on > 64 || !EVP_PBE_scrypt((const char *)pw, pn, salt, sn, (u64)1 << ln, r, p, (size_t)1 << 30, out, on)) fx_broke("scrypt", "refused parameters RFC 7914 allows");
    if (m == 2 && memcmp(o, out, on)) fx_differ("scrypt");
}

/* ---- AES-GCM: 12-byte nonces, 16-byte tags; out = ciphertext || tag */
typedef struct { EVP_AEAD_CTX c; OwnGcm o; } Gcm;
static void gcm_setup(Gcm *g, const u8 *key, int kl) {
    int m = fxm();
    if (m != 1 && !EVP_AEAD_CTX_init(&g->c, kl == 16 ? EVP_aead_aes_128_gcm() : EVP_aead_aes_256_gcm(), key, kl, 16, NULL)) fx_broke("AES-GCM", "refused a key of the right length");
    if (m) { if (kl == 16) own_gcm_init(&g->o, key); else own_gcm_init256(&g->o, key); }
}
static void gcm_init(Gcm *g, const u8 *key) { gcm_setup(g, key, 16); }
static void gcm_init256(Gcm *g, const u8 *key) { gcm_setup(g, key, 32); }
static void gcm_seal(const Gcm *g, const u8 *iv, const u8 *aad, size_t an, const u8 *in, size_t n, u8 *out) {
    int m = fxm(); if (m == 1) { own_gcm_seal(&g->o, iv, aad, an, in, n, out); return; }
    u8 *o = 0; if (m == 2) { o = xmalloc(n + 16); own_gcm_seal(&g->o, iv, aad, an, in, n, o); } /* first: in and out may be one buffer */
    size_t ol = 0; if (!EVP_AEAD_CTX_seal(&g->c, out, &ol, n + 16, iv, 12, in, n, aad, an) || ol != n + 16) fx_broke("AES-GCM seal", "no ciphertext of the plaintext's length plus 16");
    if (o) { if (memcmp(o, out, n + 16)) fx_differ("AES-GCM seal"); free(o); }
}
static int gcm_open(const Gcm *g, const u8 *iv, const u8 *aad, size_t an, const u8 *in, size_t n, u8 *out) { /* n includes the tag; 0 if it does not verify */
    int m = fxm(); if (m == 1) return own_gcm_open(&g->o, iv, aad, an, in, n, out); if (n < 16) return 0;
    u8 *o = 0; int ok2 = 0; if (m == 2) { o = xmalloc(n); ok2 = own_gcm_open(&g->o, iv, aad, an, in, n, o); }
    size_t ol = 0; int ok = EVP_AEAD_CTX_open(&g->c, out, &ol, n - 16, iv, 12, in, n, aad, an);
    if (ok && ol != n - 16) fx_broke("AES-GCM open", "plaintext not the ciphertext's length less 16");
    if (o) { if (ok != ok2 || (ok && memcmp(o, out, n - 16))) fx_differ("AES-GCM open"); free(o); }
    return ok;
}

/* ---- public-key operations.  Points are uncompressed (04 X Y), as src/crypto.c takes them: the accepted inputs
 * are part of the contract the oracle checks. */
static EC_KEY *fx_eckey(int cv) { EC_KEY *k = EC_KEY_new_by_curve_name(cv ? NID_secp384r1 : NID_X9_62_prime256v1); if (!k) fx_broke("EC", "no curve"); return k; }
static EC_POINT *fx_point(const EC_GROUP *g, const u8 *p, size_t n, int B) {
    if (n != (size_t)(1 + 2 * B) || p[0] != 4) return 0; EC_POINT *q = EC_POINT_new(g);
    if (!q || !EC_POINT_oct2point(g, q, p, n, NULL)) { EC_POINT_free(q); return 0; } return q; /* on the curve, not infinity */
}
static int fx_ecdsa_verify(int cv, const u8 *pub, size_t pn, const u8 *hash, size_t hl, const u8 *r8, size_t rn, const u8 *s8, size_t sn) {
    EC_KEY *k = fx_eckey(cv); const EC_GROUP *g = EC_KEY_get0_group(k); EC_POINT *q = fx_point(g, pub, pn, cv ? 48 : 32); int ok = 0;
    if (q && EC_KEY_set_public_key(k, q)) { ECDSA_SIG *s = ECDSA_SIG_new(); BIGNUM *r = BN_bin2bn(r8, rn, NULL), *ss = BN_bin2bn(s8, sn, NULL);
        if (s && r && ss && ECDSA_SIG_set0(s, r, ss)) { r = ss = 0; ok = ECDSA_do_verify(hash, hl, s, k) == 1; } BN_free(r); BN_free(ss); ECDSA_SIG_free(s); }
    EC_POINT_free(q); EC_KEY_free(k); return ok;
}
static int ecdsa_verify(int cv, const u8 *pub, size_t pn, const u8 *hash, size_t hl, const u8 *r8, size_t rn, const u8 *s8, size_t sn) { /* pub = 04 X Y; P-256 (0) or P-384 (1) */
    int m = fxm(); if (m == 1) return own_ecdsa_verify(cv, pub, pn, hash, hl, r8, rn, s8, sn);
    int ok = fx_ecdsa_verify(cv, pub, pn, hash, hl, r8, rn, s8, sn);
    if (m == 2 && ok != own_ecdsa_verify(cv, pub, pn, hash, hl, r8, rn, s8, sn)) fx_differ("ECDSA verify"); return ok;
}
static int rsa_pkcs1_verify(const u8 *n, size_t nn, const u8 *e, size_t en, int hl, const u8 *hash, const u8 *sig, size_t sn) {
    int m = fxm(); if (m == 1) return own_rsa_pkcs1_verify(n, nn, e, en, hl, hash, sig, sn);
    int nid = hl == 32 ? NID_sha256 : hl == 48 ? NID_sha384 : hl == 64 ? NID_sha512 : 0, ok = 0;
    BIGNUM *bn = BN_bin2bn(n, nn, NULL), *be = BN_bin2bn(e, en, NULL); RSA *r = nid && bn && be ? RSA_new_public_key(bn, be) : NULL;
    if (r) { ok = RSA_verify(nid, hash, hl, sig, sn, r) == 1; RSA_free(r); } BN_free(bn); BN_free(be); ERR_clear_error();
    if (m == 2 && ok != own_rsa_pkcs1_verify(n, nn, e, en, hl, hash, sig, sn)) fx_differ("RSA PKCS#1 verify"); return ok;
}
static int ed25519_verify(const u8 *pub, const u8 *msg, size_t mn, const u8 *sig) { /* RFC 8032: a 32-byte public key, a 64-byte signature */
    int m = fxm(); if (m == 1) return own_ed25519_verify(pub, msg, mn, sig);
    int ok = ED25519_verify(msg, mn, sig, pub) == 1; ERR_clear_error();
    if (m == 2 && ok != own_ed25519_verify(pub, msg, mn, sig)) fx_differ("Ed25519 verify"); return ok;
}
static int p256_scalar_ok(const u8 *d) { return own_p256_scalar_ok(d); } /* 1 <= d < n: a comparison, kept in-tree */
static EC_KEY *fx_p256_priv(const u8 *d) { /* 0 unless 1 <= d < n */
    if (!own_p256_scalar_ok(d)) return 0; EC_KEY *k = fx_eckey(0); BIGNUM *b = BN_bin2bn(d, 32, NULL); int ok = b && EC_KEY_set_private_key(k, b); BN_clear_free(b);
    if (!ok) { EC_KEY_free(k); ERR_clear_error(); return 0; } return k;
}
static int fx_p256_pubk(EC_KEY *k, u8 *pub) {
    const EC_GROUP *g = EC_KEY_get0_group(k); EC_POINT *q = EC_POINT_new(g); int ok = q && EC_POINT_mul(g, q, EC_KEY_get0_private_key(k), NULL, NULL, NULL)
        && EC_POINT_point2oct(g, q, POINT_CONVERSION_UNCOMPRESSED, pub, 65, NULL) == 65 && EC_KEY_set_public_key(k, q); EC_POINT_free(q); return ok;
}
static int p256_pub(const u8 *d, u8 *pub) { /* 65 bytes 04 X Y for private scalar d (32 bytes, big-endian); 0 unless 1 <= d < n */
    int m = fxm(); if (m == 1) return own_p256_pub(d, pub);
    EC_KEY *k = fx_p256_priv(d); int ok = k && fx_p256_pubk(k, pub); EC_KEY_free(k);
    if (ok && pub[0] != 4) fx_broke("P-256 public key", "not an uncompressed point");
    if (m == 2) { u8 o[65]; int ok2 = own_p256_pub(d, o); if (ok != ok2 || (ok && memcmp(o, pub, 65))) fx_differ("P-256 public key"); } return ok;
}
static int p256_ecdh(const u8 *d, const u8 *peer, size_t pn, u8 *shared) { /* the x coordinate of d * peer; 0 if peer is not a point of the curve */
    int m = fxm(); if (m == 1) return own_p256_ecdh(d, peer, pn, shared);
    EC_KEY *k = fx_p256_priv(d); int ok = 0;
    if (k) { EC_POINT *q = fx_point(EC_KEY_get0_group(k), peer, pn, 32); if (q) { int r = ECDH_compute_key(shared, 32, q, k, NULL); if (r >= 0 && r != 32) fx_broke("P-256 ECDH", "not 32 bytes"); ok = r == 32; } EC_POINT_free(q); EC_KEY_free(k); }
    ERR_clear_error();
    if (m == 2) { u8 o[32]; int ok2 = own_p256_ecdh(d, peer, pn, o); if (ok != ok2 || (ok && memcmp(o, shared, 32))) fx_differ("P-256 ECDH"); } return ok;
}
/* RFC 6979 section 3.2 for P-256 and SHA-256 (qlen = hlen = 256, so bits2int is the identity), over the library's HMAC */
static void fx_rfc6979(const u8 *d, const u8 *h, u8 *kout) {
    static const u8 n[32] = { 0xff,0xff,0xff,0xff,0,0,0,0,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xbc,0xe6,0xfa,0xad,0xa7,0x17,0x9e,0x84,0xf3,0xb9,0xca,0xc2,0xfc,0x63,0x25,0x51 };
    u8 h2[32], V[32], K[32], buf[97]; int ge = 1; for (int i = 0; i < 32; i++) if (h[i] != n[i]) { ge = h[i] > n[i]; break; }
    memcpy(h2, h, 32); if (ge) { int b = 0; for (int i = 31; i >= 0; i--) { int t = h[i] - n[i] - b; h2[i] = (u8)t; b = t < 0; } } /* bits2octets: h mod n */
    memset(V, 1, 32); memset(K, 0, 32); unsigned ol;
    for (int round = 0; round < 2; round++) { memcpy(buf, V, 32); buf[32] = round; memcpy(buf + 33, d, 32); memcpy(buf + 65, h2, 32); HMAC(EVP_sha256(), K, 32, buf, 97, K, &ol); HMAC(EVP_sha256(), K, 32, V, 32, V, &ol); }
    for (;;) { HMAC(EVP_sha256(), K, 32, V, 32, V, &ol); if (own_p256_scalar_ok(V)) { memcpy(kout, V, 32); break; }
        memcpy(buf, V, 32); buf[32] = 0; HMAC(EVP_sha256(), K, 32, buf, 33, K, &ol); HMAC(EVP_sha256(), K, 32, V, 32, V, &ol); }
    memset(K, 0, 32); memset(V, 0, 32); memset(buf, 0, sizeof buf);
}
/* ES256: r || s (64 bytes, the JOSE form) over SHA-256(msg).  Contract, checked here on every call: the result
 * verifies under p256_pub(d) (the prover's law verify(public-key n, m, sign(n, m)) = 1). */
static int p256_sign(const u8 *d, const u8 *msg, size_t mn, u8 *sig) {
    int m = fxm();
    if (m == 1) { u8 h[32], pub[65]; if (!own_p256_sign(d, msg, mn, sig)) return 0; own_sha256(msg, mn, h); own_p256_pub(d, pub);
        if (!own_ecdsa_verify(0, pub, 65, h, 32, sig, 32, sig + 32, 32)) fx_broke("ES256 sign (in-tree)", "the signature does not verify under the key's public key"); return 1; }
    EC_KEY *k = fx_p256_priv(d); if (!k) { if (m == 2 && own_p256_sign(d, msg, mn, sig)) fx_differ("ES256 sign"); return 0; }
    u8 h[32], pub[65]; SHA256(msg, mn, h); if (!fx_p256_pubk(k, pub)) fx_broke("ES256 sign", "no public key");
    ECDSA_SIG *s; if (fx_hedged) s = ECDSA_do_sign(h, 32, k); else { u8 kn[32]; fx_rfc6979(d, h, kn); s = ECDSA_sign_with_nonce_and_leak_private_key_for_testing(h, 32, k, kn, 32); memset(kn, 0, 32); }
    if (!s || !BN_bn2bin_padded(sig, 32, ECDSA_SIG_get0_r(s)) || !BN_bn2bin_padded(sig + 32, 32, ECDSA_SIG_get0_s(s))) fx_broke("ES256 sign", "no signature");
    ECDSA_SIG_free(s); EC_KEY_free(k);
    if (!fx_ecdsa_verify(0, pub, 65, h, 32, sig, 32, sig + 32, 32)) fx_broke("ES256 sign", "the signature does not verify under the key's public key");
    if (m == 2) { u8 o[64]; own_p256_sign(d, msg, mn, o); if (fx_hedged ? !own_ecdsa_verify(0, pub, 65, h, 32, sig, 32, sig + 32, 32) : memcmp(o, sig, 64)) fx_differ("ES256 sign"); }
    return 1;
}
/* RS256 (RSASSA-PKCS1-v1_5, SHA-256): deterministic, so the oracle compares bytes; the result is checked to verify */
static int rsa_sign256(const PKey *pk, const u8 *msg, size_t mn, u8 *sig, size_t *sn) {
    int m = fxm(); if (m == 1) return own_rsa_pkcs1_sign(pk->n, pk->nn, pk->d, pk->dn, msg, mn, sig, sn);
    BIGNUM *n = BN_bin2bn(pk->n, pk->nn, NULL), *e = BN_bin2bn(pk->e, pk->en, NULL), *d = BN_bin2bn(pk->d, pk->dn, NULL);
    RSA *r = n && e && d ? RSA_new_private_key_no_crt(n, e, d) : NULL; BN_free(n); BN_free(e); BN_clear_free(d); if (!r) { ERR_clear_error(); return 0; }
    u8 h[32]; SHA256(msg, mn, h); unsigned sl = 0; int ok = RSA_sign(NID_sha256, h, 32, sig, &sl, r) == 1; *sn = sl;
    if (ok && (sl != RSA_size(r) || RSA_verify(NID_sha256, h, 32, sig, sl, r) != 1)) fx_broke("RS256 sign", "the signature does not verify under the key");
    RSA_free(r); ERR_clear_error();
    if (m == 2) { u8 o[512]; size_t on = 0; int ok2 = own_rsa_pkcs1_sign(pk->n, pk->nn, pk->d, pk->dn, msg, mn, o, &on); if (ok != ok2 || (ok && (on != *sn || memcmp(o, sig, on)))) fx_differ("RS256 sign"); }
    return ok;
}
#endif
/* a running SHA-256 as a value (the sha256-more / sha256-end primitives): the state words, the byte count, then the
 * count mod 64 bytes not yet compressed, all big-endian; loaded into and saved from both contexts, so check mode
 * compares AWS-LC's state with the in-tree one after every update */
static void own_sha256_load(OwnSha256 *o, const u32 *h, u64 cnt, const u8 *pend) { memcpy(o->h, h, 32); o->n = cnt; memcpy(o->b, pend, cnt % 64); }
#ifdef PURE_OWN_CRYPTO
static void sha256_load(Sha256 *s, const u32 *h, u64 cnt, const u8 *pend) { own_sha256_load(s, h, cnt, pend); }
static void sha256_save(Sha256 *s, u32 *h, u64 *cnt, u8 *pend) { memcpy(h, s->h, 32); *cnt = s->n; memcpy(pend, s->b, s->n % 64); }
#else
static void sha256_load(Sha256 *s, const u32 *h, u64 cnt, const u8 *pend) { int m = fxm();
    if (m != 1) { memset(&s->c, 0, sizeof s->c); memcpy(s->c.h, h, 32); s->c.Nl = (u32)(cnt << 3); s->c.Nh = (u32)(cnt >> 29); s->c.num = cnt % 64; memcpy(s->c.data, pend, cnt % 64); s->c.md_len = 32; }
    if (m) own_sha256_load(&s->o, h, cnt, pend); }
static void sha256_save(Sha256 *s, u32 *h, u64 *cnt, u8 *pend) { int m = fxm();
    if (m == 1) { memcpy(h, s->o.h, 32); *cnt = s->o.n; memcpy(pend, s->o.b, s->o.n % 64); return; }
    memcpy(h, s->c.h, 32); *cnt = (u64)s->c.Nh << 29 | s->c.Nl >> 3; if (s->c.num != *cnt % 64) fx_broke("SHA256_Update", "byte count and pending bytes disagree"); memcpy(pend, s->c.data, *cnt % 64);
    if (m == 2 && (memcmp(h, s->o.h, 32) || *cnt != s->o.n || memcmp(pend, s->o.b, *cnt % 64))) fx_differ("SHA-256 (streaming)"); }
#endif
