/* ------------------------------------------------------------ crypto for outgoing TLS and request signing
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
typedef struct { u32 h[8]; u8 b[64]; u64 n; } Sha256;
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
static void sha256_init(Sha256 *s) { static const u32 iv[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 }; memcpy(s->h, iv, 32); s->n = 0; }
static void sha256_up(Sha256 *s, const void *pv, size_t n) {
    const u8 *p = pv; size_t f = s->n & 63; s->n += n;
    if (f) { size_t k = 64 - f < n ? 64 - f : n; memcpy(s->b + f, p, k); p += k; n -= k; if (f + k < 64) return; sha256_block(s->h, s->b); }
    for (; n >= 64; p += 64, n -= 64) sha256_block(s->h, p);
    memcpy(s->b, p, n);
}
static void sha256_fin(Sha256 *s, u8 *out) { /* s is left as is: a running transcript can be finished more than once */
    Sha256 t = *s; u64 bits = t.n * 8; u8 pad[72] = { 0x80 }; size_t f = t.n & 63, pn = (f < 56 ? 56 : 120) - f;
    sha256_up(&t, pad, pn); wbe64(pad, bits); sha256_up(&t, pad, 8); for (int i = 0; i < 8; i++) wbe32(out + 4 * i, t.h[i]);
}
static void sha256(const void *p, size_t n, u8 *out) { Sha256 s; sha256_init(&s); sha256_up(&s, p, n); sha256_fin(&s, out); }

/* ---- SHA-512 and SHA-384 (certificate and CertificateVerify signatures) */
typedef struct { u64 h[8]; u8 b[128]; u64 n; int ol; } Sha512;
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
static void sha512_init(Sha512 *s, int ol) {
    static const u64 iv512[8] = { 0x6a09e667f3bcc908ULL,0xbb67ae8584caa73bULL,0x3c6ef372fe94f82bULL,0xa54ff53a5f1d36f1ULL,0x510e527fade682d1ULL,0x9b05688c2b3e6c1fULL,0x1f83d9abfb41bd6bULL,0x5be0cd19137e2179ULL };
    static const u64 iv384[8] = { 0xcbbb9d5dc1059ed8ULL,0x629a292a367cd507ULL,0x9159015a3070dd17ULL,0x152fecd8f70e5939ULL,0x67332667ffc00b31ULL,0x8eb44a8768581511ULL,0xdb0c2e0d64f98fa7ULL,0x47b5481dbefa4fa4ULL };
    memcpy(s->h, ol == 48 ? iv384 : iv512, 64); s->n = 0; s->ol = ol;
}
static void sha512_up(Sha512 *s, const void *pv, size_t n) {
    const u8 *p = pv; size_t f = s->n & 127; s->n += n;
    if (f) { size_t k = 128 - f < n ? 128 - f : n; memcpy(s->b + f, p, k); p += k; n -= k; if (f + k < 128) return; sha512_block(s->h, s->b); }
    for (; n >= 128; p += 128, n -= 128) sha512_block(s->h, p);
    memcpy(s->b, p, n);
}
static void sha512_fin(Sha512 *s, u8 *out) {
    Sha512 t = *s; u64 bits = t.n * 8; u8 pad[144] = { 0x80 }; size_t f = t.n & 127, pn = (f < 112 ? 112 : 240) - f;
    sha512_up(&t, pad, pn); memset(pad, 0, 8); wbe64(pad + 8, bits); sha512_up(&t, pad, 16); u8 full[64]; for (int i = 0; i < 8; i++) wbe64(full + 8 * i, t.h[i]); memcpy(out, full, t.ol);
}
/* one hash by output length: 32 SHA-256, 48 SHA-384, 64 SHA-512 */
static void hash_n(int hl, const void *p, size_t n, u8 *out) { if (hl == 32) { sha256(p, n, out); return; } Sha512 s; sha512_init(&s, hl); sha512_up(&s, p, n); sha512_fin(&s, out); }

/* ---- HMAC-SHA256 and HKDF (RFC 2104, RFC 5869) */
static void hmac256(const u8 *key, size_t kn, const void *m, size_t mn, u8 *out) {
    u8 k[64] = { 0 }, pad[64], ih[32]; if (kn > 64) sha256(key, kn, k); else memcpy(k, key, kn);
    Sha256 s; for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x36; sha256_init(&s); sha256_up(&s, pad, 64); sha256_up(&s, m, mn); sha256_fin(&s, ih);
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x5c; sha256_init(&s); sha256_up(&s, pad, 64); sha256_up(&s, ih, 32); sha256_fin(&s, out);
}
static void hkdf_extract(const u8 *salt, size_t sn, const u8 *ikm, size_t in, u8 *prk) { hmac256(salt, sn, ikm, in, prk); }
static void hkdf_expand(const u8 *prk, const u8 *info, size_t inn, u8 *out, size_t on) {
    u8 t[32 + 256 + 1], prev[32]; size_t tn = 0;
    for (u8 c = 1; on; c++) { size_t m = 0; if (c > 1) { memcpy(t, prev, 32); m = 32; } memcpy(t + m, info, inn); m += inn; t[m++] = c;
        hmac256(prk, 32, t, m, prev); size_t k = on < 32 ? on : 32; memcpy(out + tn, prev, k); tn += k; on -= k; }
}
static void hkdf_label(const u8 *secret, const char *label, const u8 *ctx, size_t cn, u8 *out, size_t on) { /* TLS 1.3 HKDF-Expand-Label */
    u8 info[2 + 1 + 6 + 32 + 1 + 64]; size_t ln = strlen(label), n = 0;
    info[n++] = on >> 8; info[n++] = on; info[n++] = 6 + ln; memcpy(info + n, "tls13 ", 6); n += 6; memcpy(info + n, label, ln); n += ln;
    info[n++] = cn; memcpy(info + n, ctx, cn); n += cn; hkdf_expand(secret, info, n, out, on);
}

/* ---- AES-128 in the hardware AES unit */
#if defined(__x86_64__)
#include <immintrin.h>
typedef struct { __m128i rk[11]; } Aes;
#define AES_ATTR __attribute__((target("aes,sse4.1")))
#define AES_EXP(i, rc) { __m128i t = _mm_shuffle_epi32(_mm_aeskeygenassist_si128(k, rc), 0xff); k = _mm_xor_si128(k, _mm_slli_si128(k, 4)); k = _mm_xor_si128(k, _mm_slli_si128(k, 4)); \
    k = _mm_xor_si128(k, _mm_slli_si128(k, 4)); k = _mm_xor_si128(k, t); a->rk[i] = k; }
AES_ATTR static void aes_init(Aes *a, const u8 *key) {
    __m128i k = _mm_loadu_si128((const __m128i *)key); a->rk[0] = k;
    AES_EXP(1, 0x01) AES_EXP(2, 0x02) AES_EXP(3, 0x04) AES_EXP(4, 0x08) AES_EXP(5, 0x10) AES_EXP(6, 0x20) AES_EXP(7, 0x40) AES_EXP(8, 0x80) AES_EXP(9, 0x1b) AES_EXP(10, 0x36)
}
AES_ATTR static void aes_enc(const Aes *a, const u8 *in, u8 *out) {
    __m128i b = _mm_xor_si128(_mm_loadu_si128((const __m128i *)in), a->rk[0]);
    for (int r = 1; r < 10; r++) b = _mm_aesenc_si128(b, a->rk[r]);
    _mm_storeu_si128((__m128i *)out, _mm_aesenclast_si128(b, a->rk[10]));
}
#elif defined(__aarch64__)
#include <arm_neon.h>
typedef struct { uint8x16_t rk[11]; } Aes;
#if defined(__clang__)
#define AES_ATTR __attribute__((target("aes")))
#else
#define AES_ATTR __attribute__((target("+crypto")))
#endif
AES_ATTR static u32 aes_subword(u32 w) { return vgetq_lane_u32(vreinterpretq_u32_u8(vaeseq_u8(vreinterpretq_u8_u32(vdupq_n_u32(w)), vdupq_n_u8(0))), 0); } /* every column equal, so ShiftRows is the identity */
AES_ATTR static void aes_init(Aes *a, const u8 *key) {
    static const u8 rc[10] = { 1, 2, 4, 8, 16, 32, 64, 128, 0x1b, 0x36 }; u32 w[44]; memcpy(w, key, 16);
    for (int i = 4; i < 44; i++) { u32 t = w[i - 1]; if (i % 4 == 0) t = aes_subword(t >> 8 | t << 24) ^ rc[i / 4 - 1]; w[i] = w[i - 4] ^ t; }
    for (int r = 0; r < 11; r++) a->rk[r] = vld1q_u8((const u8 *)(w + 4 * r));
}
AES_ATTR static void aes_enc(const Aes *a, const u8 *in, u8 *out) {
    uint8x16_t b = vld1q_u8(in);
    for (int r = 0; r < 9; r++) b = vaesmcq_u8(vaeseq_u8(b, a->rk[r]));
    vst1q_u8(out, veorq_u8(vaeseq_u8(b, a->rk[9]), a->rk[10]));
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

/* ---- AES-128-GCM with a 12-byte nonce and 16-byte tag (the TLS 1.3 record cipher) */
typedef struct { Aes aes; u8 h[16]; } Gcm;
static void gcm_init(Gcm *g, const u8 *key) { u8 z[16] = { 0 }; aes_init(&g->aes, key); aes_enc(&g->aes, z, g->h); }
static void gcm_ctr(const Gcm *g, const u8 *iv, const u8 *in, u8 *out, size_t n) {
    u8 ctr[16], ks[16]; memcpy(ctr, iv, 12);
    for (u32 c = 2; n; c++) { wbe32(ctr + 12, c); aes_enc(&g->aes, ctr, ks); size_t k = n < 16 ? n : 16; for (size_t i = 0; i < k; i++) out[i] = in[i] ^ ks[i]; in += k; out += k; n -= k; }
}
static void gcm_tag(const Gcm *g, const u8 *iv, const u8 *aad, size_t an, const u8 *c, size_t cn, u8 *tag) {
    u8 y[16] = { 0 }, lens[16], j0[16], ek[16]; ghash(y, g->h, aad, an); ghash(y, g->h, c, cn); wbe64(lens, (u64)an * 8); wbe64(lens + 8, (u64)cn * 8); ghash(y, g->h, lens, 16);
    memcpy(j0, iv, 12); wbe32(j0 + 12, 1); aes_enc(&g->aes, j0, ek); for (int i = 0; i < 16; i++) tag[i] = y[i] ^ ek[i];
}
static void gcm_seal(const Gcm *g, const u8 *iv, const u8 *aad, size_t an, const u8 *in, size_t n, u8 *out) { gcm_ctr(g, iv, in, out, n); gcm_tag(g, iv, aad, an, out, n, out + n); }
static int gcm_open(const Gcm *g, const u8 *iv, const u8 *aad, size_t an, const u8 *in, size_t n, u8 *out) { /* n includes the tag; 0 if it does not verify */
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
    if (t[k] || bn_cmp(t, m->n, k) >= 0) bn_sub(t, t, m->n, k);
    memcpy(r, t, k * 4);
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
static int rsa_pkcs1_verify(const u8 *n, size_t nn, const u8 *e, size_t en, int hl, const u8 *hash, const u8 *sig, size_t sn) {
    u8 em[4 * BN]; size_t k; if (!rsa_public(n, nn, e, en, sig, sn, em, &k)) return 0;
    size_t dn; const u8 *di = digest_info(hl, &dn); if (k < dn + hl + 11) return 0; size_t ps = k - 3 - dn - hl;
    if (em[0] != 0 || em[1] != 1 || em[2 + ps] != 0) return 0; for (size_t i = 0; i < ps; i++) if (em[2 + i] != 0xff) return 0;
    return !memcmp(em + 3 + ps, di, dn) && !memcmp(em + 3 + ps + dn, hash, hl);
}
static int rsa_pss_verify(const u8 *n, size_t nn, const u8 *e, size_t en, int hl, const u8 *hash, const u8 *sig, size_t sn) { /* RFC 8017 EMSA-PSS, MGF1 with the same hash */
    u8 em[4 * BN]; size_t k; if (!rsa_public(n, nn, e, en, sig, sn, em, &k)) return 0;
    while (nn && !*n) { n++; nn--; } int bits = 8 * nn; for (u8 t = n[0]; !(t & 0x80); t <<= 1) bits--;
    size_t emb = bits - 1, emlen = (emb + 7) / 8; u8 *E = em + (k - emlen); if (k > emlen && em[0]) return 0;
    if (emlen < (size_t)hl * 2 + 2 || E[emlen - 1] != 0xbc) return 0;
    size_t dbn = emlen - hl - 1; u8 *H = E + dbn, db[4 * BN];
    for (size_t off = 0, c = 0; off < dbn; c++) { u8 in[68], m[64]; memcpy(in, H, hl); wbe32(in + hl, c); hash_n(hl, in, hl + 4, m); for (int i = 0; i < hl && off < dbn; i++, off++) db[off] = E[off] ^ m[i]; }
    int top = 8 * emlen - emb; if (E[0] >> (8 - top)) return 0; db[0] &= 0xff >> top;
    size_t i = 0; while (i < dbn && !db[i]) i++; if (i == dbn || db[i] != 1) return 0; i++;
    u8 mp[8 + 64 + 4 * BN] = { 0 }; size_t sl = dbn - i; memcpy(mp + 8, hash, hl); memcpy(mp + 8 + hl, db + i, sl);
    u8 h2[64]; hash_n(hl, mp, 8 + hl + sl, h2); return !memcmp(h2, H, hl);
}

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
static int ecdsa_verify(int cv, const u8 *pub, size_t pn, const u8 *hash, size_t hl, const u8 *r8, size_t rn, const u8 *s8, size_t sn) { /* pub = 04 X Y */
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
