/* ------------------------------------------------------------ in-tree crypto: the oracle behind src/foreign.c
 * The runtime calls AWS-LC through src/foreign.c (docs/foreign.md); these own_* functions run under
 * PURE_CRYPTO=own, are compared with it under PURE_CRYPTO=check and by make foreign-check, and serve -DPURE_OWN_CRYPTO builds.
 * In-tree, no dependencies, for src/tls.c (TLS 1.3 client) and src/sign.c (AWS SigV4): SHA-256, SHA-384/512,
 * HMAC, HKDF, AES-128-GCM, X25519, and public-key verification (RSA PKCS#1 v1.5 and PSS, ECDSA on P-256
 * and P-384) over one Montgomery bignum.  Checked against published vectors by `make tls-check`.
 * Secret-dependent code is constant time: AES runs in the hardware AES unit (AES-NI or the Armv8 crypto
 * extension, which every target machine has), GHASH multiplies with masked integer products, and X25519
 * is a fixed ladder with masked swaps.  Verification handles only public values, so the bignum code
 * branches freely. */
#include <sys/random.h>
#include <errno.h>
#include <arpa/inet.h>
static void rand_bytes(u8 *p, size_t n) { while (n) { size_t k = n < 256 ? n : 256; if (getentropy(p, k)) die("getentropy"); p += k; n -= k; } } /* Linux and macOS */
static u32 be32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static u64 be64(const u8 *p) { return (u64)be32(p) << 32 | be32(p + 4); }
static void wbe32(u8 *p, u32 v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void wbe64(u8 *p, u64 v) { wbe32(p, v >> 32); wbe32(p + 4, (u32)v); }

/* ---- SHA-256 */
typedef struct { u32 h[8]; u8 b[64]; u64 n; } OwnSha256;
static const u32 K256[64] = { 0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
#define R32(x, n) ((x) >> (n) | (x) << (32 - (n)))
static void sha256_block(u32 *h, const u8 *p) {
    u32 w[64], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
    for (int i = 0; i < 16; i++) w[i] = be32(p + 4 * i);
    for (int i = 16; i < 64; i++) w[i] = w[i - 16] + (R32(w[i - 15], 7) ^ R32(w[i - 15], 18) ^ w[i - 15] >> 3) + w[i - 7] + (R32(w[i - 2], 17) ^ R32(w[i - 2], 19) ^ w[i - 2] >> 10);
    for (int i = 0; i < 64; i++) { u32 t1 = k + (R32(e, 6) ^ R32(e, 11) ^ R32(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i], t2 = (R32(a, 2) ^ R32(a, 13) ^ R32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        k = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2; }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += k;
}
static void own_sha256_init(OwnSha256 *s) { static const u32 iv[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 }; memcpy(s->h, iv, 32); s->n = 0; }
static void own_sha256_up(OwnSha256 *s, const void *pv, size_t n) {
    const u8 *p = pv; size_t f = s->n & 63; s->n += n;
    if (f) { size_t k = 64 - f < n ? 64 - f : n; memcpy(s->b + f, p, k); p += k; n -= k; if (f + k < 64) return; sha256_block(s->h, s->b); }
    for (; n >= 64; p += 64, n -= 64) sha256_block(s->h, p);
    memcpy(s->b, p, n);
}
static void own_sha256_fin(OwnSha256 *s, u8 *out) { /* s is left as is: a running transcript can be finished more than once */
    OwnSha256 t = *s; u64 bits = t.n * 8; u8 pad[72] = { 0x80 }; size_t f = t.n & 63, pn = (f < 56 ? 56 : 120) - f;
    own_sha256_up(&t, pad, pn); wbe64(pad, bits); own_sha256_up(&t, pad, 8); for (int i = 0; i < 8; i++) wbe32(out + 4 * i, t.h[i]);
}
static void own_sha256(const void *p, size_t n, u8 *out) { OwnSha256 s; own_sha256_init(&s); own_sha256_up(&s, p, n); own_sha256_fin(&s, out); }

/* ---- SHA-512 and SHA-384 (certificate and CertificateVerify signatures) */
typedef struct { u64 h[8]; u8 b[128]; u64 n; int ol; } OwnSha512;
static const u64 K512[80] = { 0x428a2f98d728ae22ULL,0x7137449123ef65cdULL,0xb5c0fbcfec4d3b2fULL,0xe9b5dba58189dbbcULL,0x3956c25bf348b538ULL,0x59f111f1b605d019ULL,0x923f82a4af194f9bULL,0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL,0x12835b0145706fbeULL,0x243185be4ee4b28cULL,0x550c7dc3d5ffb4e2ULL,0x72be5d74f27b896fULL,0x80deb1fe3b1696b1ULL,0x9bdc06a725c71235ULL,0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL,0xefbe4786384f25e3ULL,0x0fc19dc68b8cd5b5ULL,0x240ca1cc77ac9c65ULL,0x2de92c6f592b0275ULL,0x4a7484aa6ea6e483ULL,0x5cb0a9dcbd41fbd4ULL,0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL,0xa831c66d2db43210ULL,0xb00327c898fb213fULL,0xbf597fc7beef0ee4ULL,0xc6e00bf33da88fc2ULL,0xd5a79147930aa725ULL,0x06ca6351e003826fULL,0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL,0x2e1b21385c26c926ULL,0x4d2c6dfc5ac42aedULL,0x53380d139d95b3dfULL,0x650a73548baf63deULL,0x766a0abb3c77b2a8ULL,0x81c2c92e47edaee6ULL,0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL,0xa81a664bbc423001ULL,0xc24b8b70d0f89791ULL,0xc76c51a30654be30ULL,0xd192e819d6ef5218ULL,0xd69906245565a910ULL,0xf40e35855771202aULL,0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL,0x1e376c085141ab53ULL,0x2748774cdf8eeb99ULL,0x34b0bcb5e19b48a8ULL,0x391c0cb3c5c95a63ULL,0x4ed8aa4ae3418acbULL,0x5b9cca4f7763e373ULL,0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL,0x78a5636f43172f60ULL,0x84c87814a1f0ab72ULL,0x8cc702081a6439ecULL,0x90befffa23631e28ULL,0xa4506cebde82bde9ULL,0xbef9a3f7b2c67915ULL,0xc67178f2e372532bULL,
    0xca273eceea26619cULL,0xd186b8c721c0c207ULL,0xeada7dd6cde0eb1eULL,0xf57d4f7fee6ed178ULL,0x06f067aa72176fbaULL,0x0a637dc5a2c898a6ULL,0x113f9804bef90daeULL,0x1b710b35131c471bULL,
    0x28db77f523047d84ULL,0x32caab7b40c72493ULL,0x3c9ebe0a15c9bebcULL,0x431d67c49c100d4cULL,0x4cc5d4becb3e42b6ULL,0x597f299cfc657e2aULL,0x5fcb6fab3ad6faecULL,0x6c44198c4a475817ULL };
#define R64(x, n) ((x) >> (n) | (x) << (64 - (n)))
static void sha512_block(u64 *h, const u8 *p) {
    u64 w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
    for (int i = 0; i < 16; i++) w[i] = be64(p + 8 * i);
    for (int i = 16; i < 80; i++) w[i] = w[i - 16] + (R64(w[i - 15], 1) ^ R64(w[i - 15], 8) ^ w[i - 15] >> 7) + w[i - 7] + (R64(w[i - 2], 19) ^ R64(w[i - 2], 61) ^ w[i - 2] >> 6);
    for (int i = 0; i < 80; i++) { u64 t1 = k + (R64(e, 14) ^ R64(e, 18) ^ R64(e, 41)) + ((e & f) ^ (~e & g)) + K512[i] + w[i], t2 = (R64(a, 28) ^ R64(a, 34) ^ R64(a, 39)) + ((a & b) ^ (a & c) ^ (b & c));
        k = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2; }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += k;
}
static void sha512_init(OwnSha512 *s, int ol) {
    static const u64 iv512[8] = { 0x6a09e667f3bcc908ULL,0xbb67ae8584caa73bULL,0x3c6ef372fe94f82bULL,0xa54ff53a5f1d36f1ULL,0x510e527fade682d1ULL,0x9b05688c2b3e6c1fULL,0x1f83d9abfb41bd6bULL,0x5be0cd19137e2179ULL };
    static const u64 iv384[8] = { 0xcbbb9d5dc1059ed8ULL,0x629a292a367cd507ULL,0x9159015a3070dd17ULL,0x152fecd8f70e5939ULL,0x67332667ffc00b31ULL,0x8eb44a8768581511ULL,0xdb0c2e0d64f98fa7ULL,0x47b5481dbefa4fa4ULL };
    memcpy(s->h, ol == 48 ? iv384 : iv512, 64); s->n = 0; s->ol = ol;
}
static void sha512_up(OwnSha512 *s, const void *pv, size_t n) {
    const u8 *p = pv; size_t f = s->n & 127; s->n += n;
    if (f) { size_t k = 128 - f < n ? 128 - f : n; memcpy(s->b + f, p, k); p += k; n -= k; if (f + k < 128) return; sha512_block(s->h, s->b); }
    for (; n >= 128; p += 128, n -= 128) sha512_block(s->h, p);
    memcpy(s->b, p, n);
}
static void sha512_fin(OwnSha512 *s, u8 *out) {
    OwnSha512 t = *s; u64 bits = t.n * 8; u8 pad[144] = { 0x80 }; size_t f = t.n & 127, pn = (f < 112 ? 112 : 240) - f;
    sha512_up(&t, pad, pn); memset(pad, 0, 8); wbe64(pad + 8, bits); sha512_up(&t, pad, 16); u8 full[64]; for (int i = 0; i < 8; i++) wbe64(full + 8 * i, t.h[i]); memcpy(out, full, t.ol);
}
/* one hash by output length: 32 SHA-256, 48 SHA-384, 64 SHA-512 */
static void own_hash_n(int hl, const void *p, size_t n, u8 *out) { if (hl == 32) { own_sha256(p, n, out); return; } OwnSha512 s; sha512_init(&s, hl); sha512_up(&s, p, n); sha512_fin(&s, out); }

/* ---- MD5 and SHA-1 (RFC 1321, FIPS 180-4).  Broken as hashes; here only for the MACs services still sign with
 * (Patreon's webhooks: HMAC-MD5; HMAC-SHA1) and for checksums formats name (Content-MD5).  alg = output length: 16 or 20. */
typedef struct { u32 h[5]; u8 buf[64]; u64 n; int alg; } OwnMd;
static u32 md_rol(u32 x, int k) { return x << k | x >> (32 - k); }
static void md5_block(u32 *h, const u8 *p) {
    static const u32 K[64] = { 0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391 };
    static const u8 R[16] = { 7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21 };
    u32 w[16], a = h[0], b = h[1], c = h[2], d = h[3]; for (int i = 0; i < 16; i++) w[i] = p[4 * i] | p[4 * i + 1] << 8 | p[4 * i + 2] << 16 | (u32)p[4 * i + 3] << 24;
    for (int i = 0; i < 64; i++) { u32 f; int g, r = i >> 4;
        if (r == 0) f = (b & c) | (~b & d), g = i; else if (r == 1) f = (d & b) | (~d & c), g = (5 * i + 1) & 15; else if (r == 2) f = b ^ c ^ d, g = (3 * i + 5) & 15; else f = c ^ (b | ~d), g = (7 * i) & 15;
        u32 t = d; d = c; c = b; b = b + md_rol(a + f + K[i] + w[g], R[r * 4 + (i & 3)]); a = t; }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
}
static void sha1_block(u32 *h, const u8 *p) {
    u32 w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4]; for (int i = 0; i < 16; i++) w[i] = (u32)p[4 * i] << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 80; i++) w[i] = md_rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    for (int i = 0; i < 80; i++) { u32 f, k;
        if (i < 20) f = (b & c) | (~b & d), k = 0x5a827999; else if (i < 40) f = b ^ c ^ d, k = 0x6ed9eba1; else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8f1bbcdc; else f = b ^ c ^ d, k = 0xca62c1d6;
        u32 t = md_rol(a, 5) + f + e + k + w[i]; e = d; d = c; c = md_rol(b, 30); b = a; a = t; }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}
static void own_md_init(OwnMd *s, int alg) { static const u32 I[5] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0 }; memcpy(s->h, I, 20); s->n = 0; s->alg = alg; }
static void own_md_up(OwnMd *s, const void *v, size_t n) {
    const u8 *p = v; while (n) { size_t o = s->n & 63, k = 64 - o < n ? 64 - o : n; memcpy(s->buf + o, p, k); s->n += k; p += k; n -= k;
        if ((s->n & 63) == 0) { if (s->alg == 16) md5_block(s->h, s->buf); else sha1_block(s->h, s->buf); } }
}
static void own_md_fin(OwnMd *s, u8 *out) {
    u64 bits = s->n * 8; u8 pad[72] = { 0x80 }; size_t k = (s->n & 63) < 56 ? 56 - (s->n & 63) : 120 - (s->n & 63);
    for (int i = 0; i < 8; i++) pad[k + i] = s->alg == 16 ? (u8)(bits >> (8 * i)) : (u8)(bits >> (56 - 8 * i));
    own_md_up(s, pad, k + 8);
    for (int i = 0; i < s->alg; i++) out[i] = s->alg == 16 ? (u8)(s->h[i >> 2] >> (8 * (i & 3))) : (u8)(s->h[i >> 2] >> (24 - 8 * (i & 3)));
}
static void own_md(int alg, const void *p, size_t n, u8 *out) { OwnMd s; own_md_init(&s, alg); own_md_up(&s, p, n); own_md_fin(&s, out); }
static void own_hmac_md(int alg, const u8 *key, size_t kn, const void *m, size_t mn, u8 *out) { /* RFC 2104 */
    u8 k[64] = { 0 }, pad[64], ih[20]; if (kn > 64) own_md(alg, key, kn, k); else memcpy(k, key, kn);
    OwnMd s; for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x36; own_md_init(&s, alg); own_md_up(&s, pad, 64); own_md_up(&s, m, mn); own_md_fin(&s, ih);
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x5c; own_md_init(&s, alg); own_md_up(&s, pad, 64); own_md_up(&s, ih, alg); own_md_fin(&s, out);
}

/* ---- HMAC-SHA256 and HKDF (RFC 2104, RFC 5869) */
static void own_hmac256(const u8 *key, size_t kn, const void *m, size_t mn, u8 *out) {
    u8 k[64] = { 0 }, pad[64], ih[32]; if (kn > 64) own_sha256(key, kn, k); else memcpy(k, key, kn);
    OwnSha256 s; for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x36; own_sha256_init(&s); own_sha256_up(&s, pad, 64); own_sha256_up(&s, m, mn); own_sha256_fin(&s, ih);
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x5c; own_sha256_init(&s); own_sha256_up(&s, pad, 64); own_sha256_up(&s, ih, 32); own_sha256_fin(&s, out);
}
/* HMAC and HKDF over SHA-256 (hl 32), SHA-384 (48) or SHA-512 (64): Lockbox derives its column keys with HKDF-SHA384 */
static void hmac_n(int hl, const u8 *key, size_t kn, const void *m, size_t mn, u8 *out) {
    if (hl == 32) { own_hmac256(key, kn, m, mn, out); return; }
    u8 k[128] = { 0 }, pad[128], ih[64]; if (kn > 128) own_hash_n(hl, key, kn, k); else memcpy(k, key, kn);
    OwnSha512 s; for (int i = 0; i < 128; i++) pad[i] = k[i] ^ 0x36; sha512_init(&s, hl); sha512_up(&s, pad, 128); sha512_up(&s, m, mn); sha512_fin(&s, ih);
    for (int i = 0; i < 128; i++) pad[i] = k[i] ^ 0x5c; sha512_init(&s, hl); sha512_up(&s, pad, 128); sha512_up(&s, ih, hl); sha512_fin(&s, out);
}
static void own_hkdf_n(int hl, const u8 *ikm, size_t in, const u8 *salt, size_t sn, const u8 *info, size_t inn, u8 *out, size_t on) { /* RFC 5869; on <= 255 hl, inn <= 256 */
    u8 prk[64], t[64 + 256 + 1], blk[64]; size_t tn = 0; hmac_n(hl, salt, sn, ikm, in, prk);
    for (u8 c = 1; on; c++) { memcpy(t + tn, info, inn); t[tn + inn] = c; hmac_n(hl, prk, hl, t, tn + inn + 1, blk); size_t k = on < (size_t)hl ? on : (size_t)hl; memcpy(out, blk, k); out += k; on -= k; memcpy(t, blk, hl); tn = hl; }
}
/* ---- scrypt (RFC 7914): PBKDF2-HMAC-SHA256 with one iteration around ROMix over Salsa20/8.  The oracle for the
 * library's EVP_PBE_scrypt; parameters are checked by the caller (scrypt_ok). */
static void own_pbkdf2_1(const u8 *pw, size_t pn, const u8 *s, size_t sn, u8 *out, size_t on) {
    u8 *t = xmalloc(sn + 4), b[32]; memcpy(t, s, sn);
    for (u32 i = 1; on; i++) { t[sn] = i >> 24; t[sn + 1] = i >> 16; t[sn + 2] = i >> 8; t[sn + 3] = i; own_hmac256(pw, pn, t, sn + 4, b);
        size_t k = on < 32 ? on : 32; memcpy(out, b, k); out += k; on -= k; }
    free(t);
}
static void own_salsa8(u32 *B) {
    u32 x[16]; memcpy(x, B, 64);
#define SR(a, b) (((a) << (b)) | ((a) >> (32 - (b))))
    for (int i = 0; i < 8; i += 2) {
        x[4] ^= SR(x[0] + x[12], 7); x[8] ^= SR(x[4] + x[0], 9); x[12] ^= SR(x[8] + x[4], 13); x[0] ^= SR(x[12] + x[8], 18);
        x[9] ^= SR(x[5] + x[1], 7); x[13] ^= SR(x[9] + x[5], 9); x[1] ^= SR(x[13] + x[9], 13); x[5] ^= SR(x[1] + x[13], 18);
        x[14] ^= SR(x[10] + x[6], 7); x[2] ^= SR(x[14] + x[10], 9); x[6] ^= SR(x[2] + x[14], 13); x[10] ^= SR(x[6] + x[2], 18);
        x[3] ^= SR(x[15] + x[11], 7); x[7] ^= SR(x[3] + x[15], 9); x[11] ^= SR(x[7] + x[3], 13); x[15] ^= SR(x[11] + x[7], 18);
        x[1] ^= SR(x[0] + x[3], 7); x[2] ^= SR(x[1] + x[0], 9); x[3] ^= SR(x[2] + x[1], 13); x[0] ^= SR(x[3] + x[2], 18);
        x[6] ^= SR(x[5] + x[4], 7); x[7] ^= SR(x[6] + x[5], 9); x[4] ^= SR(x[7] + x[6], 13); x[5] ^= SR(x[4] + x[7], 18);
        x[11] ^= SR(x[10] + x[9], 7); x[8] ^= SR(x[11] + x[10], 9); x[9] ^= SR(x[8] + x[11], 13); x[10] ^= SR(x[9] + x[8], 18);
        x[12] ^= SR(x[15] + x[14], 7); x[13] ^= SR(x[12] + x[15], 9); x[14] ^= SR(x[13] + x[12], 13); x[15] ^= SR(x[14] + x[13], 18); }
#undef SR
    for (int i = 0; i < 16; i++) B[i] += x[i];
}
static void own_blockmix(u32 *B, u32 *Y, int r) { /* B (2r 64-byte blocks) -> even outputs then odd ones */
    u32 X[16]; memcpy(X, B + (2 * r - 1) * 16, 64);
    for (int i = 0; i < 2 * r; i++) { for (int k = 0; k < 16; k++) X[k] ^= B[i * 16 + k]; own_salsa8(X); memcpy(Y + ((i & 1) * r + i / 2) * 16, X, 64); }
    memcpy(B, Y, 128 * r);
}
static void own_scrypt(const u8 *pw, size_t pn, const u8 *salt, size_t sn, int ln, int r, int p, u8 *out, size_t on) {
    size_t N = (size_t)1 << ln, w = 32 * r; u8 *b = xmalloc(128 * r * p); u32 *V = xmalloc(128 * r * N), *X = xmalloc(128 * r), *Y = xmalloc(128 * r);
    own_pbkdf2_1(pw, pn, salt, sn, b, 128 * r * p); /* both targets are little-endian: the block is its words */
    for (int q = 0; q < p; q++) { memcpy(X, b + 128 * r * q, 128 * r);
        for (size_t i = 0; i < N; i++) { memcpy(V + i * w, X, 128 * r); own_blockmix(X, Y, r); }
        for (size_t i = 0; i < N; i++) { size_t j = X[(2 * r - 1) * 16] & (N - 1); for (size_t k = 0; k < w; k++) X[k] ^= V[j * w + k]; own_blockmix(X, Y, r); }
        memcpy(b + 128 * r * q, X, 128 * r); }
    own_pbkdf2_1(pw, pn, b, 128 * r * p, out, on);
    memset(V, 0, 128 * r * N); memset(b, 0, 128 * r * p); free(V); free(b); free(X); free(Y);
}
static void hkdf_extract(const u8 *salt, size_t sn, const u8 *ikm, size_t in, u8 *prk) { own_hmac256(salt, sn, ikm, in, prk); }
static void hkdf_expand(const u8 *prk, const u8 *info, size_t inn, u8 *out, size_t on) {
    u8 t[32 + 256 + 1], prev[32]; size_t tn = 0;
    for (u8 c = 1; on; c++) { size_t m = 0; if (c > 1) { memcpy(t, prev, 32); m = 32; } memcpy(t + m, info, inn); m += inn; t[m++] = c;
        own_hmac256(prk, 32, t, m, prev); size_t k = on < 32 ? on : 32; memcpy(out + tn, prev, k); tn += k; on -= k; }
}
static void hkdf_label(const u8 *secret, const char *label, const u8 *ctx, size_t cn, u8 *out, size_t on) { /* TLS 1.3 HKDF-Expand-Label */
    u8 info[2 + 1 + 6 + 32 + 1 + 64]; size_t ln = strlen(label), n = 0;
    info[n++] = on >> 8; info[n++] = on; info[n++] = 6 + ln; memcpy(info + n, "tls13 ", 6); n += 6; memcpy(info + n, label, ln); n += ln;
    info[n++] = cn; memcpy(info + n, ctx, cn); n += cn; hkdf_expand(secret, info, n, out, on);
}

/* ---- AES-128 and AES-256 in the hardware AES unit */
#if defined(__x86_64__)
#include <immintrin.h>
typedef struct { __m128i rk[15]; int nr; } Aes; /* nr: 10 rounds for a 16-byte key, 14 for a 32-byte one */
#define AES_ATTR __attribute__((target("aes,sse4.1")))
AES_ATTR static __m128i aes_mix(__m128i k, __m128i t) { k = _mm_xor_si128(k, _mm_slli_si128(k, 4)); k = _mm_xor_si128(k, _mm_slli_si128(k, 4)); return _mm_xor_si128(_mm_xor_si128(k, _mm_slli_si128(k, 4)), t); }
#define AES_EXP(i, rc) { k = aes_mix(k, _mm_shuffle_epi32(_mm_aeskeygenassist_si128(k, rc), 0xff)); a->rk[i] = k; }
AES_ATTR static void aes_init(Aes *a, const u8 *key) {
    __m128i k = _mm_loadu_si128((const __m128i *)key); a->rk[0] = k; a->nr = 10;
    AES_EXP(1, 0x01) AES_EXP(2, 0x02) AES_EXP(3, 0x04) AES_EXP(4, 0x08) AES_EXP(5, 0x10) AES_EXP(6, 0x20) AES_EXP(7, 0x40) AES_EXP(8, 0x80) AES_EXP(9, 0x1b) AES_EXP(10, 0x36)
}
/* AES-256: round keys alternate between RotWord+SubWord+rcon of the odd key (0xff lane) and SubWord alone of the even one (0xaa) */
#define AES_EXP2(i, rc) { k = aes_mix(k, _mm_shuffle_epi32(_mm_aeskeygenassist_si128(l, rc), 0xff)); a->rk[i] = k; if (i < 14) { l = aes_mix(l, _mm_shuffle_epi32(_mm_aeskeygenassist_si128(k, 0), 0xaa)); a->rk[i + 1] = l; } }
AES_ATTR static void aes_init256(Aes *a, const u8 *key) {
    __m128i k = _mm_loadu_si128((const __m128i *)key), l = _mm_loadu_si128((const __m128i *)(key + 16)); a->rk[0] = k; a->rk[1] = l; a->nr = 14;
    AES_EXP2(2, 0x01) AES_EXP2(4, 0x02) AES_EXP2(6, 0x04) AES_EXP2(8, 0x08) AES_EXP2(10, 0x10) AES_EXP2(12, 0x20) AES_EXP2(14, 0x40)
}
AES_ATTR static void aes_enc(const Aes *a, const u8 *in, u8 *out) {
    __m128i b = _mm_xor_si128(_mm_loadu_si128((const __m128i *)in), a->rk[0]);
    for (int r = 1; r < a->nr; r++) b = _mm_aesenc_si128(b, a->rk[r]);
    _mm_storeu_si128((__m128i *)out, _mm_aesenclast_si128(b, a->rk[a->nr]));
}
#elif defined(__aarch64__)
#include <arm_neon.h>
typedef struct { uint8x16_t rk[15]; int nr; } Aes;
#if defined(__clang__)
#define AES_ATTR __attribute__((target("aes")))
#else
#define AES_ATTR __attribute__((target("+crypto")))
#endif
AES_ATTR static u32 aes_subword(u32 w) { return vgetq_lane_u32(vreinterpretq_u32_u8(vaeseq_u8(vreinterpretq_u8_u32(vdupq_n_u32(w)), vdupq_n_u8(0))), 0); } /* every column equal, so ShiftRows is the identity */
AES_ATTR static void aes_init_nk(Aes *a, const u8 *key, int nk) { /* FIPS 197 key expansion, nk 4 or 8 words */
    static const u8 rc[10] = { 1, 2, 4, 8, 16, 32, 64, 128, 0x1b, 0x36 }; u32 w[60]; int nr = nk + 6, nw = 4 * (nr + 1); memcpy(w, key, 4 * nk);
    for (int i = nk; i < nw; i++) { u32 t = w[i - 1]; if (i % nk == 0) t = aes_subword(t >> 8 | t << 24) ^ rc[i / nk - 1]; else if (nk > 6 && i % nk == 4) t = aes_subword(t); w[i] = w[i - nk] ^ t; }
    for (int r = 0; r <= nr; r++) a->rk[r] = vld1q_u8((const u8 *)(w + 4 * r));
    a->nr = nr;
}
static void aes_init(Aes *a, const u8 *key) { aes_init_nk(a, key, 4); }
static void aes_init256(Aes *a, const u8 *key) { aes_init_nk(a, key, 8); }
AES_ATTR static void aes_enc(const Aes *a, const u8 *in, u8 *out) {
    uint8x16_t b = vld1q_u8(in);
    for (int r = 0; r < a->nr - 1; r++) b = vaesmcq_u8(vaeseq_u8(b, a->rk[r]));
    vst1q_u8(out, veorq_u8(vaeseq_u8(b, a->rk[a->nr - 1]), a->rk[a->nr]));
}
#else
#error "AES needs AES-NI or the Armv8 crypto extension"
#endif

/* ---- GHASH with masked integer multiplies (constant time; after BearSSL's ctmul64) */
static u64 bmul64(u64 x, u64 y) {
    u64 x0 = x & 0x1111111111111111ULL, x1 = x & 0x2222222222222222ULL, x2 = x & 0x4444444444444444ULL, x3 = x & 0x8888888888888888ULL;
    u64 y0 = y & 0x1111111111111111ULL, y1 = y & 0x2222222222222222ULL, y2 = y & 0x4444444444444444ULL, y3 = y & 0x8888888888888888ULL;
    u64 z0 = (x0 * y0) ^ (x1 * y3) ^ (x2 * y2) ^ (x3 * y1), z1 = (x0 * y1) ^ (x1 * y0) ^ (x2 * y3) ^ (x3 * y2);
    u64 z2 = (x0 * y2) ^ (x1 * y1) ^ (x2 * y0) ^ (x3 * y3), z3 = (x0 * y3) ^ (x1 * y2) ^ (x2 * y1) ^ (x3 * y0);
    return (z0 & 0x1111111111111111ULL) | (z1 & 0x2222222222222222ULL) | (z2 & 0x4444444444444444ULL) | (z3 & 0x8888888888888888ULL);
}
static u64 rev64(u64 x) {
#define RMS(m, s) x = ((x & (u64)(m)) << (s)) | ((x >> (s)) & (u64)(m));
    RMS(0x5555555555555555ULL, 1) RMS(0x3333333333333333ULL, 2) RMS(0x0F0F0F0F0F0F0F0FULL, 4) RMS(0x00FF00FF00FF00FFULL, 8) RMS(0x0000FFFF0000FFFFULL, 16)
#undef RMS
    return (x << 32) | (x >> 32);
}
#if defined(__x86_64__)
/* carry-less multiply in the bit-reflected field (Intel's GCM white paper, algorithm 5): 4 clmuls, a shift, a reduction */
__attribute__((target("pclmul,sse4.1,ssse3"))) static void ghash_clmul(u8 *yb, const u8 *hb, const u8 *p, size_t n) {
    const __m128i bs = _mm_set_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
    __m128i y = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)yb), bs), h = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)hb), bs);
    for (; n; ) { u8 blk[16]; const u8 *s = p; if (n < 16) { memset(blk, 0, 16); memcpy(blk, p, n); s = blk; n = 0; } else { p += 16; n -= 16; }
        __m128i a = _mm_xor_si128(y, _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)s), bs));
        __m128i t3 = _mm_clmulepi64_si128(a, h, 0x00), t4 = _mm_clmulepi64_si128(a, h, 0x10), t5 = _mm_clmulepi64_si128(a, h, 0x01), t6 = _mm_clmulepi64_si128(a, h, 0x11), t7, t8, t9, t2;
        t4 = _mm_xor_si128(t4, t5); t5 = _mm_slli_si128(t4, 8); t4 = _mm_srli_si128(t4, 8); t3 = _mm_xor_si128(t3, t5); t6 = _mm_xor_si128(t6, t4);
        t7 = _mm_srli_epi32(t3, 31); t8 = _mm_srli_epi32(t6, 31); t3 = _mm_slli_epi32(t3, 1); t6 = _mm_slli_epi32(t6, 1);
        t9 = _mm_srli_si128(t7, 12); t8 = _mm_slli_si128(t8, 4); t7 = _mm_slli_si128(t7, 4); t3 = _mm_or_si128(t3, t7); t6 = _mm_or_si128(t6, t8); t6 = _mm_or_si128(t6, t9);
        t7 = _mm_slli_epi32(t3, 31); t8 = _mm_slli_epi32(t3, 30); t9 = _mm_slli_epi32(t3, 25); t7 = _mm_xor_si128(t7, t8); t7 = _mm_xor_si128(t7, t9);
        t8 = _mm_srli_si128(t7, 4); t7 = _mm_slli_si128(t7, 12); t3 = _mm_xor_si128(t3, t7);
        t2 = _mm_srli_epi32(t3, 1); t4 = _mm_srli_epi32(t3, 2); t5 = _mm_srli_epi32(t3, 7); t2 = _mm_xor_si128(t2, t4); t2 = _mm_xor_si128(t2, t5); t2 = _mm_xor_si128(t2, t8);
        t3 = _mm_xor_si128(t3, t2); y = _mm_xor_si128(t6, t3); }
    _mm_storeu_si128((__m128i *)yb, _mm_shuffle_epi8(y, bs));
}
#endif
static void ghash_ct(u8 *yb, const u8 *hb, const u8 *p, size_t n) {
    u64 y1 = be64(yb), y0 = be64(yb + 8), h1 = be64(hb), h0 = be64(hb + 8), h0r = rev64(h0), h1r = rev64(h1), h2 = h0 ^ h1, h2r = h0r ^ h1r;
    for (; n; ) { u8 blk[16]; const u8 *s = p; if (n < 16) { memset(blk, 0, 16); memcpy(blk, p, n); s = blk; n = 0; } else { p += 16; n -= 16; }
        y1 ^= be64(s); y0 ^= be64(s + 8);
        u64 y0r = rev64(y0), y1r = rev64(y1), y2 = y0 ^ y1, y2r = y0r ^ y1r;
        u64 z0 = bmul64(y0, h0), z1 = bmul64(y1, h1), z2 = bmul64(y2, h2), z0h = bmul64(y0r, h0r), z1h = bmul64(y1r, h1r), z2h = bmul64(y2r, h2r);
        z2 ^= z0 ^ z1; z2h ^= z0h ^ z1h; z0h = rev64(z0h) >> 1; z1h = rev64(z1h) >> 1; z2h = rev64(z2h) >> 1;
        u64 v0 = z0, v1 = z0h ^ z2, v2 = z1 ^ z2h, v3 = z1h;
        v3 = (v3 << 1) | (v2 >> 63); v2 = (v2 << 1) | (v1 >> 63); v1 = (v1 << 1) | (v0 >> 63); v0 = v0 << 1;
        v2 ^= v0 ^ (v0 >> 1) ^ (v0 >> 2) ^ (v0 >> 7); v1 ^= (v0 << 63) ^ (v0 << 62) ^ (v0 << 57);
        v3 ^= v1 ^ (v1 >> 1) ^ (v1 >> 2) ^ (v1 >> 7); v2 ^= (v1 << 63) ^ (v1 << 62) ^ (v1 << 57);
        y0 = v2; y1 = v3; }
    wbe64(yb, y1); wbe64(yb + 8, y0);
}
#if defined(__x86_64__)
static void ghash(u8 *yb, const u8 *hb, const u8 *p, size_t n) { static int hw = -1; if (hw < 0) hw = __builtin_cpu_supports("pclmul"); if (hw) ghash_clmul(yb, hb, p, n); else ghash_ct(yb, hb, p, n); }
#else
#define ghash ghash_ct
#endif

/* ---- AES-GCM with a 12-byte nonce and 16-byte tag (the TLS 1.3 record cipher) */
typedef struct { Aes aes; u8 h[16]; } OwnGcm;
static void own_gcm_init(OwnGcm *g, const u8 *key) { u8 z[16] = { 0 }; aes_init(&g->aes, key); aes_enc(&g->aes, z, g->h); }
static void own_gcm_init256(OwnGcm *g, const u8 *key) { u8 z[16] = { 0 }; aes_init256(&g->aes, key); aes_enc(&g->aes, z, g->h); } /* AES-256-GCM: encrypted fields, Lockbox */
static void gcm_ctr(const OwnGcm *g, const u8 *iv, const u8 *in, u8 *out, size_t n) {
    u8 ctr[16], ks[16]; memcpy(ctr, iv, 12);
    for (u32 c = 2; n; c++) { wbe32(ctr + 12, c); aes_enc(&g->aes, ctr, ks); size_t k = n < 16 ? n : 16; for (size_t i = 0; i < k; i++) out[i] = in[i] ^ ks[i]; in += k; out += k; n -= k; }
}
static void gcm_tag(const OwnGcm *g, const u8 *iv, const u8 *aad, size_t an, const u8 *c, size_t cn, u8 *tag) {
    u8 y[16] = { 0 }, lens[16], j0[16], ek[16]; ghash(y, g->h, aad, an); ghash(y, g->h, c, cn); wbe64(lens, (u64)an * 8); wbe64(lens + 8, (u64)cn * 8); ghash(y, g->h, lens, 16);
    memcpy(j0, iv, 12); wbe32(j0 + 12, 1); aes_enc(&g->aes, j0, ek); for (int i = 0; i < 16; i++) tag[i] = y[i] ^ ek[i];
}
static void own_gcm_seal(const OwnGcm *g, const u8 *iv, const u8 *aad, size_t an, const u8 *in, size_t n, u8 *out) { gcm_ctr(g, iv, in, out, n); gcm_tag(g, iv, aad, an, out, n, out + n); }
static int own_gcm_open(const OwnGcm *g, const u8 *iv, const u8 *aad, size_t an, const u8 *in, size_t n, u8 *out) { /* n includes the tag; 0 if it does not verify */
    if (n < 16) return 0; u8 t[16]; gcm_tag(g, iv, aad, an, in, n - 16, t); u8 d = 0; for (int i = 0; i < 16; i++) d |= t[i] ^ in[n - 16 + i];
    if (d) return 0; gcm_ctr(g, iv, in, out, n - 16); return 1;
}

/* ---- X25519 (RFC 7748), five 51-bit limbs */
typedef u64 fe[5];
typedef unsigned __int128 u128;
#define M51 0x7ffffffffffffULL
static void fe_carry(fe r) { for (int k = 0; k < 2; k++) { for (int i = 0; i < 4; i++) { r[i + 1] += r[i] >> 51; r[i] &= M51; } r[0] += 19 * (r[4] >> 51); r[4] &= M51; } }
static void fe_add(fe r, const fe a, const fe b) { for (int i = 0; i < 5; i++) r[i] = a[i] + b[i]; }
static void fe_sub(fe r, const fe a, const fe b) { /* a + 2p - b, inputs below 2^52 */
    r[0] = a[0] + 0xfffffffffffdaULL - b[0]; for (int i = 1; i < 5; i++) r[i] = a[i] + 0xffffffffffffeULL - b[i]; fe_carry(r); }
static void fe_mul(fe r, const fe a, const fe b) {
    u64 b19[5]; for (int i = 0; i < 5; i++) b19[i] = 19 * b[i]; u128 t[5];
    t[0] = (u128)a[0] * b[0] + (u128)a[1] * b19[4] + (u128)a[2] * b19[3] + (u128)a[3] * b19[2] + (u128)a[4] * b19[1];
    t[1] = (u128)a[0] * b[1] + (u128)a[1] * b[0] + (u128)a[2] * b19[4] + (u128)a[3] * b19[3] + (u128)a[4] * b19[2];
    t[2] = (u128)a[0] * b[2] + (u128)a[1] * b[1] + (u128)a[2] * b[0] + (u128)a[3] * b19[4] + (u128)a[4] * b19[3];
    t[3] = (u128)a[0] * b[3] + (u128)a[1] * b[2] + (u128)a[2] * b[1] + (u128)a[3] * b[0] + (u128)a[4] * b19[4];
    t[4] = (u128)a[0] * b[4] + (u128)a[1] * b[3] + (u128)a[2] * b[2] + (u128)a[3] * b[1] + (u128)a[4] * b[0];
    for (int i = 0; i < 4; i++) { t[i + 1] += (u64)(t[i] >> 51); t[i] &= M51; }
    u64 c = (u64)(t[4] >> 51); t[4] &= M51; for (int i = 0; i < 5; i++) r[i] = (u64)t[i]; r[0] += 19 * c; fe_carry(r);
}
static void fe_mul_small(fe r, const fe a, u64 s) { u128 c = 0; for (int i = 0; i < 5; i++) { c += (u128)a[i] * s; r[i] = (u64)c & M51; c >>= 51; } r[0] += 19 * (u64)c; fe_carry(r); }
static void fe_cswap(fe a, fe b, u64 s) { u64 m = 0 - s; for (int i = 0; i < 5; i++) { u64 t = m & (a[i] ^ b[i]); a[i] ^= t; b[i] ^= t; } }
static void fe_frombytes(fe r, const u8 *s) {
    u64 w[4]; for (int i = 0; i < 4; i++) { w[i] = 0; for (int j = 7; j >= 0; j--) w[i] = w[i] << 8 | s[8 * i + j]; } w[3] &= 0x7fffffffffffffffULL;
    r[0] = w[0] & M51; r[1] = (w[0] >> 51 | w[1] << 13) & M51; r[2] = (w[1] >> 38 | w[2] << 26) & M51; r[3] = (w[2] >> 25 | w[3] << 39) & M51; r[4] = w[3] >> 12;
}
static void fe_tobytes(u8 *s, const fe a) {
    fe t; memcpy(t, a, sizeof t); fe_carry(t);
    u64 q = (t[0] + 19) >> 51; q = (t[1] + q) >> 51; q = (t[2] + q) >> 51; q = (t[3] + q) >> 51; q = (t[4] + q) >> 51; /* 1 iff t >= p */
    t[0] += 19 * q; for (int i = 0; i < 4; i++) { t[i + 1] += t[i] >> 51; t[i] &= M51; } t[4] &= M51;
    u64 w[4] = { t[0] | t[1] << 51, t[1] >> 13 | t[2] << 38, t[2] >> 26 | t[3] << 25, t[3] >> 39 | t[4] << 12 };
    for (int i = 0; i < 4; i++) for (int j = 0; j < 8; j++) s[8 * i + j] = w[i] >> (8 * j);
}
static void x25519(u8 *out, const u8 *scalar, const u8 *point) {
    u8 k[32]; memcpy(k, scalar, 32); k[0] &= 248; k[31] &= 127; k[31] |= 64;
    fe x1, x2 = { 1 }, z2 = { 0 }, x3, z3 = { 1 }, a, aa, b, bb, e, c, d, da, cb, t; fe_frombytes(x1, point); memcpy(x3, x1, sizeof x3); u64 sw = 0;
    for (int i = 254; i >= 0; i--) { u64 bit = (k[i >> 3] >> (i & 7)) & 1; sw ^= bit; fe_cswap(x2, x3, sw); fe_cswap(z2, z3, sw); sw = bit;
        fe_add(a, x2, z2); fe_carry(a); fe_mul(aa, a, a); fe_sub(b, x2, z2); fe_mul(bb, b, b); fe_sub(e, aa, bb);
        fe_add(c, x3, z3); fe_carry(c); fe_sub(d, x3, z3); fe_mul(da, d, a); fe_mul(cb, c, b);
        fe_add(t, da, cb); fe_carry(t); fe_mul(x3, t, t); fe_sub(t, da, cb); fe_mul(t, t, t); fe_mul(z3, x1, t);
        fe_mul(x2, aa, bb); fe_mul_small(t, e, 121665); fe_add(t, aa, t); fe_carry(t); fe_mul(z2, e, t); }
    fe_cswap(x2, x3, sw); fe_cswap(z2, z3, sw);
    fe r = { 1 }; for (int i = 254; i >= 0; i--) { fe_mul(r, r, r); if (i != 2 && i != 4) fe_mul(r, r, z2); } /* z^(p-2), p-2 = 2^255-21: every bit set but 2 and 4 */
    fe_mul(x2, x2, r); fe_tobytes(out, x2);
}

/* ---- Ed25519 verification (RFC 8032, cofactorless, canonical encodings only), on the field above: the oracle of
 * src/foreign.c's ed25519_verify.  Points are extended (X:Y:Z:T), x = X/Z, y = Y/Z, xy = T/Z; public data only. */
typedef struct { fe x, y, z, t; } Ge;
static void fe_powb(fe r, const fe a, int hi, u64 lo5) { /* a^e, e = 2^hi - 32 + lo5 (all ones above the low five bits) */
    fe x = { 1 }; for (int i = hi - 1; i >= 0; i--) { fe_mul(x, x, x); if (i >= 5 || (lo5 >> i & 1)) fe_mul(x, x, a); } memcpy(r, x, sizeof x); }
static int fe_same(const fe a, const fe b) { u8 x[32], y[32]; fe_tobytes(x, a); fe_tobytes(y, b); return !memcmp(x, y, 32); }
static void ge_add(Ge *r, const Ge *p, const Ge *q, const fe d2) { /* complete: also doubles */
    fe a, b, c, d, e, f, g, h, s, t; fe_sub(s, p->y, p->x); fe_sub(t, q->y, q->x); fe_mul(a, s, t); fe_add(s, p->y, p->x); fe_carry(s); fe_add(t, q->y, q->x); fe_carry(t); fe_mul(b, s, t);
    fe_mul(c, p->t, d2); fe_mul(c, c, q->t); fe_mul(d, p->z, q->z); fe_add(d, d, d); fe_carry(d);
    fe_sub(e, b, a); fe_sub(f, d, c); fe_add(g, d, c); fe_carry(g); fe_add(h, b, a); fe_carry(h);
    fe_mul(r->x, e, f); fe_mul(r->y, g, h); fe_mul(r->z, f, g); fe_mul(r->t, e, h); }
static int ge_decode(Ge *r, const u8 *s, const fe d) { /* 0 unless s encodes a point canonically */
    u8 c[32], y8[32]; memcpy(c, s, 32); c[31] &= 127; fe one = { 1 }, zero = { 0 }, y, u, v, v3, x, t; fe_frombytes(y, c); fe_tobytes(y8, y); if (memcmp(c, y8, 32)) return 0;
    fe_mul(t, y, y); fe_sub(u, t, one); fe_mul(v, t, d); fe_add(v, v, one); fe_carry(v); fe_mul(v3, v, v); fe_mul(v3, v3, v);
    fe_mul(x, v3, v3); fe_mul(x, x, v); fe_mul(x, x, u); fe_powb(x, x, 252, 29); fe_mul(x, x, v3); fe_mul(x, x, u); /* u v^3 (u v^7)^((p-5)/8), (p-5)/8 = 2^252 - 3 */
    fe_mul(t, x, x); fe_mul(t, t, v); if (!fe_same(t, u)) { fe nu, two = { 2 }, i; fe_sub(nu, zero, u); if (!fe_same(t, nu)) return 0; fe_powb(i, two, 253, 27); fe_mul(x, x, i); } /* sqrt(-1) = 2^((p-1)/4), 2^253 - 5 */
    u8 x8[32]; fe_tobytes(x8, x); if (fe_same(x, zero) && s[31] >> 7) return 0; if ((x8[0] & 1) != s[31] >> 7) fe_sub(x, zero, x);
    memcpy(r->x, x, sizeof x); memcpy(r->y, y, sizeof y); memcpy(r->z, one, sizeof one); fe_mul(r->t, x, y); return 1; }
static int own_ed25519_verify(const u8 *pub, const u8 *msg, size_t mn, const u8 *sig) {
    static const u8 L[32] = { 0xed,0xd3,0xf5,0x5c,0x1a,0x63,0x12,0x58,0xd6,0x9c,0xf7,0xa2,0xde,0xf9,0xde,0x14,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0x10 };
    int lt = 0; for (int i = 31; i >= 0 && !lt; i--) { if (sig[32 + i] > L[i]) return 0; lt = sig[32 + i] < L[i]; } if (!lt) return 0;
    fe d, d2, t, u, one = { 1 }, zero = { 0 }; fe k = { 121665 }, k1 = { 121666 }; fe_powb(t, k1, 255, 11); fe_sub(u, zero, k); fe_mul(d, u, t); fe_add(d2, d, d); fe_carry(d2); /* d = -121665/121666; p-2 = 2^255 - 21 */
    Ge A, B, Q; if (!ge_decode(&A, pub, d)) return 0; u8 b8[32]; memset(b8, 0x66, 32); b8[0] = 0x58; if (!ge_decode(&B, b8, d)) return 0; /* y = 4/5, x even */
    fe_sub(A.x, zero, A.x); fe_sub(A.t, zero, A.t);
    OwnSha512 S; u8 h[64], r[33] = { 0 }; sha512_init(&S, 64); sha512_up(&S, sig, 32); sha512_up(&S, pub, 32); sha512_up(&S, msg, mn); sha512_fin(&S, h);
    for (int i = 511; i >= 0; i--) { int c = h[i >> 3] >> (i & 7) & 1; for (int j = 0; j < 33; j++) { int x = r[j] << 1 | c; r[j] = (u8)x; c = x >> 8; } /* h mod L, bit by bit */
        int ge = r[32] != 0; if (!ge) { ge = 1; for (int j = 31; j >= 0; j--) if (r[j] != L[j]) { ge = r[j] > L[j]; break; } }
        if (ge) { int b = 0; for (int j = 0; j < 33; j++) { int x = r[j] - (j < 32 ? L[j] : 0) - b; r[j] = (u8)x; b = x < 0; } } }
    memset(&Q, 0, sizeof Q); Q.y[0] = Q.z[0] = 1;
    for (int i = 255; i >= 0; i--) { ge_add(&Q, &Q, &Q, d2); if (sig[32 + (i >> 3)] >> (i & 7) & 1) ge_add(&Q, &Q, &B, d2); if (r[i >> 3] >> (i & 7) & 1) ge_add(&Q, &Q, &A, d2); }
    fe zi, x, y; fe_powb(zi, Q.z, 255, 11); fe_mul(x, Q.x, zi); fe_mul(y, Q.y, zi); (void)one; u8 o[32], x8[32]; fe_tobytes(o, y); fe_tobytes(x8, x); o[31] |= (x8[0] & 1) << 7; return !memcmp(o, sig, 32);
}

/* ---- bignum: Montgomery arithmetic on 32-bit limbs, for public-key verification (public data only) */
#define BN 130 /* limbs: up to 4096-bit moduli, plus slack */
typedef struct { int k; u32 n[BN], rr[BN], one[BN], n0; } Mont;
static void bn_from(u32 *r, int k, const u8 *p, size_t n) { memset(r, 0, k * 4); for (size_t i = 0; i < n; i++) { size_t b = n - 1 - i; if (b / 4 < (size_t)k) r[b / 4] |= (u32)p[i] << (8 * (b % 4)); } }
static void bn_to(u8 *p, size_t n, const u32 *a, int k) { for (size_t i = 0; i < n; i++) { size_t b = n - 1 - i; p[i] = b / 4 < (size_t)k ? a[b / 4] >> (8 * (b % 4)) : 0; } }
static int bn_cmp(const u32 *a, const u32 *b, int k) { for (int i = k - 1; i >= 0; i--) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1; return 0; }
static u32 bn_sub(u32 *r, const u32 *a, const u32 *b, int k) { i64 c = 0; for (int i = 0; i < k; i++) { c += (i64)a[i] - b[i]; r[i] = (u32)c; c >>= 32; } return (u32)(c & 1); }
static u32 bn_add(u32 *r, const u32 *a, const u32 *b, int k) { u64 c = 0; for (int i = 0; i < k; i++) { c += (u64)a[i] + b[i]; r[i] = (u32)c; c >>= 32; } return (u32)c; }
static int bn_zero(const u32 *a, int k) { for (int i = 0; i < k; i++) if (a[i]) return 0; return 1; }
static void mont_mul(const Mont *m, u32 *r, const u32 *a, const u32 *b) { /* r = a b R^-1 mod n, CIOS */
    int k = m->k; u32 t[BN + 2] = { 0 };
    for (int i = 0; i < k; i++) { u64 c = 0;
        for (int j = 0; j < k; j++) { c += (u64)t[j] + (u64)a[j] * b[i]; t[j] = (u32)c; c >>= 32; }
        c += t[k]; t[k] = (u32)c; t[k + 1] = (u32)(c >> 32);
        u32 q = t[0] * m->n0; c = ((u64)t[0] + (u64)q * m->n[0]) >> 32;
        for (int j = 1; j < k; j++) { c += (u64)t[j] + (u64)q * m->n[j]; t[j - 1] = (u32)c; c >>= 32; }
        c += t[k]; t[k - 1] = (u32)c; t[k] = t[k + 1] + (u32)(c >> 32); }
    u32 s[BN + 2], bw = bn_sub(s, t, m->n, k), mk = 0 - ((t[k] != 0) | (bw ^ 1)); /* masked, so a private exponent (RSA signing) leaks nothing here */
    for (int i = 0; i < k; i++) r[i] = (t[i] & ~mk) | (s[i] & mk);
}
static int mont_init(Mont *m, const u8 *n, size_t nn) { /* n odd, big-endian; 0 if unusable */
    while (nn && !*n) { n++; nn--; } if (!nn || nn > 4 * (BN - 2) || !(n[nn - 1] & 1)) return 0;
    m->k = (nn + 3) / 4; bn_from(m->n, m->k, n, nn); u32 x = 1; for (int i = 0; i < 5; i++) x *= 2 - m->n[0] * x; m->n0 = -x;
    u32 *r = m->rr; memset(r, 0, sizeof m->rr); r[0] = 1; /* R^2 mod n by doubling 1, 64k times */
    for (int i = 0; i < 64 * m->k; i++) { u32 top = r[m->k - 1] >> 31; for (int j = m->k - 1; j > 0; j--) r[j] = r[j] << 1 | r[j - 1] >> 31; r[0] <<= 1; if (top || bn_cmp(r, m->n, m->k) >= 0) bn_sub(r, r, m->n, m->k); }
    u32 o[BN] = { 1 }; mont_mul(m, m->one, o, m->rr); return 1;
}
static void mont_pow(const Mont *m, u32 *r, const u32 *a, const u8 *e, size_t en) { /* r = a^e, all in Montgomery form */
    u32 x[BN]; memcpy(x, m->one, m->k * 4);
    for (size_t i = 0; i < en; i++) for (int b = 7; b >= 0; b--) { mont_mul(m, x, x, x); if (e[i] >> b & 1) mont_mul(m, x, x, a); }
    memcpy(r, x, m->k * 4);
}
static int rsa_public(const u8 *n, size_t nn, const u8 *e, size_t en, const u8 *sig, size_t sn, u8 *em, size_t *emn) { /* em = sig^e mod n, k bytes */
    Mont m; if (!mont_init(&m, n, nn)) return 0; while (nn && !*n) { n++; nn--; }
    if (sn != nn) return 0; u32 s[BN], x[BN]; bn_from(s, m.k, sig, sn); if (bn_cmp(s, m.n, m.k) >= 0) return 0;
    mont_mul(&m, x, s, m.rr); mont_pow(&m, x, x, e, en); u32 o[BN] = { 1 }; mont_mul(&m, x, x, o); bn_to(em, nn, x, m.k); *emn = nn; return 1;
}
static const u8 *digest_info(int hl, size_t *n) {
    static const u8 d256[] = { 0x30,0x31,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x01,0x05,0x00,0x04,0x20 };
    static const u8 d384[] = { 0x30,0x41,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x02,0x05,0x00,0x04,0x30 };
    static const u8 d512[] = { 0x30,0x51,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x03,0x05,0x00,0x04,0x40 };
    *n = 19; return hl == 32 ? d256 : hl == 48 ? d384 : d512;
}
static int own_rsa_pkcs1_verify(const u8 *n, size_t nn, const u8 *e, size_t en, int hl, const u8 *hash, const u8 *sig, size_t sn) {
    u8 em[4 * BN]; size_t k; if (!rsa_public(n, nn, e, en, sig, sn, em, &k)) return 0;
    size_t dn; const u8 *di = digest_info(hl, &dn); if (k < dn + hl + 11) return 0; size_t ps = k - 3 - dn - hl;
    if (em[0] != 0 || em[1] != 1 || em[2 + ps] != 0) return 0; for (size_t i = 0; i < ps; i++) if (em[2 + i] != 0xff) return 0;
    return !memcmp(em + 3 + ps, di, dn) && !memcmp(em + 3 + ps + dn, hash, hl);
}
static int own_rsa_pss_verify(const u8 *n, size_t nn, const u8 *e, size_t en, int hl, const u8 *hash, const u8 *sig, size_t sn) { /* RFC 8017 EMSA-PSS, MGF1 with the same hash */
    u8 em[4 * BN]; size_t k; if (!rsa_public(n, nn, e, en, sig, sn, em, &k)) return 0;
    while (nn && !*n) { n++; nn--; } int bits = 8 * nn; for (u8 t = n[0]; !(t & 0x80); t <<= 1) bits--;
    size_t emb = bits - 1, emlen = (emb + 7) / 8; u8 *E = em + (k - emlen); if (k > emlen && em[0]) return 0;
    if (emlen < (size_t)hl * 2 + 2 || E[emlen - 1] != 0xbc) return 0;
    size_t dbn = emlen - hl - 1; u8 *H = E + dbn, db[4 * BN];
    for (size_t off = 0, c = 0; off < dbn; c++) { u8 in[68], m[64]; memcpy(in, H, hl); wbe32(in + hl, c); own_hash_n(hl, in, hl + 4, m); for (int i = 0; i < hl && off < dbn; i++, off++) db[off] = E[off] ^ m[i]; }
    int top = 8 * emlen - emb; if (E[0] >> (8 - top)) return 0; db[0] &= 0xff >> top;
    size_t i = 0; while (i < dbn && !db[i]) i++; if (i == dbn || db[i] != 1) return 0; i++;
    u8 mp[8 + 64 + 4 * BN] = { 0 }; size_t sl = dbn - i; memcpy(mp + 8, hash, hl); memcpy(mp + 8 + hl, db + i, sl);
    u8 h2[64]; own_hash_n(hl, mp, 8 + hl + sl, h2); return !memcmp(h2, H, hl);
}

/* ---- DER (X.509 in src/tls.c, private keys below) */
typedef struct { const u8 *p; size_t n; } Der;
static int der_next(Der *in, int *tag, Der *v) { /* one TLV from the front of in; 0 if malformed */
    if (in->n < 2) return 0; *tag = in->p[0]; size_t l = in->p[1], h = 2;
    if (l & 0x80) { int k = l & 0x7f; if (k < 1 || k > 3 || in->n < 2 + (size_t)k) return 0; l = 0; for (int i = 0; i < k; i++) l = l << 8 | in->p[2 + i]; h += k; }
    if (in->n - h < l) return 0; v->p = in->p + h; v->n = l; in->p += h + l; in->n -= h + l; return 1;
}
static int der_want(Der *in, int tag, Der *v) { int t; return der_next(in, &t, v) && t == tag; }
/* ---- ECDSA verification on P-256 and P-384: Jacobian coordinates (a = -3) over the Montgomery field */
typedef struct { int bytes; const char *p, *n, *gx, *gy; } Curve;
static const Curve curves[2] = {
    { 32, "ffffffff00000001000000000000000000000000ffffffffffffffffffffffff", "ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551",
      "6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296", "4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5" },
    { 48, "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffeffffffff0000000000000000ffffffff",
      "ffffffffffffffffffffffffffffffffffffffffffffffffc7634d81f4372ddf581a0db248b0a77aecec196accc52973",
      "aa87ca22be8b05378eb1c71ef320ad746e1d3b628ba79b9859f741e082542a385502f25dbf55296c3a545e3872760ab7",
      "3617de4a96262c6f5d9e98bf9292dc29f8f41dbd289a147ce9da3113b5f0b8c00a60b1ce1d7e819d7a431d7c90ea0e5f" } };
static void unhex(u8 *o, const char *h, size_t n) { for (size_t i = 0; i < n; i++) { int a = h[2 * i], b = h[2 * i + 1]; o[i] = (a <= '9' ? a - '0' : a - 'a' + 10) << 4 | (b <= '9' ? b - '0' : b - 'a' + 10); } }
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
typedef struct { u32 x[BN], y[BN], z[BN]; int inf; } Pt;
static const Mont *ec_m; static int ec_k;
static void fadd(u32 *r, const u32 *a, const u32 *b) { if (bn_add(r, a, b, ec_k) || bn_cmp(r, ec_m->n, ec_k) >= 0) bn_sub(r, r, ec_m->n, ec_k); }
static void fsub(u32 *r, const u32 *a, const u32 *b) { if (bn_sub(r, a, b, ec_k)) bn_add(r, r, ec_m->n, ec_k); }
static void fmul(u32 *r, const u32 *a, const u32 *b) { mont_mul(ec_m, r, a, b); }
static void ec_dbl(Pt *r, const Pt *p) {
    if (p->inf || bn_zero(p->y, ec_k)) { r->inf = 1; return; }
    u32 d[BN], g[BN], b[BN], al[BN], t[BN], u[BN];
    fmul(d, p->z, p->z); fmul(g, p->y, p->y); fmul(b, p->x, g); fsub(t, p->x, d); fadd(u, p->x, d); fmul(al, t, u); fadd(t, al, al); fadd(al, al, t);
    fadd(t, p->y, p->z); fmul(t, t, t); fsub(t, t, g); fsub(r->z, t, d);
    fadd(u, b, b); fadd(u, u, u); fadd(t, u, u); fmul(r->x, al, al); fsub(r->x, r->x, t); /* X3 = alpha^2 - 8 beta */
    fsub(u, u, r->x); fmul(u, al, u); fmul(g, g, g); fadd(g, g, g); fadd(g, g, g); fadd(g, g, g); fsub(r->y, u, g); r->inf = 0;
}
static void ec_add(Pt *r, const Pt *p, const Pt *q) {
    if (p->inf) { *r = *q; return; } if (q->inf) { *r = *p; return; }
    u32 z1[BN], z2[BN], u1[BN], u2[BN], s1[BN], s2[BN], h[BN], i[BN], j[BN], rr[BN], v[BN], t[BN];
    fmul(z1, p->z, p->z); fmul(z2, q->z, q->z); fmul(u1, p->x, z2); fmul(u2, q->x, z1);
    fmul(s1, p->y, q->z); fmul(s1, s1, z2); fmul(s2, q->y, p->z); fmul(s2, s2, z1); fsub(h, u2, u1); fsub(rr, s2, s1);
    if (bn_zero(h, ec_k)) { if (bn_zero(rr, ec_k)) ec_dbl(r, p); else r->inf = 1; return; }
    fadd(i, h, h); fmul(i, i, i); fmul(j, h, i); fadd(rr, rr, rr); fmul(v, u1, i);
    Pt o; fmul(o.x, rr, rr); fsub(o.x, o.x, j); fsub(o.x, o.x, v); fsub(o.x, o.x, v);
    fsub(t, v, o.x); fmul(o.y, rr, t); fmul(t, s1, j); fadd(t, t, t); fsub(o.y, o.y, t);
    fadd(t, p->z, q->z); fmul(t, t, t); fsub(t, t, z1); fsub(t, t, z2); fmul(o.z, t, h); o.inf = 0; *r = o;
}
static void ec_mul(Pt *r, const Pt *p, const u32 *k, int nk) { Pt a; a.inf = 1; for (int i = 32 * nk - 1; i >= 0; i--) { ec_dbl(&a, &a); if (k[i / 32] >> (i % 32) & 1) ec_add(&a, &a, p); } *r = a; }
static int own_ecdsa_verify(int cv, const u8 *pub, size_t pn, const u8 *hash, size_t hl, const u8 *r8, size_t rn, const u8 *s8, size_t sn) { /* pub = 04 X Y */
    const Curve *c = &curves[cv]; int B = c->bytes; if (pn != (size_t)(1 + 2 * B) || pub[0] != 4) return 0;
    u8 pb[48], nb[48]; unhex(pb, c->p, B); unhex(nb, c->n, B); Mont mp, mn; mont_init(&mp, pb, B); mont_init(&mn, nb, B); int k = mp.k;
    while (rn && !*r8) { r8++; rn--; } while (sn && !*s8) { s8++; sn--; } if (!rn || !sn || rn > (size_t)B || sn > (size_t)B) return 0;
    u32 r[BN], s[BN], e[BN], w[BN], u1[BN], u2[BN], t[BN], o[BN] = { 1 }; bn_from(r, k, r8, rn); bn_from(s, k, s8, sn);
    if (bn_cmp(r, mn.n, k) >= 0 || bn_cmp(s, mn.n, k) >= 0) return 0;
    bn_from(e, k, hash, hl < (size_t)B ? hl : (size_t)B); if (bn_cmp(e, mn.n, k) >= 0) bn_sub(e, e, mn.n, k); /* leftmost bits of the hash, then mod n */
    u8 n2[48]; memcpy(n2, nb, B); n2[B - 1] -= 2; /* n - 2: both orders end in a byte >= 2 */
    mont_mul(&mn, t, s, mn.rr); mont_pow(&mn, w, t, n2, B); /* w = s^-1 R */
    mont_mul(&mn, u1, e, w); mont_mul(&mn, u2, r, w); /* e w, r w: plain values */
    ec_m = &mp; ec_k = k; Pt G, Q, A, Bp; u8 g[48];
    unhex(g, c->gx, B); bn_from(t, k, g, B); mont_mul(&mp, G.x, t, mp.rr); unhex(g, c->gy, B); bn_from(t, k, g, B); mont_mul(&mp, G.y, t, mp.rr); memcpy(G.z, mp.one, 4 * k); G.inf = 0;
    bn_from(t, k, pub + 1, B); if (bn_cmp(t, mp.n, k) >= 0) return 0; mont_mul(&mp, Q.x, t, mp.rr);
    bn_from(t, k, pub + 1 + B, B); if (bn_cmp(t, mp.n, k) >= 0) return 0; mont_mul(&mp, Q.y, t, mp.rr); memcpy(Q.z, mp.one, 4 * k); Q.inf = 0;
    ec_mul(&A, &G, u1, k); ec_mul(&Bp, &Q, u2, k); ec_add(&A, &A, &Bp); if (A.inf) return 0;
    u8 p2[48]; memcpy(p2, pb, B); p2[B - 1] -= 2; u32 zi[BN], x[BN];
    fmul(zi, A.z, A.z); mont_pow(&mp, zi, zi, p2, B); fmul(x, A.x, zi); mont_mul(&mp, x, x, o); /* affine x, plain */
    if (bn_cmp(x, mn.n, k) >= 0) bn_sub(x, x, mn.n, k);
    return !bn_cmp(x, r, k);
}

/* ---- P-256 with secrets: key pairs, ECDH (RFC 8291 Web Push, any ECDH-ES) and deterministic ECDSA (RFC 6979; ES256
 * for VAPID and Sign in with Apple).  Separate from the verifier above because these touch private scalars, so every
 * step is constant time: 4 x 64-bit Montgomery limbs whose reductions select with masks, the complete projective
 * formulas of Renes, Costello and Batina (2016, algorithm 4, a = -3) so no input takes a different path (the identity
 * and doubling included), and a fixed 4-bit window whose table entry is read by scanning all 16 under a mask.
 * Field inverses are Fermat powers by public exponents.  Checked against RFC 6979 A.2.5, NIST CAVS ECC CDH and
 * RFC 8291's example (make tls-check). */
typedef struct { u64 m[4], n0, rr[4], one[4]; } M4;
static M4 p256p, p256n; static u64 p256b[4], p256gx[4], p256gy[4]; static int p256_ready;
static u64 m4_sub_raw(u64 *r, const u64 *a, const u64 *b) { u128 c = 0; u64 bw = 0; for (int i = 0; i < 4; i++) { c = (u128)a[i] - b[i] - bw; r[i] = (u64)c; bw = (u64)(c >> 64) & 1; } return bw; }
static void m4_sel(u64 *r, const u64 *a, u64 mask) { for (int i = 0; i < 4; i++) r[i] = (r[i] & ~mask) | (a[i] & mask); }
static void m4_add(const M4 *M, u64 *r, const u64 *a, const u64 *b) {
    u64 s[4], t[4]; u128 c = 0; for (int i = 0; i < 4; i++) { c += (u128)a[i] + b[i]; s[i] = (u64)c; c >>= 64; }
    u64 bw = m4_sub_raw(t, s, M->m); m4_sel(s, t, 0 - ((u64)c | (bw ^ 1))); memcpy(r, s, 32);
}
static void m4_sub(const M4 *M, u64 *r, const u64 *a, const u64 *b) {
    u64 d[4], t[4]; u64 bw = m4_sub_raw(d, a, b), mk = 0 - bw; for (int i = 0; i < 4; i++) t[i] = M->m[i] & mk;
    u128 c = 0; for (int i = 0; i < 4; i++) { c += (u128)d[i] + t[i]; r[i] = (u64)c; c >>= 64; }
}
static void m4_mul(const M4 *M, u64 *r, const u64 *a, const u64 *b) { /* a b R^-1 mod m, CIOS; inputs below m */
    u64 t[6] = { 0 };
    for (int i = 0; i < 4; i++) { u128 c = 0;
        for (int j = 0; j < 4; j++) { c += (u128)t[j] + (u128)a[j] * b[i]; t[j] = (u64)c; c >>= 64; }
        c += t[4]; t[4] = (u64)c; t[5] = (u64)(c >> 64);
        u64 q = t[0] * M->n0; c = ((u128)t[0] + (u128)q * M->m[0]) >> 64;
        for (int j = 1; j < 4; j++) { c += (u128)t[j] + (u128)q * M->m[j]; t[j - 1] = (u64)c; c >>= 64; }
        c += t[4]; t[3] = (u64)c; t[4] = t[5] + (u64)(c >> 64); }
    u64 s[4]; u64 bw = m4_sub_raw(s, t, M->m); m4_sel(t, s, 0 - (t[4] | (bw ^ 1))); memcpy(r, t, 32);
}
static void m4_pow(const M4 *M, u64 *r, const u64 *a, const u64 *e) { /* a^e (Montgomery form); e is public */
    u64 x[4]; memcpy(x, M->one, 32); for (int i = 255; i >= 0; i--) { m4_mul(M, x, x, x); if (e[i / 64] >> (i % 64) & 1) m4_mul(M, x, x, a); } memcpy(r, x, 32);
}
static void m4_inv(const M4 *M, u64 *r, const u64 *a) { u64 e[4], two[4] = { 2 }; m4_sub_raw(e, M->m, two); m4_pow(M, r, a, e); }
static void m4_from_be(u64 *r, const u8 *p) { for (int i = 0; i < 4; i++) r[i] = be64(p + 24 - 8 * i); }
static void m4_to_be(u8 *p, const u64 *a) { for (int i = 0; i < 4; i++) wbe64(p + 24 - 8 * i, a[i]); }
static int m4_lt(const u64 *a, const u64 *m) { u64 t[4]; return (int)m4_sub_raw(t, a, m); }
static void m4_to(const M4 *M, u64 *r, const u64 *a) { m4_mul(M, r, a, M->rr); }
static void m4_out(const M4 *M, u64 *r, const u64 *a) { u64 o[4] = { 1 }; m4_mul(M, r, a, o); }
static void m4_init(M4 *M, const char *hex) {
    u8 b[32]; unhex(b, hex, 32); m4_from_be(M->m, b); u64 x = 1; for (int i = 0; i < 6; i++) x *= 2 - M->m[0] * x; M->n0 = 0 - x;
    u64 r[4] = { 1 }; for (int i = 0; i < 512; i++) { u64 t[4]; u64 top = r[3] >> 63; for (int j = 3; j > 0; j--) r[j] = r[j] << 1 | r[j - 1] >> 63; r[0] <<= 1; /* R^2 by doubling */
        u64 bw = m4_sub_raw(t, r, M->m); if (top | (bw ^ 1)) memcpy(r, t, 32); }
    memcpy(M->rr, r, 32); u64 o[4] = { 1 }; m4_to(M, M->one, o);
}
static void p256_init(void) {
    if (p256_ready) return; m4_init(&p256p, curves[0].p); m4_init(&p256n, curves[0].n); u8 b[32]; u64 t[4];
    unhex(b, "5ac635d8aa3a93e7b3ebbd55769886bc651d06b0cc53b0f63bce3c3e27d2604b", 32); m4_from_be(t, b); m4_to(&p256p, p256b, t);
    unhex(b, curves[0].gx, 32); m4_from_be(t, b); m4_to(&p256p, p256gx, t); unhex(b, curves[0].gy, 32); m4_from_be(t, b); m4_to(&p256p, p256gy, t); p256_ready = 1;
}
typedef struct { u64 x[4], y[4], z[4]; } P3; /* projective (X:Y:Z), Montgomery form; the identity is (0:1:0) */
static void p3_add(P3 *r, const P3 *p, const P3 *q) { /* complete: any p, q, equal or the identity */
    const M4 *M = &p256p; u64 t0[4], t1[4], t2[4], t3[4], t4[4], x3[4], y3[4], z3[4];
#define MUL(r, a, b) m4_mul(M, r, a, b)
#define ADD(r, a, b) m4_add(M, r, a, b)
#define SUB(r, a, b) m4_sub(M, r, a, b)
    MUL(t0, p->x, q->x); MUL(t1, p->y, q->y); MUL(t2, p->z, q->z); ADD(t3, p->x, p->y); ADD(t4, q->x, q->y); MUL(t3, t3, t4);
    ADD(t4, t0, t1); SUB(t3, t3, t4); ADD(t4, p->y, p->z); ADD(x3, q->y, q->z); MUL(t4, t4, x3); ADD(x3, t1, t2); SUB(t4, t4, x3);
    ADD(x3, p->x, p->z); ADD(y3, q->x, q->z); MUL(x3, x3, y3); ADD(y3, t0, t2); SUB(y3, x3, y3); MUL(z3, p256b, t2); SUB(x3, y3, z3);
    ADD(z3, x3, x3); ADD(x3, x3, z3); SUB(z3, t1, x3); ADD(x3, t1, x3); MUL(y3, p256b, y3); ADD(t1, t2, t2); ADD(t2, t1, t2);
    SUB(y3, y3, t2); SUB(y3, y3, t0); ADD(t1, y3, y3); ADD(y3, t1, y3); ADD(t1, t0, t0); ADD(t0, t1, t0); SUB(t0, t0, t2);
    MUL(t1, t4, y3); MUL(t2, t0, y3); MUL(y3, x3, z3); ADD(y3, y3, t2); MUL(x3, t3, x3); SUB(x3, x3, t1); MUL(z3, t4, z3); MUL(t1, t3, t0); ADD(z3, z3, t1);
#undef MUL
#undef ADD
#undef SUB
    memcpy(r->x, x3, 32); memcpy(r->y, y3, 32); memcpy(r->z, z3, 32);
}
static void p3_mul(P3 *r, const P3 *p, const u64 *k) { /* k p, k a plain scalar below 2^256, in constant time */
    P3 T[16]; memset(&T[0], 0, sizeof T[0]); memcpy(T[0].y, p256p.one, 32); T[1] = *p; for (int i = 2; i < 16; i++) p3_add(&T[i], &T[i - 1], p);
    P3 a = T[0];
    for (int w = 63; w >= 0; w--) { for (int d = 0; d < 4; d++) p3_add(&a, &a, &a);
        u64 nib = k[w / 16] >> (4 * (w % 16)) & 15; P3 s; memset(&s, 0, sizeof s);
        for (int i = 0; i < 16; i++) { u64 mk = 0 - (u64)(((nib ^ (u64)i) - 1) >> 63); m4_sel(s.x, T[i].x, mk); m4_sel(s.y, T[i].y, mk); m4_sel(s.z, T[i].z, mk); }
        p3_add(&a, &a, &s); }
    *r = a; memset(T, 0, sizeof T);
}
static int p3_affine(const P3 *p, u8 *x, u8 *y) { /* 0 for the identity */
    u64 zi[4], t[4], z = 0; for (int i = 0; i < 4; i++) z |= p->z[i]; if (!z) return 0;
    m4_inv(&p256p, zi, p->z); m4_mul(&p256p, t, p->x, zi); m4_out(&p256p, t, t); m4_to_be(x, t);
    if (y) { m4_mul(&p256p, t, p->y, zi); m4_out(&p256p, t, t); m4_to_be(y, t); } return 1;
}
static int p3_load(P3 *r, const u8 *pub, size_t n) { /* uncompressed 04 X Y, checked to be on the curve (cofactor 1: that is enough) */
    if (n != 65 || pub[0] != 4) return 0; u64 x[4], y[4]; m4_from_be(x, pub + 1); m4_from_be(y, pub + 33); if (!m4_lt(x, p256p.m) || !m4_lt(y, p256p.m)) return 0;
    m4_to(&p256p, r->x, x); m4_to(&p256p, r->y, y); memcpy(r->z, p256p.one, 32);
    u64 l[4], rt[4], t[4]; m4_mul(&p256p, l, r->y, r->y); m4_mul(&p256p, rt, r->x, r->x); m4_mul(&p256p, rt, rt, r->x); /* y^2 = x^3 - 3x + b */
    m4_add(&p256p, t, r->x, r->x); m4_add(&p256p, t, t, r->x); m4_sub(&p256p, rt, rt, t); m4_add(&p256p, rt, rt, p256b); return !memcmp(l, rt, 32);
}
static int own_p256_scalar_ok(const u8 *d) { p256_init(); u64 k[4], z = 0; m4_from_be(k, d); for (int i = 0; i < 4; i++) z |= k[i]; return z && m4_lt(k, p256n.m); } /* 1 <= d < n */
static int own_p256_pub(const u8 *d, u8 *pub) { /* 65 bytes 04 X Y for private scalar d (32 bytes, big-endian) */
    p256_init(); if (!own_p256_scalar_ok(d)) return 0; P3 G, Q; memcpy(G.x, p256gx, 32); memcpy(G.y, p256gy, 32); memcpy(G.z, p256p.one, 32);
    u64 k[4]; m4_from_be(k, d); p3_mul(&Q, &G, k); pub[0] = 4; int ok = p3_affine(&Q, pub + 1, pub + 33); memset(k, 0, 32); return ok;
}
static int own_p256_ecdh(const u8 *d, const u8 *peer, size_t pn, u8 *shared) { /* the x coordinate of d * peer; 0 if peer is not a point of the curve */
    p256_init(); P3 Q, S; if (!own_p256_scalar_ok(d) || !p3_load(&Q, peer, pn)) return 0; u64 k[4]; m4_from_be(k, d); p3_mul(&S, &Q, k); memset(k, 0, 32);
    return p3_affine(&S, shared, 0);
}
/* ES256: r || s (64 bytes, the JOSE form) over SHA-256(msg), with k from RFC 6979 so equal inputs sign equally and no
 * entropy is needed: the signature is a function of the key and the message, which keeps (sign ...) a pure function. */
static int own_p256_sign(const u8 *d, const u8 *msg, size_t mn, u8 *sig) {
    p256_init(); if (!own_p256_scalar_ok(d)) return 0; u8 h[32], V[32], K[32], buf[32 + 1 + 64], T[32]; own_sha256(msg, mn, h);
    u64 e[4], t[4]; m4_from_be(e, h); if (!m4_sub_raw(t, e, p256n.m)) memcpy(e, t, 32); u8 h2[32]; m4_to_be(h2, e); /* bits2octets: h mod n */
    memset(V, 1, 32); memset(K, 0, 32);
    for (int round = 0; round < 2; round++) { memcpy(buf, V, 32); buf[32] = round; memcpy(buf + 33, d, 32); memcpy(buf + 65, h2, 32); own_hmac256(K, 32, buf, 97, K); own_hmac256(K, 32, V, 32, V); }
    for (;;) { own_hmac256(K, 32, V, 32, V); memcpy(T, V, 32);
        if (own_p256_scalar_ok(T)) { u64 k[4], x[4], dm[4], em[4], rm[4], ki[4], s[4]; u8 rx[32]; P3 G, R;
            memcpy(G.x, p256gx, 32); memcpy(G.y, p256gy, 32); memcpy(G.z, p256p.one, 32); m4_from_be(k, T); p3_mul(&R, &G, k); p3_affine(&R, rx, 0);
            m4_from_be(x, rx); if (!m4_sub_raw(t, x, p256n.m)) memcpy(x, t, 32); /* r = x mod n */
            u64 z = x[0] | x[1] | x[2] | x[3];
            if (z) { m4_to(&p256n, rm, x); m4_from_be(dm, d); m4_to(&p256n, dm, dm); m4_to(&p256n, em, e); m4_to(&p256n, ki, k); m4_inv(&p256n, ki, ki);
                m4_mul(&p256n, s, rm, dm); m4_add(&p256n, s, s, em); m4_mul(&p256n, s, s, ki); m4_out(&p256n, s, s); memset(k, 0, 32); memset(dm, 0, 32); memset(ki, 0, 32);
                if (s[0] | s[1] | s[2] | s[3]) { m4_to_be(sig, x); m4_to_be(sig + 32, s); return 1; } } }
        memcpy(buf, V, 32); buf[32] = 0; own_hmac256(K, 32, buf, 33, K); own_hmac256(K, 32, V, 32, V); }
}
/* RSASSA-PKCS1-v1_5 with SHA-256 (RS256: Google service-account tokens, for FCM).  em^d mod n with a ladder that
 * multiplies on every bit and selects under a mask, over the masked Montgomery reduction above. */
static int own_rsa_pkcs1_sign(const u8 *n, size_t nn, const u8 *d, size_t dn, const u8 *msg, size_t mn, u8 *sig, size_t *sn) {
    while (nn && !*n) { n++; nn--; } Mont m; if (nn < 128 || !mont_init(&m, n, nn)) return 0;
    u8 em[4 * BN], h[32]; size_t dil; const u8 *di = digest_info(32, &dil); own_sha256(msg, mn, h);
    size_t ps = nn - 3 - dil - 32; em[0] = 0; em[1] = 1; memset(em + 2, 0xff, ps); em[2 + ps] = 0; memcpy(em + 3 + ps, di, dil); memcpy(em + 3 + ps + dil, h, 32);
    u32 x[BN], a[BN], t[BN], o[BN] = { 1 }; bn_from(t, m.k, em, nn); mont_mul(&m, a, t, m.rr); memcpy(x, m.one, m.k * 4);
    for (size_t i = 0; i < dn; i++) for (int b = 7; b >= 0; b--) { mont_mul(&m, x, x, x); mont_mul(&m, t, x, a); u32 mk = 0 - (u32)(d[i] >> b & 1); for (int j = 0; j < m.k; j++) x[j] = (x[j] & ~mk) | (t[j] & mk); }
    mont_mul(&m, x, x, o); bn_to(sig, nn, x, m.k); *sn = nn; memset(x, 0, sizeof x); memset(t, 0, sizeof t); return 1;
}
/* ---- private keys from PEM: PKCS#8 "PRIVATE KEY" (RSA or EC P-256), SEC1 "EC PRIVATE KEY", PKCS#1 "RSA PRIVATE KEY";
 * or a P-256 scalar as 32 raw bytes or 43 characters of base64url (how web-push tools print VAPID keys). */
typedef struct { int kind; u8 ec[32]; u8 n[512], d[512], e[8]; size_t nn, dn, en; } PKey; /* kind 1 RSA, 2 EC P-256 */
static size_t pem_b64(const char *s, size_t n, u8 *o, size_t on) { /* base64 or base64url, whitespace skipped */
    size_t k = 0; u32 acc = 0; int bits = 0;
    for (size_t i = 0; i < n; i++) { int c = s[i], v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' || c == '-' ? 62 : c == '/' || c == '_' ? 63 : -1;
        if (v < 0) continue; acc = acc << 6 | v; bits += 6; if (bits >= 8) { bits -= 8; if (k == on) return 0; o[k++] = acc >> bits; } }
    return k;
}
static int der_int(Der *in, Der *v) { if (!der_want(in, 2, v)) return 0; while (v->n > 1 && !v->p[0]) { v->p++; v->n--; } return 1; }
static int pkey_rsa(Der s, PKey *k) { Der seq, v, e; if (!der_want(&s, 0x30, &seq) || !der_int(&seq, &v) || !der_int(&seq, &v) || v.n > 512) return 0; memcpy(k->n, v.p, v.n); k->nn = v.n;
    if (!der_int(&seq, &e) || e.n > 8 || !der_int(&seq, &v) || v.n > 512) return 0; memcpy(k->e, e.p, e.n); k->en = e.n; memcpy(k->d, v.p, v.n); k->dn = v.n; k->kind = 1; return k->nn >= 128; }
static int pkey_ec(Der s, PKey *k) { Der seq, v; if (!der_want(&s, 0x30, &seq) || !der_int(&seq, &v) || !der_want(&seq, 4, &v) || v.n > 32) return 0;
    memset(k->ec, 0, 32); memcpy(k->ec + 32 - v.n, v.p, v.n); k->kind = 2; return own_p256_scalar_ok(k->ec); }
static int pkey_parse(const u8 *b, size_t n, PKey *k) { /* 1 if b holds a key */
    memset(k, 0, sizeof *k); const char *s = (const char *)b, *beg = memmem(s, n, "-----BEGIN ", 11);
    if (!beg) { size_t m = n; while (m && (s[m - 1] == '\n' || s[m - 1] == '\r' || s[m - 1] == ' ')) m--;
        if (m == 32) { memcpy(k->ec, b, 32); k->kind = 2; return own_p256_scalar_ok(k->ec); }
        if (m == 43 || m == 44) { u8 o[33]; if (pem_b64(s, m, o, 33) == 32) { memcpy(k->ec, o, 32); k->kind = 2; return own_p256_scalar_ok(k->ec); } }
        return 0; }
    const char *lab = beg + 11, *le = memmem(lab, n - (lab - s), "-----", 5); if (!le) return 0;
    const char *end = memmem(le + 5, n - (le + 5 - s), "-----END", 8); if (!end) return 0;
    u8 der[4096]; size_t dl = pem_b64(le + 5, end - le - 5, der, sizeof der); if (!dl) return 0; Der d = { der, dl }, seq, v, alg, oid, oct;
    size_t ln = le - lab; int ok = 0;
    if (ln == 14 && !memcmp(lab, "EC PRIVATE KEY", 14)) ok = pkey_ec(d, k);
    else if (ln == 15 && !memcmp(lab, "RSA PRIVATE KEY", 15)) ok = pkey_rsa(d, k);
    else if (ln == 11 && !memcmp(lab, "PRIVATE KEY", 11) && der_want(&d, 0x30, &seq) && der_int(&seq, &v) && der_want(&seq, 0x30, &alg) && der_want(&alg, 6, &oid) && der_want(&seq, 4, &oct)) {
        if (oid_is(oid, OID_RSA)) ok = pkey_rsa(oct, k);
        else if (oid_is(oid, OID_EC)) { Der cv; ok = der_want(&alg, 6, &cv) && oid_is(cv, OID_P256) && pkey_ec(oct, k); } }
    memset(der, 0, sizeof der); return ok;
}
