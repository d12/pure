/* ------------------------------------------------------------ BLAKE3 (hash mode, portable, in-tree)
 * Content addresses (definition hashes, code keys, proof cache keys) must not
 * collide even adversarially, so they use BLAKE3 truncated to 128 bits.  This
 * follows the reference implementation's structure: chunk states, a CV stack
 * merged by the trailing zeros of the chunk count, extendable output. */
static const u32 B3_IV[8] = { 0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A, 0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19 };
static const u8 B3_SCHED[7][16] = {
    { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 },
    { 2, 6, 3, 10, 7, 0, 4, 13, 1, 11, 12, 5, 9, 14, 15, 8 },
    { 3, 4, 10, 12, 13, 2, 7, 14, 6, 5, 9, 0, 11, 15, 8, 1 },
    { 10, 7, 12, 9, 14, 3, 13, 15, 4, 0, 11, 2, 5, 8, 1, 6 },
    { 12, 13, 9, 11, 15, 10, 14, 8, 7, 2, 5, 3, 0, 1, 6, 4 },
    { 9, 14, 11, 5, 8, 12, 15, 1, 13, 3, 0, 10, 2, 6, 4, 7 },
    { 11, 15, 5, 0, 1, 9, 8, 6, 14, 10, 2, 12, 3, 4, 7, 13 }
};
enum { B3_CHUNK_START = 1, B3_CHUNK_END = 2, B3_PARENT = 4, B3_ROOT = 8 };
static u32 b3_rotr(u32 x, int r) { return (x >> r) | (x << (32 - r)); }
#define B3G(a, b, c, d, x, y) \
    s[a] += s[b] + x; s[d] = b3_rotr(s[d] ^ s[a], 16); s[c] += s[d]; s[b] = b3_rotr(s[b] ^ s[c], 12); \
    s[a] += s[b] + y; s[d] = b3_rotr(s[d] ^ s[a], 8);  s[c] += s[d]; s[b] = b3_rotr(s[b] ^ s[c], 7);
static void b3_compress(const u32 cv[8], const u32 blk[16], u64 ctr, u32 blen, u32 flags, u32 out[16]) {
    u32 s[16] = { cv[0], cv[1], cv[2], cv[3], cv[4], cv[5], cv[6], cv[7], B3_IV[0], B3_IV[1], B3_IV[2], B3_IV[3], (u32)ctr, (u32)(ctr >> 32), blen, flags };
    for (int r = 0; r < 7; r++) { const u8 *q = B3_SCHED[r]; /* the message permutation, applied r times */
        B3G(0, 4, 8, 12, blk[q[0]], blk[q[1]]) B3G(1, 5, 9, 13, blk[q[2]], blk[q[3]]) B3G(2, 6, 10, 14, blk[q[4]], blk[q[5]]) B3G(3, 7, 11, 15, blk[q[6]], blk[q[7]])
        B3G(0, 5, 10, 15, blk[q[8]], blk[q[9]]) B3G(1, 6, 11, 12, blk[q[10]], blk[q[11]]) B3G(2, 7, 8, 13, blk[q[12]], blk[q[13]]) B3G(3, 4, 9, 14, blk[q[14]], blk[q[15]])
    }
    for (int i = 0; i < 8; i++) { out[i] = s[i] ^ s[i + 8]; out[i + 8] = s[i + 8] ^ cv[i]; }
}
static void b3_words(const u8 *p, u32 w[16]) { for (int i = 0; i < 16; i++) w[i] = (u32)p[4 * i] | (u32)p[4 * i + 1] << 8 | (u32)p[4 * i + 2] << 16 | (u32)p[4 * i + 3] << 24; }
/* the pending output of a chunk or parent: everything compress needs except the counter/ROOT choice */
typedef struct { u32 cv[8], blk[16]; u64 ctr; u32 blen, flags; } B3Out;
static void b3_cv(const B3Out *o, u32 cv[8]) { u32 t[16]; b3_compress(o->cv, o->blk, o->ctr, o->blen, o->flags, t); memcpy(cv, t, 32); }
static B3Out b3_chunk(const u8 *p, size_t n, u64 chunk) { /* n in [0, 1024]; last block left pending */
    B3Out o; memcpy(o.cv, B3_IV, 32); u32 start = B3_CHUNK_START; u8 buf[64];
    while (n > 64) { b3_words(p, o.blk); u32 t[16]; b3_compress(o.cv, o.blk, chunk, 64, start, t); memcpy(o.cv, t, 32); start = 0; p += 64; n -= 64; }
    memset(buf, 0, 64); if (n) memcpy(buf, p, n); b3_words(buf, o.blk);
    o.ctr = chunk; o.blen = (u32)n; o.flags = start | B3_CHUNK_END; return o;
}
static B3Out b3_parent(const u32 l[8], const u32 r[8]) {
    B3Out o; memcpy(o.cv, B3_IV, 32); memcpy(o.blk, l, 32); memcpy(o.blk + 8, r, 32); o.ctr = 0; o.blen = 64; o.flags = B3_PARENT; return o;
}
static void blake3(const void *pv, size_t n, u8 *out, size_t outlen) {
    const u8 *p = pv; u32 stack[54][8]; int sn = 0; u64 chunk = 0; B3Out o;
    /* every chunk but the last is finalised and merged; the last one becomes the root's input */
    while (n > 1024) {
        u32 cv[8]; o = b3_chunk(p, 1024, chunk); b3_cv(&o, cv); p += 1024; n -= 1024; chunk++;
        for (u64 c = chunk; !(c & 1); c >>= 1) { o = b3_parent(stack[--sn], cv); b3_cv(&o, cv); }
        memcpy(stack[sn++], cv, 32);
    }
    o = b3_chunk(p, n, chunk);
    while (sn) { u32 cv[8]; b3_cv(&o, cv); o = b3_parent(stack[--sn], cv); }
    for (u64 ctr = 0; outlen; ctr++) {
        u32 t[16]; b3_compress(o.cv, o.blk, ctr, o.blen, o.flags | B3_ROOT, t);
        for (int i = 0; i < 64 && outlen; i++, outlen--) *out++ = (u8)(t[i / 4] >> (8 * (i % 4)));
    }
}
static H hbytes(const void *p, size_t n) { u8 o[16]; blake3(p, n, o, 16); H h; memcpy(&h.a, o, 8); memcpy(&h.b, o + 8, 8); return h; }
