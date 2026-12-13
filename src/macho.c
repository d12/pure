/* ------------------------------------------------------------ ARM64 macOS Mach-O for `pure build`
 * The image src/elf.c laid out (code at MACHO_HDR, entry = main) gets the header below, a __LINKEDIT
 * with an empty symbol table, and an ad-hoc code signature: Apple silicon runs no unsigned code, and
 * an ad-hoc signature is what ld64 itself writes (a CodeDirectory of SHA-256 page hashes, no
 * certificate).  Code is position-independent (adr, bl, absolute table addresses), so the image may
 * slide; the slot table and arena are mapped at their fixed addresses by main, not by segments. */
static const u32 SHA_K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
#define SHR(x, n) ((x) >> (n) | (x) << (32 - (n)))
static void sha_block(u32 *h, const u8 *p) {
    u32 w[64], a[8]; for (int i = 0; i < 16; i++) w[i] = (u32)p[4 * i] << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) w[i] = w[i - 16] + (SHR(w[i - 15], 7) ^ SHR(w[i - 15], 18) ^ w[i - 15] >> 3) + w[i - 7] + (SHR(w[i - 2], 17) ^ SHR(w[i - 2], 19) ^ w[i - 2] >> 10);
    memcpy(a, h, 32);
    for (int i = 0; i < 64; i++) { u32 t1 = a[7] + (SHR(a[4], 6) ^ SHR(a[4], 11) ^ SHR(a[4], 25)) + ((a[4] & a[5]) ^ (~a[4] & a[6])) + SHA_K[i] + w[i];
        u32 t2 = (SHR(a[0], 2) ^ SHR(a[0], 13) ^ SHR(a[0], 22)) + ((a[0] & a[1]) ^ (a[0] & a[2]) ^ (a[1] & a[2]));
        memmove(a + 1, a, 28); a[4] += t1; a[0] = t1 + t2; }
    for (int i = 0; i < 8; i++) h[i] += a[i];
}
static void sha256(const u8 *p, u64 n, u8 out[32]) {
    u32 h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 }; u64 i = 0;
    for (; i + 64 <= n; i += 64) sha_block(h, p + i);
    u8 t[128] = { 0 }; u64 r = n - i; memcpy(t, p + i, r); t[r] = 0x80; int nb = r < 56 ? 64 : 128;
    for (int k = 0; k < 8; k++) t[nb - 1 - k] = (u8)((n * 8) >> (8 * k));
    for (int k = 0; k < nb; k += 64) sha_block(h, t + k);
    for (int k = 0; k < 32; k++) out[k] = (u8)(h[k / 4] >> (24 - 8 * (k % 4)));
}
#undef SHR
static void cs_be32(Buf *b, u32 v) { u8 t[4] = { v >> 24, v >> 16, v >> 8, v }; bput(b, t, 4); }
static void cs_be64(Buf *b, u64 v) { cs_be32(b, v >> 32); cs_be32(b, (u32)v); }
/* the ad-hoc signature of file[0, limit): a SuperBlob holding one CodeDirectory (version 0x20400,
 * flags adhoc | linker-signed, 16 KB pages), as ld64 writes it; text is __TEXT's file size */
static void cs_sign(Buf *out, const u8 *file, u64 limit, const char *ident, u64 text) {
    u32 nslots = (limit + 16383) / 16384, idn = strlen(ident) + 1, cdlen = 88 + idn + 32 * nslots;
    cs_be32(out, 0xfade0cc0); cs_be32(out, 20 + cdlen); cs_be32(out, 1); cs_be32(out, 0); cs_be32(out, 20);
    cs_be32(out, 0xfade0c02); cs_be32(out, cdlen); cs_be32(out, 0x20400); cs_be32(out, 0x20002); cs_be32(out, 88 + idn); cs_be32(out, 88); cs_be32(out, 0); cs_be32(out, nslots); cs_be32(out, limit);
    u8 sz[4] = { 32, 2, 0, 14 }; bput(out, sz, 4); cs_be32(out, 0); cs_be32(out, 0); cs_be32(out, 0); cs_be32(out, 0); cs_be64(out, 0); /* spare2, scatter, team, spare3, codeLimit64 */
    cs_be64(out, 0); cs_be64(out, text); cs_be64(out, 1); /* execSeg base, limit, flags: CS_EXECSEG_MAIN_BINARY */
    bput(out, ident, idn);
    for (u32 i = 0; i < nslots; i++) { u8 h[32]; u64 o = 16384ULL * i; sha256(file + o, limit - o < 16384 ? limit - o : 16384, h); bput(out, h, 32); }
}
static int macho_finish(Buf *img, int entry, const char *path) {
    const u64 base = 1ULL << 32, page = 16384; u64 code_end = img->n;
    while (img->n % page) { u8 z = 0; bput(img, &z, 1); }
    u64 text = img->n, link = text, sigoff = link + 16; u8 z[16] = { 0 }; bput(img, z, 16); /* LINKEDIT: 8 bytes of string table, then the signature */
    const char *ident = strrchr(path, '/'); ident = ident ? ident + 1 : path;
    u64 siglen = 20 + 88 + strlen(ident) + 1 + 32 * ((sigoff + page - 1) / page), sigpad = (siglen + 15) & ~15ULL;
    u8 *h = (u8 *)img->p; int o = 32;
#define W32(x) do { u32 t_ = (x); memcpy(h + o, &t_, 4); o += 4; } while (0)
#define W64(x) do { u64 t_ = (x); memcpy(h + o, &t_, 8); o += 8; } while (0)
#define NAME(s) do { memset(h + o, 0, 16); memcpy(h + o, s, strlen(s)); o += 16; } while (0)
#define SEG(name, va, vs, fo, fs, prot, ns) do { W32(0x19); W32(72 + 80 * (ns)); NAME(name); W64(va); W64(vs); W64(fo); W64(fs); W32(prot); W32(prot); W32(ns); W32(0); } while (0)
    SEG("__PAGEZERO", 0, SLOTS_P >= base ? base : page, 0, 0, 0, 0); /* a host with low tables (Linux) keeps them out of it */
    SEG("__TEXT", base, text, 0, text, 5, 1);
    NAME("__text"); NAME("__TEXT"); W64(base + MACHO_HDR); W64(code_end - MACHO_HDR); W32(MACHO_HDR); W32(2); W32(0); W32(0); W32(0x80000400); W32(0); W32(0); W32(0);
    SEG("__LINKEDIT", base + text, page * ((16 + sigpad + page - 1) / page), link, 16 + sigpad, 1, 0);
    W32(0x80000022); W32(48); for (int i = 0; i < 10; i++) W32(0);                    /* LC_DYLD_INFO_ONLY: nothing to rebase or bind */
    W32(0x2); W32(24); W32(link); W32(0); W32(link); W32(8);                           /* LC_SYMTAB: no symbols */
    W32(0xb); W32(80); for (int i = 0; i < 18; i++) W32(0);                            /* LC_DYSYMTAB */
    W32(0xe); W32(32); W32(12); memset(h + o, 0, 20); memcpy(h + o, "/usr/lib/dyld", 13); o += 20;
    H u = hbytes(img->p, code_end); W32(0x1b); W32(24); memcpy(h + o, &u, 16); h[o + 6] = (h[o + 6] & 0x0f) | 0x40; h[o + 8] = (h[o + 8] & 0x3f) | 0x80; o += 16;
    W32(0x32); W32(24); W32(1); W32(0x000b0000); W32(0x000b0000); W32(0);              /* LC_BUILD_VERSION: macOS 11.0, the first on Apple silicon */
    W32(0x80000028); W32(24); W64(entry); W64(0);                                      /* LC_MAIN */
    W32(0xc); W32(56); W32(24); W32(2); W32(0x05470000); W32(0x00010000); memset(h + o, 0, 32); memcpy(h + o, "/usr/lib/libSystem.B.dylib", 26); o += 32;
    W32(0x1d); W32(16); W32(sigoff); W32(sigpad);                                      /* LC_CODE_SIGNATURE */
    if (o != MACHO_HDR) die("Mach-O header is %d bytes, expected %d", o, MACHO_HDR);
    o = 0; W32(0xfeedfacf); W32(0x0100000c); W32(0); W32(2); W32(12); W32(MACHO_HDR - 32); W32(0x200085); W32(0); /* ARM64 EXECUTE; NOUNDEFS DYLDLINK TWOLEVEL PIE */
#undef W32
#undef W64
#undef NAME
#undef SEG
    Buf sig = { 0 }; cs_sign(&sig, (u8 *)img->p, sigoff, ident, text);
    if (sig.n != siglen) die("code signature is %d bytes, expected %d", (int)sig.n, (int)siglen);
    while (sig.n < sigpad) { u8 zz = 0; bput(&sig, &zz, 1); }
    bput(img, sig.p, sig.n); free(sig.p);
    unlink(path); /* a new inode: macOS caches the signature of the old file's vnode */
    FILE *f = fopen(path, "wb"); if (!f) die("cannot write %s", path);
    fwrite(img->p, 1, img->n, f); fclose(f); chmod(path, 0755); return img->n;
}
