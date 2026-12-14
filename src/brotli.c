/* Brotli (RFC 7932) compression for the `brotli` primitive (framework/http.pure, framework/assets.pure,
 * docs/compression.md).  In-tree like deflate.c, not behind the foreign boundary: that boundary is for crypto and
 * TLS only (AGENTS.md).  Deterministic for the same reason deflate is: integers only, and every tie (hash chains,
 * Huffman construction, context clustering) is broken by position or symbol, so the same bytes come out on every
 * machine.  The stream uses one block type per category, no static dictionary, and per meta-block a literal
 * context map (UTF-8 context mode, its 64 contexts merged greedily into at most BR_NT trees), Huffman codes, and
 * the last-distance cache; each meta-block falls back to stored when that is smaller.  Results are written straight
 * into the arena; the space (input + 5 bytes per meta-block + 16) is checked before anything is written. */
static const u32 br_ibase[24] = { 0, 1, 2, 3, 4, 5, 6, 8, 10, 14, 18, 26, 34, 50, 66, 98, 130, 194, 322, 578, 1090, 2114, 6210, 22594 };
static const u8 br_iext[24] = { 0, 0, 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 7, 8, 9, 10, 12, 14, 24 };
static const u32 br_cbase[24] = { 2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 14, 18, 22, 30, 38, 54, 70, 102, 134, 198, 326, 582, 1094, 2118 };
static const u8 br_cext[24] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 7, 8, 9, 10, 24 };
static const u8 br_clord[18] = { 1, 2, 3, 4, 0, 5, 17, 6, 16, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
static const u8 br_clv[6] = { 0, 7, 3, 2, 1, 15 }, br_cln[6] = { 2, 4, 3, 2, 2, 4 }; /* the fixed code for code-length-code lengths */
#define BR_MB (1u << 20) /* bytes per meta-block, before the last command's copy */
#define BR_NT 8 /* literal trees per meta-block at most */
typedef struct { u32 ins, len, dist; } BrCmd; /* dist 0: no copy (the meta-block's last command) */
static BrCmd *br_cmd; static size_t br_nc, br_cc;
static int32_t br_head[1 << 17], *br_prev; static size_t br_pc;
static u8 *br_tmp; static size_t br_tc;
static u32 br_ring[4]; /* the decoder's last four distances, [0] the latest */

static inline int br_lg(u32 v) { return 31 - __builtin_clz(v); }
static int br_icode(u32 v) {
    if (v < 6) return (int)v; if (v < 130) { int k = br_lg(v - 2) - 1; return (k << 1) + (int)((v - 2) >> k) + 2; }
    return v < 2114 ? br_lg(v - 66) + 10 : v < 6210 ? 21 : v < 22594 ? 22 : 23;
}
static int br_ccode(u32 v) {
    if (v < 10) return (int)v - 2; if (v < 134) { int k = br_lg(v - 6) - 1; return (k << 1) + (int)((v - 6) >> k) + 4; }
    return v < 2118 ? br_lg(v - 70) + 12 : 23;
}
static int br_cmdcode(int ic, int cc, int last) {
    u32 b = (u32)(cc & 7) | (u32)(ic & 7) << 3;
    if (last && ic < 8 && cc < 16) return (int)(cc < 8 ? b : b | 64);
    u32 off = 2u * ((u32)(cc >> 3) + 3u * (u32)(ic >> 3)); off = (off << 5) + 64 + ((0x520D40u >> off) & 0xC0); return (int)(off | b);
}
/* the distance code for d against ring rg: 0-3 name a cached distance, 16+ carry nb extra bits */
static int br_dcode(u32 d, const u32 *rg, u32 *ex, int *nb) {
    for (int j = 0; j < 4; j++) if (d == rg[j]) { *nb = 0; *ex = 0; return j; }
    u32 x = d + 3; int hb = 31 - __builtin_clz(x), k = hb - 1; *nb = k; *ex = x & ((1u << k) - 1); return 16 + 2 * (k - 1) + (int)((x >> k) & 1);
}
static void br_push(u32 ins, u32 len, u32 dist) {
    if (br_nc == br_cc) { br_cc = br_cc ? 2 * br_cc : 4096; br_cmd = realloc(br_cmd, br_cc * sizeof *br_cmd); if (!br_cmd) __builtin_trap(); }
    br_cmd[br_nc++] = (BrCmd){ ins, len, dist };
}
static void br_varlen8(Zo *o, u32 v) { if (!v) { zo_put(o, 0, 1); return; } int k = 31 - __builtin_clz(v); zo_put(o, 1, 1); zo_put(o, (u32)k, 3); zo_put(o, v - (1u << k), k); }
/* one prefix code: simple for one or two symbols, else complex (code lengths run-length coded with 16 and 17, whose
 * consecutive repeats multiply as RFC 7932 3.5 says).  len[] gets the lengths the symbols are then written with. */
static void br_tree(Zo *o, const u32 *f, int n, int abits, u8 *len, u16 *code) {
    hf_lens(f, n, 15, len); int cnt = 0, s2[2] = { 0, 0 }; for (int i = 0; i < n; i++) if (len[i]) { if (cnt < 2) s2[cnt] = i; cnt++; }
    if (cnt <= 2) { zo_put(o, 1, 2); zo_put(o, cnt == 2, 2); zo_put(o, (u32)s2[0], abits); if (cnt == 2) zo_put(o, (u32)s2[1], abits);
        if (cnt < 2) len[s2[0]] = 0; hf_codes(len, n, code); return; }
    hf_codes(len, n, code);
    static u8 tk[720], tx[720]; int nt = 0, last = n, prev = 8; while (!len[last - 1]) last--;
    for (int i = 0; i < last;) { int v = len[i], r = 1; while (i + r < last && len[i + r] == v) r++; i += r;
        if (!v) { if (r == 11) { tk[nt] = 0; tx[nt++] = 0; r--; }
            if (r < 3) while (r--) { tk[nt] = 0; tx[nt++] = 0; }
            else { int st = nt; r -= 3; for (;;) { tk[nt] = 17; tx[nt++] = (u8)(r & 7); r >>= 3; if (!r) break; r--; }
                for (int a = st, b = nt - 1; a < b; a++, b--) { u8 t = tx[a]; tx[a] = tx[b]; tx[b] = t; } } }
        else { if (prev != v) { tk[nt] = (u8)v; tx[nt++] = 0; r--; } if (r == 7) { tk[nt] = (u8)v; tx[nt++] = 0; r--; }
            if (r < 3) while (r-- > 0) { tk[nt] = (u8)v; tx[nt++] = 0; }
            else { int st = nt; r -= 3; for (;;) { tk[nt] = 16; tx[nt++] = (u8)(r & 3); r >>= 2; if (!r) break; r--; }
                for (int a = st, b = nt - 1; a < b; a++, b--) { u8 t = tx[a]; tx[a] = tx[b]; tx[b] = t; } }
            prev = v; } }
    u32 cf[18] = { 0 }; u8 cl[18]; u16 cc[18]; for (int i = 0; i < nt; i++) cf[tk[i]]++; hf_lens(cf, 18, 5, cl);
    int nu = 0; for (int i = 0; i < 18; i++) nu += cl[i] != 0;
    int skip = 0; if (!cl[br_clord[0]] && !cl[br_clord[1]]) skip = cl[br_clord[2]] ? 2 : 3;
    int upto = 18; if (nu > 1) while (upto > 0 && !cl[br_clord[upto - 1]]) upto--;
    zo_put(o, (u32)skip, 2); for (int i = skip; i < upto; i++) zo_put(o, br_clv[cl[br_clord[i]]], br_cln[cl[br_clord[i]]]);
    if (nu == 1) memset(cl, 0, sizeof cl); /* a single code-length symbol is read with no bits */
    hf_codes(cl, 18, cc);
    for (int i = 0; i < nt; i++) { zo_put(o, cc[tk[i]], cl[tk[i]]); if (tk[i] >= 16) zo_put(o, tx[i], tk[i] == 16 ? 2 : 3); }
}
/* log2(x) in 16.16 fixed point by repeated squaring: integers only, so the clustering decides alike everywhere */
static u32 br_l2t[4096]; static int br_l2ok;
static u64 br_l2(u64 x) {
    if (x < 4096 && br_l2ok) return br_l2t[x]; if (x < 2) return 0;
    int e = 63 - __builtin_clzll(x); u64 m = e >= 31 ? x >> (e - 31) : x << (31 - e), r = (u64)e << 16;
    for (int i = 15; i >= 0; i--) { m = (m * m) >> 31; if (m >> 32) { m >>= 1; r |= 1ull << i; } }
    return r;
}
static const u8 br_lut0[128] = { 0,0,0,0,0,0,0,0,0,4,4,0,0,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,8,12,16,12,12,20,12,16,24,28,12,12,32,12,36,12,
    44,44,44,44,44,44,44,44,44,44,32,32,24,40,28,12,12,48,52,52,52,48,52,52,52,48,52,52,52,52,52,48,52,52,52,52,52,48,52,52,52,52,52,24,12,28,12,12,
    12,56,60,60,60,56,60,60,60,56,60,60,60,60,60,56,60,60,60,60,60,56,60,60,60,60,60,24,12,28,12,0 };
static const u8 br_lut1[128] = { 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,2,2,2,2,2,2,2,2,2,2,1,1,1,1,1,1,
    1,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,1,1,1,1,1,1,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,1,1,1,1,0 };
/* the UTF8 context mode's context of the literal at s[p] (RFC 7932 7.1: Lut0[p1] | Lut1[p2]) */
static inline int br_ctx(const u8 *s, size_t p) {
    int p1 = p ? s[p - 1] : 0, p2 = p > 1 ? s[p - 2] : 0;
    return (p1 < 128 ? br_lut0[p1] : (p1 >= 192 ? 2 : 0) | (p1 & 1)) | (p2 < 128 ? br_lut1[p2] : p2 >= 224 ? 2 : 0);
}
/* the cost in bits (16.16) of adding histogram h (total ht, nonzero symbols nz[0..nn)) to tree t (total tt): the
 * entropy it adds, plus ~6 bits for each symbol new to t (its code length in the header) */
static i64 br_join(const u32 *t, u32 tt, const u32 *h, u32 ht, const u8 *nz, int nn) {
    i64 d = (i64)((u64)(tt + ht) * br_l2(tt + ht)) - (i64)((u64)tt * br_l2(tt));
    for (int k = 0; k < nn; k++) { int i = nz[k]; u32 a = t ? t[i] : 0, b = a + h[i]; d -= (i64)((u64)b * br_l2(b)) - (i64)((u64)a * br_l2(a)); if (!a) d += 6 << 16; }
    return d;
}
/* the literal context map: the 64 contexts' histograms grouped into at most BR_NT trees.  Greedy by size (ties by
 * context): a context opens a tree when sharing any costs 200 bits more than coding it alone; then one pass moves
 * each context to the tree where it costs least.  Returns the tree count. */
static int br_cluster(u32 lh[64][256], u8 *map, u32 th[BR_NT][256]) {
    if (!br_l2ok) { for (u32 i = 2; i < 4096; i++) br_l2t[i] = (u32)br_l2(i); br_l2ok = 1; }
    static u8 nz[64][256]; static u32 sub[256]; int nn[64], ord[64], nt = 0, nc = 0; u32 lt[64], tt[BR_NT] = { 0 };
    for (int c = 0; c < 64; c++) { lt[c] = 0; nn[c] = 0; map[c] = 0; for (int i = 0; i < 256; i++) if (lh[c][i]) { lt[c] += lh[c][i]; nz[c][nn[c]++] = (u8)i; } if (lt[c]) ord[nc++] = c; }
    for (int i = 1; i < nc; i++) { int x = ord[i], j = i; while (j > 0 && lt[ord[j - 1]] < lt[x]) { ord[j] = ord[j - 1]; j--; } ord[j] = x; }
    memset(th, 0, sizeof(u32) * BR_NT * 256);
    for (int k = 0; k < nc; k++) { int c = ord[k], best = -1; i64 bd = 0, own = br_join(NULL, 0, lh[c], lt[c], nz[c], nn[c]);
        for (int t = 0; t < nt; t++) { i64 d = br_join(th[t], tt[t], lh[c], lt[c], nz[c], nn[c]); if (best < 0 || d < bd) { best = t; bd = d; } }
        if (nt < BR_NT && (best < 0 || bd - own > (i64)200 << 16)) best = nt++;
        map[c] = (u8)best; for (int j = 0; j < nn[c]; j++) th[best][nz[c][j]] += lh[c][nz[c][j]]; tt[best] += lt[c]; }
    u8 m2[64]; memcpy(m2, map, 64);
    for (int k = 0; k < nc; k++) { int c = ord[k], best = 0; i64 bd = 0;
        for (int t = 0; t < nt; t++) { const u32 *b = th[t]; u32 bt = tt[t];
            if (t == map[c]) { memcpy(sub, th[t], sizeof sub); for (int j = 0; j < nn[c]; j++) sub[nz[c][j]] -= lh[c][nz[c][j]]; b = sub; bt -= lt[c]; }
            i64 d = br_join(b, bt, lh[c], lt[c], nz[c], nn[c]); if (t == 0 || d < bd) { best = t; bd = d; } }
        m2[c] = (u8)best; }
    int rn[BR_NT], n = 0; for (int t = 0; t < BR_NT; t++) rn[t] = -1;
    for (int c = 0; c < 64; c++) { if (!lt[c]) { map[c] = 0; continue; } if (rn[m2[c]] < 0) rn[m2[c]] = n++; map[c] = (u8)rn[m2[c]]; }
    memset(th, 0, sizeof(u32) * BR_NT * 256); for (int c = 0; c < 64; c++) for (int j = 0; j < nn[c]; j++) th[map[c]][nz[c][j]] += lh[c][nz[c][j]];
    return n ? n : 1;
}
/* one compressed meta-block of s[a..e) from its commands; rg is the decoder's distance ring, advanced as it will be */
static void br_meta(Zo *o, const u8 *s, size_t a, size_t e, const BrCmd *cm, size_t nc, u32 *rg, int ctx) {
    static u32 lh[64][256], th[BR_NT][256]; static u8 ll[BR_NT][256]; static u16 lcd[BR_NT][256];
    static u16 *kc; static u8 *kd, *kn; static u32 *kx; static size_t kcap;
    if (nc > kcap) { kcap = nc; kc = realloc(kc, nc * 2); kd = realloc(kd, nc); kn = realloc(kn, nc); kx = realloc(kx, nc * 4); if (!kc || !kd || !kn || !kx) __builtin_trap(); }
    u32 cf[704] = { 0 }, df[64] = { 0 }; u8 cl[704], dl[64], map[64]; u16 cc[704], dc[64];
    size_t p = a;
    for (size_t k = 0; k < nc; k++) { const BrCmd *c = &cm[k];
        for (u32 j = 0; j < c->ins; j++, p++) lh[ctx ? br_ctx(s, p) : 0][s[p]]++;
        u32 ex = 0; int nb = 0, dcd = c->dist ? br_dcode(c->dist, rg, &ex, &nb) : 0;
        int cmd = br_cmdcode(br_icode(c->ins), br_ccode(c->dist ? c->len : 4), dcd == 0); cf[cmd]++;
        kc[k] = (u16)cmd; kd[k] = (u8)dcd; kn[k] = (u8)nb; kx[k] = ex;
        if (c->dist) { if (cmd >= 128) df[dcd]++; if (dcd) { rg[3] = rg[2]; rg[2] = rg[1]; rg[1] = rg[0]; rg[0] = c->dist; } p += c->len; } }
    int nt = ctx ? br_cluster(lh, map, th) : 1;
    if (nt == 1) { memset(th[0], 0, sizeof th[0]); for (int c = 0; c < 64; c++) { map[c] = 0; for (int i = 0; i < 256; i++) th[0][i] += lh[c][i]; } }
    size_t m = e - a - 1; int nib = m < (1u << 16) ? 4 : m < (1u << 20) ? 5 : 6;
    zo_put(o, 0, 1); zo_put(o, (u32)(nib - 4), 2); zo_put(o, (u32)m, 4 * nib); zo_put(o, 0, 1);
    zo_put(o, 0, 1); zo_put(o, 0, 1); zo_put(o, 0, 1); zo_put(o, 0, 2); zo_put(o, 0, 4); /* one block type each; NPOSTFIX 0, NDIRECT 0 */
    zo_put(o, 2, 2); /* context mode UTF8 */
    br_varlen8(o, (u32)(nt - 1));
    if (nt > 1) { u32 mf[BR_NT] = { 0 }; u8 ml[BR_NT]; u16 mc[BR_NT]; for (int c = 0; c < 64; c++) mf[map[c]]++;
        zo_put(o, 0, 1); /* RLEMAX 0: each symbol is a tree */
        br_tree(o, mf, nt, 32 - __builtin_clz((u32)nt - 1), ml, mc);
        for (int c = 0; c < 64; c++) zo_put(o, mc[map[c]], ml[map[c]]);
        zo_put(o, 0, 1); } /* no inverse move-to-front */
    br_varlen8(o, 0); /* one distance tree */
    for (int t = 0; t < nt; t++) br_tree(o, th[t], 256, 8, ll[t], lcd[t]);
    br_tree(o, cf, 704, 10, cl, cc); br_tree(o, df, 64, 6, dl, dc);
    p = a;
    for (size_t k = 0; k < nc; k++) { const BrCmd *c = &cm[k]; int cmd = kc[k], ic = br_icode(c->ins), xc = br_ccode(c->dist ? c->len : 4);
        zo_put(o, cc[cmd], cl[cmd]); if (br_iext[ic]) zo_put(o, c->ins - br_ibase[ic], br_iext[ic]); if (br_cext[xc]) zo_put(o, (c->dist ? c->len : 4) - br_cbase[xc], br_cext[xc]);
        for (u32 j = 0; j < c->ins; j++, p++) { int t = map[ctx ? br_ctx(s, p) : 0]; zo_put(o, lcd[t][s[p]], ll[t][s[p]]); }
        if (!c->dist) break;
        if (cmd >= 128) { zo_put(o, dc[kd[k]], dl[kd[k]]); if (kn[k]) zo_put(o, kx[k], kn[k]); }
        p += c->len; }
    for (int c = 0; c < (ctx ? 64 : 1); c++) memset(lh[c], 0, sizeof lh[c]); /* zero for the next meta-block */
}
static void br_stored(Zo *o, const u8 *s, size_t a, size_t e) {
    size_t m = e - a - 1; int nib = m < (1u << 16) ? 4 : m < (1u << 20) ? 5 : 6;
    zo_put(o, 0, 1); zo_put(o, (u32)(nib - 4), 2); zo_put(o, (u32)m, 4 * nib); zo_put(o, 1, 1); if (o->k) zo_put(o, 0, 8 - o->k);
    memcpy(o->o + o->n, s + a, e - a); o->n += e - a;
}
/* the meta-block of commands br_cmd[0..br_nc) covering s[a..e): compressed into scratch, kept if smaller than stored */
static void br_flush(Zo *o, const u8 *s, size_t a, size_t e, int q) {
    if (e == a) return;
    size_t need = 2 * (e - a) + 65536; if (need > br_tc) { br_tc = need; br_tmp = realloc(br_tmp, need); if (!br_tmp) __builtin_trap(); }
    if (q > 0) { u32 rg[4]; memcpy(rg, br_ring, sizeof rg); Zo t = { br_tmp, 0, o->b, o->k };
        br_meta(&t, s, a, e, br_cmd, br_nc, rg, q >= 2);
        u64 cb = 8 * (u64)t.n + (u64)t.k - (u64)o->k, sb = 8 * (u64)(e - a) + 40;
        if (cb < sb) { memcpy(o->o + o->n, t.o, t.n); o->n += t.n; o->b = t.b; o->k = t.k; memcpy(br_ring, rg, sizeof rg); br_nc = 0; return; } }
    br_stored(o, s, a, e); br_nc = 0;
}
static inline u32 br_h4(const u8 *p, int hb) { u32 v = (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; return (v * 0x1E35A7BDu) >> (32 - hb); }
static inline size_t br_mlen(const u8 *a, const u8 *b, size_t mx) { size_t l = 0; while (l + 8 <= mx) { u64 x, y; memcpy(&x, a + l, 8); memcpy(&y, b + l, 8); if (x != y) return l + (size_t)(__builtin_ctzll(x ^ y) >> 3); l += 8; } while (l < mx && a[l] == b[l]) l++; return l; }
/* the brotli stream of s[0..n) at quality q (0 stored, 1-11) into out; returns its length */
static size_t br_compress(const u8 *s, size_t n, int q, u8 *out) {
    static const u16 chain[12] = { 0, 4, 8, 16, 16, 32, 64, 128, 256, 1024, 2048, 4096 }, nice[12] = { 0, 16, 24, 32, 32, 64, 128, 192, 258, 258, 512, 1024 };
    int lg = 10; while (lg < 22 && ((size_t)1 << lg) - 16 < n) lg++;
    Zo o = { out, 0, 0, 0 };
    if (lg == 16) zo_put(&o, 0, 1); else if (lg == 17) zo_put(&o, 1, 7); else if (lg > 17) { zo_put(&o, 1, 1); zo_put(&o, (u32)(lg - 17), 3); } else { zo_put(&o, 1, 4); zo_put(&o, (u32)(lg - 8), 3); }
    br_ring[0] = 4; br_ring[1] = 11; br_ring[2] = 15; br_ring[3] = 16; br_nc = 0;
    size_t maxd = ((size_t)1 << lg) - 16, mask = ((size_t)1 << lg) - 1, mb = 0, ls = 0, p = 0;
    if (q <= 0) { for (size_t a = 0; a < n; a += BR_MB) br_stored(&o, s, a, a + BR_MB < n ? a + BR_MB : n); }
    else {
        if (((size_t)1 << lg) > br_pc) { br_pc = (size_t)1 << lg; br_prev = realloc(br_prev, br_pc * sizeof *br_prev); if (!br_prev) __builtin_trap(); }
        int hb = 10; while (hb < 17 && ((size_t)1 << hb) < n) hb++; memset(br_head, 0xff, sizeof(int32_t) << hb);
        int mc = chain[q], nl = nice[q], lazy = q >= 4; u32 rg[4] = { 4, 11, 15, 16 };
#define BR_INS(x) do { if ((x) + 4 <= n) { u32 h_ = br_h4(s + (x), hb); br_prev[(x) & mask] = br_head[h_]; br_head[h_] = (int32_t)(x); } } while (0)
        size_t ip = 0; /* positions below ip are in the hash */
        while (p + 4 <= n) {
            if (p - mb >= BR_MB) { if (p > ls) br_push((u32)(p - ls), 0, 0); br_flush(&o, s, mb, p, q); mb = ls = p; }
            size_t bl = 0, bd = 0; i64 bs = 0; int steps = 0;
            for (;;) { /* the best match at p, then (lazy) whether one at p+1 scores enough better to emit s[p] as a literal */
                size_t mx = n - p > BR_MB ? BR_MB : n - p, l1 = 0, d1 = 0; i64 s1 = 0;
                for (int j = 0; j < (q < 4 ? 1 : 4); j++) { size_t d = rg[j]; if (d > p || d > maxd) continue; size_t l = br_mlen(s + p - d, s + p, mx);
                    i64 sc = (i64)135 * (i64)l + (j ? 1920 - 39 : 1920 + 15); if (l >= (j ? 4u : 3u) && sc > s1) { l1 = l; d1 = d; s1 = sc; } }
                while (ip < p) { BR_INS(ip); ip++; }
                int32_t c = br_head[br_h4(s + p, hb)]; int ch = mc;
                while (c >= 0 && p - (size_t)c <= maxd && ch-- > 0 && l1 < mx) { const u8 *x = s + c, *y = s + p;
                    if (x[l1] == y[l1]) { size_t l = br_mlen(x, y, mx);
                        if (l >= 4) { size_t d = p - (size_t)c; i64 sc = 1920 + (i64)135 * (i64)l - 30 * (63 - __builtin_clzll(d));
                            if (sc > s1) { l1 = l; d1 = d; s1 = sc; if (l >= (size_t)nl) break; } } }
                    int32_t nx = br_prev[(size_t)c & mask]; if (nx >= c) break; c = nx; }
                if (!steps) { bl = l1; bd = d1; bs = s1; if (!bl || !lazy || p + 5 > n || bl >= (size_t)nl) break; steps++; p++; continue; }
                if (l1 && s1 > bs + 175) { bl = l1; bd = d1; bs = s1; if (++steps > 4 || p + 5 > n) break; p++; continue; }
                p--; break; }
            if (!bl) { p++; continue; }
            br_push((u32)(p - ls), (u32)bl, (u32)bd);
            if (bd != rg[0]) { int j = 0; while (j < 3 && rg[j] != bd) j++; for (; j > 0; j--) rg[j] = rg[j - 1]; rg[0] = (u32)bd; }
            p += bl; ls = p;
        }
#undef BR_INS
        if (n > ls) br_push((u32)(n - ls), 0, 0);
        br_flush(&o, s, mb, n, q);
    }
    zo_put(&o, 3, 2); if (o.k) zo_put(&o, 0, 8 - o.k); return o.n;
}
/* (brotli s quality): the Brotli stream (RFC 7932) of s; quality 0 stores, 1-11 trade speed for size, negative means 5 */
static i64 brotli_prim(i64 s, i64 q) {
    i64 n = *(i64 *)s; if (q < 0) q = 5; if (q > 11) q = 11;
    u64 *c = arena_ctl; i64 r = c[0]; size_t cap = (size_t)n + 5 * ((size_t)n / BR_MB + 2) + 16; if (c[1] - c[0] < 16 + cap) __builtin_trap();
    size_t len = br_compress((u8 *)s + 8, (size_t)n, (int)q, (u8 *)r + 8);
    *(i64 *)r = len; if (len & 7) memset((u8 *)r + 8 + len, 0, 8 - (len & 7)); c[0] += 8 + ((len + 7) & ~7); return r;
}
