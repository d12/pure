/* DEFLATE (RFC 1951) both ways, and CRC-32, for the `inflate`, `deflate` and `crc32` primitives (lib/zip.pure,
 * docs/compression.md).  Both are total functions of their bytes: inflate answers a status for every input (no
 * trap but arena exhaustion), and deflate is deterministic, the same bytes on every machine, since it uses integers
 * only and breaks every tie by position.  Results are written straight into the arena; the space is checked
 * before anything is written, and an inflate that outgrows its own limit stops at the limit. */
static const u16 zl_lbase[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const u8 zl_lext[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const u16 zl_dbase[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
static const u8 zl_dext[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
static const u8 zl_clord[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
static u32 zl_rev(u32 c, int n) { u32 r = 0; for (int i = 0; i < n; i++) { r = r << 1 | (c & 1); c >>= 1; } return r; }

/* ---- inflate.  A table of 2^maxlen entries per code (sym << 4 | len; 0 marks a hole an incomplete code leaves) */
typedef struct { const u8 *p; size_t n, i; u64 b; int k; } Zin;
static inline void zi_fill(Zin *z) { while (z->k <= 56) { z->b |= (u64)(z->i < z->n ? z->p[z->i] : 0) << z->k; z->i++; z->k += 8; } }
static inline u32 zi_bits(Zin *z, int n) { zi_fill(z); u32 v = (u32)(z->b & ((1ull << n) - 1)); z->b >>= n; z->k -= n; return v; }
static int zt_build(u16 *t, int *tb, const u8 *len, int n) { /* 0 if oversubscribed */
    int cnt[16] = { 0 }, mx = 0, next[16]; for (int i = 0; i < n; i++) { cnt[len[i]]++; if (len[i] > mx) mx = len[i]; } cnt[0] = 0;
    if (!mx) { *tb = 1; t[0] = t[1] = 0; return 1; }
    int left = 1; for (int l = 1; l < 16; l++) { left <<= 1; left -= cnt[l]; if (left < 0) return 0; }
    int code = 0; for (int l = 1; l < 16; l++) { code = (code + cnt[l - 1]) << 1; next[l] = code; }
    memset(t, 0, sizeof(u16) << mx);
    for (int s = 0; s < n; s++) { int l = len[s]; if (!l) continue; u32 r = zl_rev(next[l]++, l); for (u32 j = r; j < (1u << mx); j += 1u << l) t[j] = (u16)(s << 4 | l); }
    *tb = mx; return 1;
}
static inline int zt_dec(Zin *z, const u16 *t, int tb) { zi_fill(z); u16 e = t[z->b & ((1u << tb) - 1)]; if (!e) return -1; z->b >>= e & 15; z->k -= e & 15; return e >> 4; }
/* inflate in[0..n) into o[0..cap): 0 ok, 1 corrupt, 2 output past cap, 3 truncated; *end: bytes of input used, *on: output length */
static int zl_inflate(const u8 *in, size_t n, u8 *o, size_t cap, size_t *end, size_t *on) {
    static u16 lt[1 << 15], dt[1 << 15], ct[1 << 7], flt[1 << 9], fdt[1 << 5]; static int fl_b, fd_b;
    if (!fl_b) { u8 l[288]; for (int i = 0; i < 288; i++) l[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8; zt_build(flt, &fl_b, l, 288); for (int i = 0; i < 30; i++) l[i] = 5; zt_build(fdt, &fd_b, l, 30); }
    Zin z = { in, n, 0, 0, 0 }; size_t w = 0; int fin, st = 0;
    do {
        if (z.i > n + 8) { st = 3; break; }
        fin = zi_bits(&z, 1); int ty = zi_bits(&z, 2); const u16 *L, *D; int lb, db;
        if (ty == 0) { z.b >>= z.k & 7; z.k -= z.k & 7; size_t at = z.i - z.k / 8; z.i = at; z.b = 0; z.k = 0;
            if (at + 4 > n) { st = 3; break; } u32 ln = in[at] | in[at + 1] << 8, nl = in[at + 2] | in[at + 3] << 8; z.i += 4;
            if ((ln ^ 0xffff) != nl) { st = 1; break; } if (z.i + ln > n) { st = 3; break; } if (w + ln > cap) { st = 2; break; }
            memcpy(o + w, in + z.i, ln); w += ln; z.i += ln; continue; }
        if (ty == 3) { st = 1; break; }
        if (ty == 1) { L = flt; lb = fl_b; D = fdt; db = fd_b; }
        else { int hl = zi_bits(&z, 5) + 257, hd = zi_bits(&z, 5) + 1, hc = zi_bits(&z, 4) + 4, cb; u8 cl[19] = { 0 }, ln[320] = { 0 };
            if (hl > 286 || hd > 30) { st = 1; break; }
            for (int i = 0; i < hc; i++) cl[zl_clord[i]] = zi_bits(&z, 3);
            if (!zt_build(ct, &cb, cl, 19)) { st = 1; break; }
            for (int i = 0; i < hl + hd;) { int s = zt_dec(&z, ct, cb), r, v; if (s < 0 || z.i > n + 8) { st = s < 0 ? 1 : 3; break; }
                if (s < 16) { ln[i++] = s; continue; }
                if (s == 16) { if (!i) { st = 1; break; } v = ln[i - 1]; r = 3 + zi_bits(&z, 2); } else if (s == 17) { v = 0; r = 3 + zi_bits(&z, 3); } else { v = 0; r = 11 + zi_bits(&z, 7); }
                if (i + r > hl + hd) { st = 1; break; } while (r--) ln[i++] = v; }
            if (st) break;
            if (!ln[256] || !zt_build(lt, &lb, ln, hl) || !zt_build(dt, &db, ln + hl, hd)) { st = 1; break; }
            L = lt; D = dt; }
        for (;;) {
            int s = zt_dec(&z, L, lb); if (s < 0) { st = 1; break; }
            if (s < 256) { if (w >= cap || z.i > n + 8) { st = w >= cap ? 2 : 3; break; } o[w++] = (u8)s; continue; }
            if (s == 256) break;
            if (s > 285 || z.i > n + 8) { st = s > 285 ? 1 : 3; break; }
            u32 len = zl_lbase[s - 257] + zi_bits(&z, zl_lext[s - 257]); int ds = zt_dec(&z, D, db); if (ds < 0 || ds > 29) { st = 1; break; }
            u32 dist = zl_dbase[ds] + zi_bits(&z, zl_dext[ds]);
            if (dist > w) { st = 1; break; } if (w + len > cap) { st = 2; break; }
            u8 *d = o + w, *sr = d - dist; if (dist >= len) memcpy(d, sr, len); else for (u32 j = 0; j < len; j++) d[j] = sr[j]; w += len;
        }
    } while (!st && !fin);
    size_t at = z.i - z.k / 8; if (!st && at > n) st = 3;
    *end = st ? 0 : at; *on = st ? 0 : w; return st;
}
/* (inflate s off max): the raw DEFLATE stream at s[off..] as 1 status byte (0 ok, 1 corrupt, 2 longer than max,
 * 3 truncated), 8 bytes little-endian of where the stream ended in s, then the data (empty unless ok) */
static i64 inflate_prim(i64 s, i64 off, i64 max) {
    i64 n = *(i64 *)s; if (off < 0) off = 0; if (off > n) off = n; if (max < 0) max = 0;
    u64 *c = arena_ctl; i64 r = c[0]; u64 room = c[1] - c[0]; if (room < 32) __builtin_trap(); room -= 32;
    size_t cap = (u64)max < room ? (size_t)max : room, end, on; u8 *o = (u8 *)r + 17;
    int st = zl_inflate((u8 *)s + 8 + off, n - off, o, cap, &end, &on);
    if (st == 2 && (u64)max > cap) __builtin_trap(); /* the arena, not the program's limit, ran out: a resource trap */
    o[-9] = (u8)st; u64 e = st ? 0 : (u64)off + end; for (int i = 0; i < 8; i++) o[-8 + i] = (u8)(e >> 8 * i);
    i64 len = 9 + on; *(i64 *)r = len; if (len & 7) memset((u8 *)r + 8 + len, 0, 8 - (len & 7)); c[0] += 8 + ((len + 7) & ~7); return r;
}

/* ---- deflate: hash chains over a 32 KiB window, lazy matching from level 4, and per block the cheapest of
 * dynamic Huffman, fixed Huffman and stored */
typedef struct { u8 *o; size_t n; u64 b; int k; } Zo;
static inline void zo_put(Zo *z, u32 v, int nb) { z->b |= (u64)v << z->k; z->k += nb; while (z->k >= 8) { z->o[z->n++] = (u8)z->b; z->b >>= 8; z->k -= 8; } }
static void hf_lens(const u32 *f, int n, int lim, u8 *len) { /* length-limited Huffman code lengths; ties broken by symbol */
    static int idx[704], par[1408]; static u64 wt[1408]; static int dep[1408]; /* up to Brotli's 704 commands */ int m = 0;
    for (int i = 0; i < n; i++) { len[i] = 0; if (f[i]) idx[m++] = i; }
    if (!m) return; if (m == 1) { len[idx[0]] = 1; return; }
    for (int i = 1; i < m; i++) { int x = idx[i], j = i; while (j > 0 && (f[idx[j - 1]] > f[x] || (f[idx[j - 1]] == f[x] && idx[j - 1] > x))) { idx[j] = idx[j - 1]; j--; } idx[j] = x; }
    for (int i = 0; i < m; i++) wt[i] = f[idx[i]];
    int li = 0, ii = m, ni = m;
    for (int k = 0; k < m - 1; k++) { int a[2]; for (int t = 0; t < 2; t++) a[t] = li < m && (ii >= ni || wt[li] <= wt[ii]) ? li++ : ii++;
        wt[ni] = wt[a[0]] + wt[a[1]]; par[a[0]] = par[a[1]] = ni; ni++; }
    dep[ni - 1] = 0; for (int i = ni - 2; i >= 0; i--) dep[i] = dep[par[i]] + 1;
    int cnt[64] = { 0 }; for (int i = 0; i < m; i++) cnt[dep[i] > lim ? lim : dep[i]]++;
    u64 tot = 0; for (int l = 1; l <= lim; l++) tot += (u64)cnt[l] << (lim - l);
    while (tot > (1ull << lim)) { cnt[lim]--; for (int l = lim - 1; l > 0; l--) if (cnt[l]) { cnt[l]--; cnt[l + 1] += 2; break; } tot--; }
    int k = 0; for (int l = lim; l >= 1; l--) for (int c2 = 0; c2 < cnt[l]; c2++) len[idx[k++]] = (u8)l; /* rarest get the longest */
}
static void hf_codes(const u8 *len, int n, u16 *code) {
    int cnt[16] = { 0 }, next[16]; for (int i = 0; i < n; i++) cnt[len[i]]++; cnt[0] = 0;
    int c = 0; for (int l = 1; l < 16; l++) { c = (c + cnt[l - 1]) << 1; next[l] = c; }
    for (int i = 0; i < n; i++) code[i] = len[i] ? (u16)zl_rev(next[len[i]]++, len[i]) : 0;
}
static u8 zl_lcode[259]; static u8 zl_dc_lo[256], zl_dc_hi[256];
static void zl_tables(void) {
    if (zl_lcode[3]) return;
    for (int c = 0; c < 29; c++) for (int l = zl_lbase[c]; l < zl_lbase[c] + (1 << zl_lext[c]) && l <= 258; l++) zl_lcode[l] = c;
    zl_lcode[258] = 28;
    for (int c = 0; c < 30; c++) for (int d = zl_dbase[c]; d < zl_dbase[c] + (1 << zl_dext[c]); d++) { if (d <= 256) zl_dc_lo[d - 1] = c; else zl_dc_hi[(d - 1) >> 7] = c; }
}
static inline int zl_dcode(int d) { return d <= 256 ? zl_dc_lo[d - 1] : zl_dc_hi[(d - 1) >> 7]; }
#define ZB 16384 /* symbols per block */
static u16 zb_ll[ZB], zb_d[ZB]; static int zb_n;
static void zo_stored(Zo *o, const u8 *s, size_t a, size_t e, int fin) {
    do { size_t k = e - a > 65535 ? 65535 : e - a; zo_put(o, fin && a + k == e, 1); zo_put(o, 0, 2); if (o->k) zo_put(o, 0, 8 - o->k);
        zo_put(o, (u32)k, 16); zo_put(o, (u32)k ^ 0xffff, 16); memcpy(o->o + o->n, s + a, k); o->n += k; a += k; } while (a < e);
}
static void zo_block(Zo *o, const u8 *s, size_t a, size_t e, int fin) {
    u32 lf[286] = { 0 }, df[30] = { 0 }; u8 ll[286], dl[30], fll[288], fdl[30]; u16 lc[288], dc[30];
    for (int i = 0; i < zb_n; i++) if (zb_d[i]) { lf[257 + zl_lcode[zb_ll[i] - 256]]++; df[zl_dcode(zb_d[i])]++; } else lf[zb_ll[i]]++;
    lf[256] = 1;
    hf_lens(lf, 286, 15, ll); hf_lens(df, 30, 15, dl); int nd = 0; for (int i = 0; i < 30; i++) nd += dl[i] != 0; if (!nd) dl[0] = 1;
    for (int i = 0; i < 288; i++) fll[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8; for (int i = 0; i < 30; i++) fdl[i] = 5;
    u64 xb = 0, dyn = 0, fix = 0; for (int i = 0; i < 29; i++) xb += (u64)lf[257 + i] * zl_lext[i]; for (int i = 0; i < 30; i++) xb += (u64)df[i] * zl_dext[i];
    for (int i = 0; i < 286; i++) { dyn += (u64)lf[i] * ll[i]; fix += (u64)lf[i] * fll[i]; } for (int i = 0; i < 30; i++) { dyn += (u64)df[i] * dl[i]; fix += (u64)df[i] * 5; }
    /* the dynamic header: code lengths, run-length coded with 16/17/18 */
    int hl = 286, hd = 30; while (hl > 257 && !ll[hl - 1]) hl--; while (hd > 1 && !dl[hd - 1]) hd--;
    u8 all[316], rs[316], rx[316]; int nr = 0; memcpy(all, ll, hl); memcpy(all + hl, dl, hd); int tn = hl + hd;
    for (int i = 0; i < tn;) { int v = all[i], r = 1; while (i + r < tn && all[i + r] == v) r++; i += r;
        if (!v) { while (r >= 11) { int k = r > 138 ? 138 : r; rs[nr] = 18; rx[nr++] = k - 11; r -= k; } if (r >= 3) { rs[nr] = 17; rx[nr++] = r - 3; r = 0; } while (r--) { rs[nr] = 0; rx[nr++] = 0; } }
        else { rs[nr] = v; rx[nr++] = 0; r--; while (r >= 3) { int k = r > 6 ? 6 : r; rs[nr] = 16; rx[nr++] = k - 3; r -= k; } while (r-- > 0) { rs[nr] = v; rx[nr++] = 0; } } }
    u32 cf[19] = { 0 }; u8 cl[19]; u16 cc[19]; for (int i = 0; i < nr; i++) cf[rs[i]]++; hf_lens(cf, 19, 7, cl); hf_codes(cl, 19, cc);
    int hc = 19; while (hc > 4 && !cl[zl_clord[hc - 1]]) hc--;
    dyn += 14 + 3 * hc; for (int i = 0; i < nr; i++) dyn += cl[rs[i]] + (rs[i] == 16 ? 2 : rs[i] == 17 ? 3 : rs[i] == 18 ? 7 : 0);
    dyn += xb + 3; fix += xb + 3;
    u64 sto = 0; { size_t m = e - a; u64 nb = m ? (m + 65534) / 65535 : 1; sto = 8 * (u64)m + nb * 40 + 8; }
    if (sto <= dyn && sto <= fix) { zo_stored(o, s, a, e, fin); return; }
    const u8 *L = ll, *D = dl;
    if (fix <= dyn) { L = fll; D = fdl; hf_codes(fll, 288, lc); hf_codes(fdl, 30, dc); zo_put(o, fin, 1); zo_put(o, 1, 2); }
    else { hf_codes(ll, 286, lc); hf_codes(dl, 30, dc); zo_put(o, fin, 1); zo_put(o, 2, 2); zo_put(o, hl - 257, 5); zo_put(o, hd - 1, 5); zo_put(o, hc - 4, 4);
        for (int i = 0; i < hc; i++) zo_put(o, cl[zl_clord[i]], 3);
        for (int i = 0; i < nr; i++) { zo_put(o, cc[rs[i]], cl[rs[i]]); if (rs[i] >= 16) zo_put(o, rx[i], rs[i] == 16 ? 2 : rs[i] == 17 ? 3 : 7); } }
    for (int i = 0; i < zb_n; i++) {
        if (!zb_d[i]) { zo_put(o, lc[zb_ll[i]], L[zb_ll[i]]); continue; }
        int len = zb_ll[i] - 256, c = zl_lcode[len], d = zb_d[i], dcd = zl_dcode(d);
        zo_put(o, lc[257 + c], L[257 + c]); if (zl_lext[c]) zo_put(o, len - zl_lbase[c], zl_lext[c]);
        zo_put(o, dc[dcd], D[dcd]); if (zl_dext[dcd]) zo_put(o, d - zl_dbase[dcd], zl_dext[dcd]); }
    zo_put(o, lc[256], L[256]);
}
static size_t zl_deflate(const u8 *s, size_t n, int level, u8 *out) {
    static int32_t head[1 << 15], prev[1 << 15];
    static const u16 chain[10] = { 0, 4, 8, 16, 16, 32, 128, 256, 1024, 4096 }, nice[10] = { 0, 8, 16, 32, 32, 64, 128, 258, 258, 258 };
    Zo o = { out, 0, 0, 0 }; zl_tables();
    if (level <= 0 || n == 0) { if (n == 0 && level > 0) { zo_put(&o, 1, 1); zo_put(&o, 1, 2); zo_put(&o, 0, 7); } else zo_stored(&o, s, 0, n, 1); if (o.k) zo_put(&o, 0, 8 - o.k); return o.n; }
    memset(head, 0xff, sizeof head); int lazy = level >= 4, mc = chain[level], nl = nice[level];
    size_t bs = 0, ep = 0; zb_n = 0;
#define ZH(p) ((((u32)s[p] << 10) ^ ((u32)s[(p) + 1] << 5) ^ s[(p) + 2]) & 0x7fff)
#define ZINS(p) do { if ((p) + 3 <= n) { u32 h_ = ZH(p); prev[(p) & 0x7fff] = head[h_]; head[h_] = (int32_t)(p); } } while (0)
#define ZFLUSH(fin) do { zo_block(&o, s, bs, ep, fin); bs = ep; zb_n = 0; } while (0)
#define ZLIT(p) do { zb_ll[zb_n] = s[p]; zb_d[zb_n++] = 0; ep++; if (zb_n == ZB) ZFLUSH(0); } while (0)
#define ZMAT(l, d) do { zb_ll[zb_n] = (u16)(256 + (l)); zb_d[zb_n++] = (u16)(d); ep += (l); if (zb_n == ZB) ZFLUSH(0); } while (0)
    int pl = 0, pd = 0, hp = 0; size_t p = 0;
    while (p < n) {
        int bl = 0, bd = 0; size_t mx = n - p > 258 ? 258 : n - p;
        if (mx >= 3 && (!lazy || pl < nl)) { u32 h = ZH(p); int32_t c = head[h]; int ch = mc;
            while (c >= 0 && p - (size_t)c <= 32768 && ch--) { const u8 *a = s + c, *b = s + p;
                if (a[bl] == b[bl] && a[0] == b[0]) { size_t l = 0; while (l < mx && a[l] == b[l]) l++; if ((int)l > bl) { bl = (int)l; bd = (int)(p - c); if (l >= (size_t)nl || l >= mx) break; } }
                int32_t nx = prev[c & 0x7fff]; if (nx >= c) break; c = nx; } }
        if (bl < 3 || (bl == 3 && bd > 4096)) bl = 0; /* a far three-byte match costs more than three literals */
        if (!lazy) { ZINS(p); if (bl) { ZMAT(bl, bd); for (size_t q = p + 1; q < p + bl; q++) ZINS(q); p += bl; } else { ZLIT(p); p++; } continue; }
        ZINS(p);
        if (hp && pl >= 3 && bl <= pl) { ZMAT(pl, pd); for (size_t q = p + 1; q < p - 1 + pl; q++) ZINS(q); p = p - 1 + pl; pl = 0; hp = 0; continue; }
        if (hp) ZLIT(p - 1);
        pl = bl; pd = bd; hp = 1; p++;
    }
    if (hp) { if (pl >= 3) ZMAT(pl, pd); else ZLIT(p - 1); }
    ZFLUSH(1); if (o.k) zo_put(&o, 0, 8 - o.k); return o.n;
#undef ZH
#undef ZINS
#undef ZFLUSH
#undef ZLIT
#undef ZMAT
}
static size_t zl_bound(size_t n) { return n + n / 1000 + 128; }
/* (deflate s level): the raw DEFLATE stream of s; level 0 stores, 1-9 trade speed for size (6 is zlib's default) */
static i64 deflate_prim(i64 s, i64 level) {
    i64 n = *(i64 *)s; if (level < 0) level = 6; if (level > 9) level = 9;
    u64 *c = arena_ctl; i64 r = c[0]; size_t cap = zl_bound(n); if (c[1] - c[0] < 16 + cap) __builtin_trap();
    size_t len = zl_deflate((u8 *)s + 8, n, (int)level, (u8 *)r + 8);
    *(i64 *)r = len; if (len & 7) memset((u8 *)r + 8 + len, 0, 8 - (len & 7)); c[0] += 8 + ((len + 7) & ~7); return r;
}
/* (crc32 crc s): CRC-32 (ISO-HDLC: zip, gzip, PNG) of s continued from crc; (crc32 0 s) is the checksum of s */
static u32 zl_crct[8][256];
static i64 crc32_prim(i64 crc, i64 s) {
    if (!zl_crct[0][1]) { for (u32 i = 0; i < 256; i++) { u32 c = i; for (int k = 0; k < 8; k++) c = c >> 1 ^ (0xedb88320u & -(c & 1)); zl_crct[0][i] = c; }
        for (u32 i = 0; i < 256; i++) for (int t = 1; t < 8; t++) zl_crct[t][i] = zl_crct[t - 1][i] >> 8 ^ zl_crct[0][zl_crct[t - 1][i] & 255]; }
    u32 c = ~(u32)crc; const u8 *p = (u8 *)s + 8; i64 n = *(i64 *)s;
    for (; n >= 8; p += 8, n -= 8) { u32 a = c ^ (p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24), b = p[4] | p[5] << 8 | p[6] << 16 | (u32)p[7] << 24;
        c = zl_crct[7][a & 255] ^ zl_crct[6][a >> 8 & 255] ^ zl_crct[5][a >> 16 & 255] ^ zl_crct[4][a >> 24] ^ zl_crct[3][b & 255] ^ zl_crct[2][b >> 8 & 255] ^ zl_crct[1][b >> 16 & 255] ^ zl_crct[0][b >> 24]; }
    while (n--) c = c >> 8 ^ zl_crct[0][(c ^ *p++) & 255];
    return (i64)(u32)~c;
}
