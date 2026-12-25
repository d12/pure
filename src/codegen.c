/* ============================================================ code generation */
enum { X64, A64 };
#if defined(__aarch64__)
static const int HOST = A64;
#else
static const int HOST = X64;
#endif
static int ARCH;
#if defined(__APPLE__)
/* macOS reserves the low 4 GB (__PAGEZERO), so the tables live higher; ARM64 only */
#if !defined(__aarch64__)
#error "macOS is supported on arm64 only"
#endif
/* and the address is not fixed: what sits above 4 GB differs between releases (macOS 26 already has
 * something at 0x10_0000_0000), so runtime_init takes the first free 64 GB step and code keys name it */
static u64 tbase = 0x1000000000UL;
#define SLOTS_P (tbase)
#define SLOTS_T (tbase + 0x4000000UL)
#define TRACE   (tbase + 0x8000000UL)
#define ARENA   (tbase + 0xC000000UL)
#else
#define SLOTS_P 0x10000000UL
#define SLOTS_T 0x14000000UL
#define TRACE   0x20000000UL
#define ARENA   0x24000000UL /* [0] bump pointer, [8] limit; the arena itself is mapped anywhere */
#endif
#define MAXLEN  (1LL << 32)  /* longer arrays trap like arena exhaustion: a resource limit, not a value */
static u8 cb[1 << 24]; static int cpos;
static void e8(u8 b) { cb[cpos++] = b; }
static void e32(u32 w) { memcpy(cb + cpos, &w, 4); cpos += 4; }
static void ei(u32 w) { e32(w); } /* one ARM64 instruction */

/* Register allocation.  Every local and temporary is a virtual slot ("vs");
 * temporaries are never reused.  A counting pass emits the body with every vs
 * in memory and logs each read, write, label, jump and call, weighting uses by
 * loop depth.  The log is the control-flow graph: backward liveness over its
 * blocks gives, at every write, the slots live after it (they interfere with
 * the written one) and, at every call, the slots live across it.  Slots then
 * get registers by weight: one live across no call may take a caller-saved
 * register (free in leaves), otherwise a callee-saved one; a slot copied to or
 * from another prefers that one's register, so the copy disappears.  Every
 * emitter reads all its operands before it writes its destination, which is
 * what lets non-interfering slots share a register.  All of this reads only
 * the definition's own body. */
#define MAXVS (1 << 16)
static int vreg[MAXVS], vmem[MAXVS], nread[MAXVS], vinit;
static double weight[MAXVS];
static int nmem, ntmp, counting, loopdepth, traced, cur_sym, leaf, nsaved, saved[16];
static int ncalls, nmoves, mv_a[1 << 14], mv_b[1 << 14];
enum { E_R, E_W, E_LAB, E_JMP, E_JCC, E_CALL };
static u8 *evk; static int *eva, nev, evcap;
static void ev(int k, int a) {
    if (!counting) return;
    if (nev == evcap) { evcap = evcap ? 2 * evcap : 4096; evk = realloc(evk, evcap); eva = realloc(eva, evcap * sizeof(int)); if (!evk || !eva) die("oom"); }
    evk[nev] = k; eva[nev] = a; nev++;
}
static const int X_ARGS[] = { 7, 6, 2, 1, 8, 9 }, X_CALLER[] = { 7, 6, 8, 9, 10, 11 }, X_CALLEE[] = { 3, 12, 13, 14, 15, 5 };
static const int A_CALLER[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 13, 14, 15 }, A_CALLEE[] = { 19, 20, 21, 22, 23, 24, 25, 26, 27, 28 };
#define XA 0
#define XB 1
#define XC 2
#define AA 9
#define AB 10
#define AC 11
static int RA(void) { return ARCH == X64 ? XA : AA; }
static int RB(void) { return ARCH == X64 ? XB : AB; }
static int RC(void) { return ARCH == X64 ? XC : AC; }
#define RET 0 /* rax | x0 */

static int lab_pos[1 << 16], nlab; static struct { int pos, lab, kind, j; } fix[1 << 16]; static int nfix;
/* x86 jumps start short (rel8); one that does not reach is made long and the body re-emitted */
static u8 jlong[1 << 16]; static int njmp, relax;
static int newlab(void) { if (nlab >= 1 << 16) die("too many labels"); lab_pos[nlab] = -1; return nlab++; }
static int lastjmp_end = -1, lastjmp_start, lastjmp_lab;
/* a jump to the very next instruction (an empty else, a coalesced copy) is dropped as the label lands on it */
static void place(int l) {
    if (!counting && cpos == lastjmp_end && lastjmp_lab == l) {
        int old = cpos; cpos = lastjmp_start; nfix--;
        for (int i = 0; i < nlab; i++) if (lab_pos[i] == old) lab_pos[i] = cpos;
        lastjmp_end = -1;
    }
    lab_pos[l] = cpos; ev(E_LAB, l);
}

static void vs_init(int v) { vreg[v] = -1; vmem[v] = v; nread[v] = 0; weight[v] = 0; }
static void use(int vs, int rd) {
    if (!counting) return;
    ev(rd ? E_R : E_W, vs); nread[vs] += rd;
    weight[vs] += loopdepth > 6 ? 1e6 : (double[]){ 1, 8, 64, 512, 4096, 32768, 262144 }[loopdepth];
}
static int alloc_tmp(void) { int r = ntmp++; if (ntmp >= MAXVS) die("definition too large (temporaries)"); if (counting && r >= vinit) { vs_init(r); vinit = r + 1; } return r; }

typedef struct { int k; i64 v; } Op; enum { O_IMM, O_VS, O_R };
#define IMM(x) ((Op){ O_IMM, (x) })
#define VS(x) ((Op){ O_VS, (x) })
#define RG(x) ((Op){ O_R, (x) })
/* destinations: a vs (>= 0), anywhere (a fresh temporary), or a physical register */
#define ANY (-1)
#define REGD(r) (-2 - (r))
static int peek(Op o) { return o.k == O_R ? (int)o.v : o.k == O_VS ? vreg[o.v] : -1; }
static int fits32(i64 v) { return v >= INT32_MIN && v <= INT32_MAX; }

/* ---- x86-64 helpers */
static void x_rex(int reg, int rm) { e8(0x48 | ((reg >> 3) << 2) | (rm >> 3)); }
static void x_rr(const u8 *op, int nop, int reg, int rm) { x_rex(reg, rm); for (int i = 0; i < nop; i++) e8(op[i]); e8(0xC0 | ((reg & 7) << 3) | (rm & 7)); }
/* x86 [base + idx*scale + disp] operand; idx < 0 for none */
static void x_mem(const u8 *op, int nop, int reg, int base, int idx, int sc, int disp) {
    e8(0x48 | ((reg >> 3) << 2) | (idx >= 0 ? (idx >> 3) << 1 : 0) | (base >> 3)); for (int i = 0; i < nop; i++) e8(op[i]);
    int md = disp == 0 && (base & 7) != 5 ? 0 : disp >= -128 && disp < 128 ? 1 : 2;
    if (idx >= 0 || (base & 7) == 4) { e8(md << 6 | (reg & 7) << 3 | 4); e8((idx >= 0 ? sc << 6 | (idx & 7) << 3 : 4 << 3) | (base & 7)); }
    else e8(md << 6 | (reg & 7) << 3 | (base & 7));
    if (md == 1) e8((u8)disp); else if (md == 2) e32(disp);
}
/* op reg, r/m where r/m is a vs (register or [rsp + slot]) or a physical register */
static void x_rm(const u8 *op, int nop, int reg, Op o) {
    int r = peek(o); if (o.k == O_VS) use(o.v, 1);
    if (r >= 0) x_rr(op, nop, reg, r); else x_mem(op, nop, reg, 4, -1, 0, 8 * vmem[o.v]);
}
static void x_alu_i(int ext, int r, i64 v) { /* add/or/and/sub/xor/cmp r, imm */
    x_rex(0, r); if (v >= -128 && v < 128) { e8(0x83); e8(0xC0 | ext << 3 | (r & 7)); e8((u8)v); } else { e8(0x81); e8(0xC0 | ext << 3 | (r & 7)); e32((u32)v); }
}
static void x_movimm(int r, i64 v) {
    if (v == 0) { if (r >= 8) e8(0x45); e8(0x31); e8(0xC0 | (r & 7) << 3 | (r & 7)); } /* xor r32, r32 (flags are dead wherever constants load) */
    else if (v > 0 && v <= 0xffffffffLL) { if (r >= 8) e8(0x41); e8(0xB8 + (r & 7)); e32((u32)v); }
    else if (fits32(v)) { x_rex(0, r); e8(0xC7); e8(0xC0 | (r & 7)); e32((u32)v); }
    else { x_rex(0, r); e8(0xB8 + (r & 7)); memcpy(cb + cpos, &v, 8); cpos += 8; }
}
/* ---- ARM64 helpers */
static void a_movimm(int d, i64 v) {
    u64 u = (u64)v;
    if (u < 0x10000) { ei(0xD2800000 | (u32)u << 5 | d); return; }
    if (~u < 0x10000) { ei(0x92800000 | (u32)(~u) << 5 | d); return; }
    int first = 1;
    for (int hw = 0; hw < 4; hw++) { u32 c = (u >> (16 * hw)) & 0xffff; if (!c) continue;
        ei((first ? 0xD2800000 : 0xF2800000) | hw << 21 | c << 5 | d); first = 0; }
}
static void a_mov(int d, int m) { if (d != m) ei(0xAA0003E0 | m << 16 | d); }
/* N:immr:imms of a logical (bitmask) immediate, or -1 if v has none */
static int a_logimm(u64 v) {
    if (v == 0 || v == ~0ULL) return -1;
    int size = 64;
    while (size > 2) { int h = size / 2; u64 m = (1ULL << h) - 1; if ((v & m) != ((v >> h) & m)) break; size = h; }
    u64 mask = size == 64 ? ~0ULL : (1ULL << size) - 1, e = v & mask; int ones = __builtin_popcountll(e);
    u64 run = ones == 64 ? ~0ULL : (1ULL << ones) - 1;
    for (int r = 0; r < size; r++) {
        u64 rot = r ? ((e >> r) | (e << (size - r))) & mask : e;
        if (rot == run) { int immr = (size - r) % size, imms = ((~(size - 1) << 1) & 0x3f) | (ones - 1); return (size == 64) << 12 | immr << 6 | imms; }
    }
    return -1;
}
static void a_ldst(int ld, int r, int vs) { ei((ld ? 0xF9400000 : 0xF9000000) | (u32)vmem[vs] << 10 | 31 << 5 | r); }

/* ---- moves */
static void mov_rr(int d, int s) { if (d == s) return; if (ARCH == X64) x_rr((u8[]){ 0x89 }, 1, s, d); else a_mov(d, s); }
static void mov_ri(int d, i64 v) { if (ARCH == X64) x_movimm(d, v); else a_movimm(d, v); }
static void load(int r, Op o) {
    if (o.k == O_IMM) { mov_ri(r, o.v); return; }
    if (o.k == O_R) { mov_rr(r, o.v); return; }
    int vs = o.v; use(vs, 1);
    if (vreg[vs] >= 0) { mov_rr(r, vreg[vs]); return; }
    if (ARCH == X64) x_mem((u8[]){ 0x8B }, 1, r, 4, -1, 0, 8 * vmem[vs]); else a_ldst(1, r, vs);
}
static void store_r(int vs, int r) {
    use(vs, 0);
    if (vreg[vs] >= 0) mov_rr(vreg[vs], r);
    else if (vmem[vs] >= 0) { if (ARCH == X64) x_mem((u8[]){ 0x89 }, 1, r, 4, -1, 0, 8 * vmem[vs]); else a_ldst(0, r, vs); }
}
/* register holding o: its home, or scratch after a load */
static int opreg(Op o, int scratch) { int r = peek(o); if (r >= 0) { if (o.k == O_VS) use(o.v, 1); return r; } load(scratch, o); return scratch; }
static int dst_reg(int D) { return D <= -2 ? -2 - D : vreg[D] >= 0 ? vreg[D] : RA(); }
static Op done(int D, int d) { if (D <= -2) { mov_rr(-2 - D, d); return RG(-2 - D); } store_r(D, d); return VS(D); }
/* D = o */
static void put(int D, Op o) {
    if (D <= -2) { load(-2 - D, o); return; }
    if (o.k == O_VS && o.v == D) return;
    if (counting && o.k == O_VS && nmoves < 1 << 14) { mv_a[nmoves] = D; mv_b[nmoves] = o.v; nmoves++; }
    if (vreg[D] >= 0) { load(vreg[D], o); use(D, 0); return; }
    if (!counting && vmem[D] < 0) return; /* never read */
    store_r(D, opreg(o, RA()));
}

enum { C_EQ, C_NE, C_LT, C_LE, C_GT, C_GE, C_B, C_AE, C_A, C_BE };
static const u8 X_CC[] = { 4, 5, 0xC, 0xE, 0xF, 0xD, 2, 3, 7, 6 }, A_CC[] = { 0, 1, 11, 13, 12, 10, 3, 2, 8, 9 };
static int inv(int c) { static const int I[] = { C_NE, C_EQ, C_GE, C_GT, C_LE, C_LT, C_AE, C_B, C_BE, C_A }; return I[c]; }
static int swapc(int c) { static const int S[] = { C_EQ, C_NE, C_GT, C_GE, C_LT, C_LE, C_A, C_BE, C_B, C_AE }; return S[c]; }

/* the semantics of every primitive on constants: identical to the emitted code (ARM64's) */
static i64 fold(int p, i64 a, i64 b) {
    u64 x = a, y = b;
    switch (p) {
    case P_ADD: return (i64)(x + y); case P_SUB: return (i64)(x - y); case P_MUL: return (i64)(x * y);
    case P_DIV: return b == 0 ? 0 : (a == INT64_MIN && b == -1) ? a : a / b;
    case P_MOD: return b == 0 ? a : b == -1 ? 0 : a % b;
    case P_BAND: return a & b; case P_BOR: return a | b; case P_BXOR: return a ^ b;
    case P_SHL: return (i64)(x << (b & 63)); case P_SHR: return a >> (b & 63);
    case P_MIN: return a < b ? a : b; case P_MAX: return a > b ? a : b;
    case P_EQ: return a == b; case P_NE: return a != b; case P_LT: return a < b; case P_LE: return a <= b; case P_GT: return a > b; case P_GE: return a >= b;
    case P_NEG: return (i64)(0 - x); case P_NOT: return a == 0;
    case P_CLZ: return x ? __builtin_clzll(x) : 64; case P_CTZ: return x ? __builtin_ctzll(x) : 64; case P_POPC: return __builtin_popcountll(x);
    }
    die("fold"); return 0;
}

static void shift(int p, int d, Op a, Op b);
/* d = a op b for + - * band bor bxor; d may share a register with a or b */
static void arith(int p, int d, Op a, Op b) {
    if (a.k == O_IMM && b.k == O_IMM) { mov_ri(d, fold(p, a.v, b.v)); return; }
    if (a.k == O_IMM && p != P_SUB) { Op t = a; a = b; b = t; }
    if (p == P_MUL && b.k == O_IMM && b.v > 0) { /* x*2^k is a shift; x*3, x*5, x*9 one lea or add-shifted (all wrap identically) */
        i64 v = b.v; int k = __builtin_ctzll(v);
        if (v == 1LL << k) { shift(P_SHL, d, a, IMM(k)); return; }
        if (v == 3 || v == 5 || v == 9) {
            int sh = v == 3 ? 1 : v == 5 ? 2 : 3;
            if (ARCH == X64) { int ra = peek(a); if (ra < 0) { load(d, a); ra = d; } else if (a.k == O_VS) use(a.v, 1); x_mem((u8[]){ 0x8D }, 1, d, ra, ra, sh, 0); }
            else { int ra = opreg(a, AA); ei(0x8B000000 | ra << 16 | (u32)sh << 10 | ra << 5 | d); }
            return;
        }
    }
    if (ARCH == X64) {
        static const u8 opc[] = { [P_ADD] = 0x03, [P_SUB] = 0x2B, [P_BAND] = 0x23, [P_BOR] = 0x0B, [P_BXOR] = 0x33 };
        static const u8 ext[] = { [P_ADD] = 0, [P_SUB] = 5, [P_BAND] = 4, [P_BOR] = 1, [P_BXOR] = 6 };
        const u8 *op = p == P_MUL ? (const u8[]){ 0x0F, 0xAF } : &opc[p]; int nop = p == P_MUL ? 2 : 1;
        if (b.k == O_IMM && !fits32(b.v)) { mov_ri(XB, b.v); b = RG(XB); }
        if (a.k == O_IMM) { /* imm - b */
            if (peek(b) == d) { if (b.k == O_VS) use(b.v, 1); x_rex(0, d); e8(0xF7); e8(0xD8 | (d & 7)); if (!fits32(a.v)) { mov_ri(XB, a.v); x_rr(&opc[P_ADD], 1, d, XB); } else if (a.v) x_alu_i(0, d, a.v); }
            else { mov_ri(d, a.v); x_rm(op, nop, d, b); }
            return;
        }
        if (b.k == O_IMM) {
            int ra = peek(a); i64 v = b.v;
            if (p == P_MUL) { int small = v >= -128 && v < 128; if (a.k == O_R) x_rr((u8[]){ small ? 0x6B : 0x69 }, 1, d, ra); else x_rm((u8[]){ small ? 0x6B : 0x69 }, 1, d, a); if (small) e8((u8)v); else e32((u32)v); return; }
            if (p == P_SUB && v != INT32_MIN) { p = P_ADD; v = -v; }
            if (p == P_ADD && ra >= 0 && ra != d) { if (a.k == O_VS) use(a.v, 1); if (v) x_mem((u8[]){ 0x8D }, 1, d, ra, -1, 0, (int)v); else mov_rr(d, ra); return; }
            load(d, a);
            if (v || p == P_BAND) x_alu_i(ext[p], d, v);
            return;
        }
        int ra = peek(a), rb = peek(b);
        if (rb == d && ra != d) {
            if (b.k == O_VS) use(b.v, 1);
            if (p == P_SUB) { x_rex(0, d); e8(0xF7); e8(0xD8 | (d & 7)); x_rm(&opc[P_ADD], 1, d, a); } /* -b + a */
            else x_rm(op, nop, d, a);
            return;
        }
        if (p == P_ADD && ra >= 0 && rb >= 0 && ra != d) { if (a.k == O_VS) use(a.v, 1); if (b.k == O_VS) use(b.v, 1); x_mem((u8[]){ 0x8D }, 1, d, ra, rb, 0, 0); return; }
        load(d, a); x_rm(op, nop, d, b);
        return;
    }
    if (b.k == O_IMM) {
        i64 v = b.v;
        if ((p == P_ADD || p == P_SUB) && v > -4096 && v < 4096) {
            int ra = opreg(a, AA), sub = (p == P_SUB) ^ (v < 0); u64 im = v < 0 ? -v : v;
            if (!im) a_mov(d, ra); else ei((sub ? 0xD1000000 : 0x91000000) | (u32)im << 10 | ra << 5 | d);
            return;
        }
        int li = (p == P_BAND || p == P_BOR || p == P_BXOR) ? a_logimm(v) : -1;
        if (li >= 0) { int ra = opreg(a, AA); static const u32 lb[] = { [P_BAND] = 0x92000000, [P_BOR] = 0xB2000000, [P_BXOR] = 0xD2000000 }; ei(lb[p] | (u32)li << 10 | ra << 5 | d); return; }
    }
    int ra = opreg(a, AA), rb = opreg(b, AB);
    static const u32 base[] = { [P_ADD] = 0x8B000000, [P_SUB] = 0xCB000000, [P_BAND] = 0x8A000000, [P_BOR] = 0xAA000000, [P_BXOR] = 0xCA000000 };
    if (p == P_MUL) ei(0x9B007C00 | rb << 16 | ra << 5 | d); else ei(base[p] | rb << 16 | ra << 5 | d);
}
static void jcc(int c, int lab); static void jmp(int lab);
static void x_neg(int d) { x_rex(0, d); e8(0xF7); e8(0xD8 | (d & 7)); }
/* d = a shl/shr b: shift amounts mod 64, shr arithmetic */
static void shift(int p, int d, Op a, Op b) {
    if (a.k == O_IMM && b.k == O_IMM) { mov_ri(d, fold(p, a.v, b.v)); return; }
    int ext = p == P_SHL ? 4 : 7;
    if (b.k == O_IMM) {
        int s = b.v & 63;
        if (ARCH == X64) { load(d, a); if (s) { x_rex(0, d); e8(0xC1); e8(0xC0 | ext << 3 | (d & 7)); e8(s); } return; }
        int ra = opreg(a, AA);
        if (!s) a_mov(d, ra);
        else if (p == P_SHL) ei(0xD3400000 | (u32)((64 - s) & 63) << 16 | (u32)(63 - s) << 10 | ra << 5 | d); /* lsl = ubfm */
        else ei(0x93400000 | (u32)s << 16 | 63 << 10 | ra << 5 | d);                                        /* asr = sbfm */
        return;
    }
    if (ARCH == X64) { load(XB, b); load(d, a); x_rex(0, d); e8(0xD3); e8(0xC0 | ext << 3 | (d & 7)); return; }
    int ra = opreg(a, AA), rb = opreg(b, AB);
    ei((p == P_SHL ? 0x9AC02000 : 0x9AC02800) | rb << 16 | ra << 5 | d);
}
/* signed division by a constant 2 <= |d| <= 2^62 as a high multiply (Hacker's Delight 10-1): q =
 * hi(M n) (+/- n), arithmetic shift by s, plus 1 if negative.  Truncates exactly like sdiv/idiv for
 * every 64-bit n; checked against C's / on 6M (n, d) pairs including INT64_MIN. */
static void magic(i64 d, i64 *M, int *s) {
    const u64 two63 = 1ULL << 63; u64 ad = d < 0 ? -(u64)d : (u64)d, t = two63 + ((u64)d >> 63), anc = t - 1 - t % ad;
    int p = 63; u64 q1 = two63 / anc, r1 = two63 - q1 * anc, q2 = two63 / ad, r2 = two63 - q2 * ad, delta;
    do { p++; q1 *= 2; r1 *= 2; if (r1 >= anc) { q1++; r1 -= anc; } q2 *= 2; r2 *= 2; if (r2 >= ad) { q2++; r2 -= ad; } delta = ad - r2; } while (q1 < delta || (q1 == delta && r1 == 0));
    *M = (i64)(q2 + 1); if (d < 0) *M = -*M; *s = p - 64;
}
static void divmod_const(int ismod, int d, Op a, i64 dv) {
    i64 M; int s; magic(dv, &M, &s); int adj = dv > 0 && M < 0 ? 1 : dv < 0 && M > 0 ? -1 : 0;
    if (ARCH == X64) { /* n in rcx; rdx:rax = M * n; q in rdx */
        load(XB, a); mov_ri(XA, M); x_rex(0, XB); e8(0xF7); e8(0xE8 | XB);
        if (adj) x_rr((u8[]){ adj > 0 ? 0x01 : 0x29 }, 1, XB, XC);
        if (s) { x_rex(0, XC); e8(0xC1); e8(0xF8 | XC); e8(s); }
        mov_rr(XA, XC); x_rex(0, XA); e8(0xC1); e8(0xE8 | XA); e8(63); x_rr((u8[]){ 0x01 }, 1, XA, XC);
        if (!ismod) { mov_rr(d, XC); return; }
        if (fits32(dv)) { x_rr((u8[]){ 0x69 }, 1, XC, XC); e32((u32)dv); } else { mov_ri(XA, dv); x_rr((u8[]){ 0x0F, 0xAF }, 2, XC, XA); }
        x_rr((u8[]){ 0x29 }, 1, XC, XB); mov_rr(d, XB); return;
    }
    int ra = opreg(a, AA); a_movimm(16, M);
    ei(0x9B407C00 | 16 << 16 | ra << 5 | AC);                                    /* smulh x11, n, M */
    if (adj) ei((adj > 0 ? 0x8B000000 : 0xCB000000) | ra << 16 | AC << 5 | AC);
    if (s) ei(0x93400000 | (u32)s << 16 | 63 << 10 | AC << 5 | AC);              /* asr */
    ei(0x8B400000 | AC << 16 | 63 << 10 | AC << 5 | AC);                          /* add x11, x11, x11 lsr 63 */
    if (!ismod) { a_mov(d, AC); return; }
    a_movimm(16, dv); ei(0x9B008000 | 16 << 16 | ra << 10 | AC << 5 | d);        /* msub d, q, dv, n */
}
static void divmod(int ismod, int d, Op a, Op b) { /* ARM64 semantics: x/0 = 0, x%0 = x, MIN/-1 = MIN */
    if (a.k == O_IMM && b.k == O_IMM) { mov_ri(d, fold(ismod ? P_MOD : P_DIV, a.v, b.v)); return; }
    if (b.k == O_IMM && b.v != INT64_MIN && (b.v < 0 ? -b.v : b.v) >= 2 && (b.v < 0 ? -b.v : b.v) <= 1LL << 62) { divmod_const(ismod, d, a, b.v); return; }
    if (ARCH == A64) {
        int ra = opreg(a, AA), rb = opreg(b, AB);
        if (!ismod) ei(0x9AC00C00 | rb << 16 | ra << 5 | d);
        else { ei(0x9AC00C00 | rb << 16 | ra << 5 | AC); ei(0x9B008000 | rb << 16 | ra << 10 | AC << 5 | d); }
        return;
    }
    if (b.k == O_IMM && (b.v == 0 || b.v == -1)) { /* the two divisors idiv cannot take */
        if (b.v == 0) { if (ismod) load(d, a); else mov_ri(d, 0); }
        else if (ismod) mov_ri(d, 0); else { load(d, a); x_neg(d); }
        return;
    }
    load(XA, a); load(XB, b);
    if (b.k == O_IMM) { e8(0x48); e8(0x99); x_rex(0, XB); e8(0xF7); e8(0xF8 | XB); mov_rr(d, ismod ? XC : XA); return; }
    int lz = newlab(), lm1 = newlab(), ld = newlab();
    x_rr((u8[]){ 0x85 }, 1, XB, XB); jcc(C_EQ, lz);
    x_rex(0, XB); e8(0x83); e8(0xF8 | XB); e8(0xFF); jcc(C_EQ, lm1);  /* cmp rcx, -1 */
    e8(0x48); e8(0x99); x_rex(0, XB); e8(0xF7); e8(0xF8 | XB);          /* cqo; idiv rcx */
    if (ismod) mov_rr(XA, XC);
    jmp(ld); place(lm1);
    if (ismod) mov_ri(XA, 0); else x_neg(XA);
    jmp(ld); place(lz); if (!ismod) mov_ri(XA, 0); place(ld);
    mov_rr(d, XA);
}
/* flags for a <c> b; returns the condition to test (swapped if the operands were) */
static int emit_cmp(int c, Op a, Op b) {
    if (a.k == O_IMM && b.k != O_IMM) { Op t = a; a = b; b = t; c = swapc(c); }
    if (ARCH == X64) {
        int ra = opreg(a, XA);
        if (b.k == O_IMM) {
            if (b.v == 0) x_rr((u8[]){ 0x85 }, 1, ra, ra);
            else if (fits32(b.v)) x_alu_i(7, ra, b.v);
            else { mov_ri(XB, b.v); x_rr((u8[]){ 0x3B }, 1, ra, XB); }
        } else x_rm((u8[]){ 0x3B }, 1, ra, b);
        return c;
    }
    int ra = opreg(a, AA);
    if (b.k == O_IMM && b.v >= 0 && b.v < 4096) ei(0xF100001F | (u32)b.v << 10 | ra << 5);
    else if (b.k == O_IMM && b.v < 0 && b.v > -4096) ei(0xB100001F | (u32)(-b.v) << 10 | ra << 5); /* cmn */
    else { int rb = opreg(b, AB); ei(0xEB00001F | rb << 16 | ra << 5); }
    return c;
}
static void emit_test(Op x, Op y) { /* flags of x & y */
    if (x.k == O_IMM) { Op t = x; x = y; y = t; }
    if (ARCH == X64) {
        int rx = opreg(x, XA);
        if (y.k == O_IMM && fits32(y.v)) { x_rex(0, rx); e8(0xF7); e8(0xC0 | (rx & 7)); e32((u32)y.v); }
        else { int ry = opreg(y, XB); x_rr((u8[]){ 0x85 }, 1, ry, rx); }
        return;
    }
    int rx = opreg(x, AA), li = y.k == O_IMM ? a_logimm(y.v) : -1;
    if (li >= 0) ei(0xF200001F | (u32)li << 10 | rx << 5);
    else { int ry = opreg(y, AB); ei(0xEA00001F | ry << 16 | rx << 5); }
}
static void setcc_to(int c, int d) {
    if (ARCH == X64) { e8(0x0F); e8(0x90 + X_CC[c]); e8(0xC0); x_rr((u8[]){ 0x0F, 0xB6 }, 2, d, XA); }
    else ei(0x9A9F07E0 | (u32)(A_CC[c] ^ 1) << 12 | d);
}
static void jmp_fix(int lab, int kind) { if (nfix >= 1 << 16) die("too many jumps"); fix[nfix].pos = cpos; fix[nfix].lab = lab; fix[nfix].kind = kind; fix[nfix].j = njmp - 1; nfix++; }
static int x_short(void) { if (njmp >= 1 << 16) die("too many jumps"); int j = njmp++; return !counting && !jlong[j]; }
static void jcc(int c, int lab) {
    ev(E_JCC, lab);
    if (ARCH == X64) { if (x_short()) { e8(0x70 + X_CC[c]); jmp_fix(lab, 4); e8(0); } else { e8(0x0F); e8(0x80 + X_CC[c]); jmp_fix(lab, 0); e32(0); } }
    else if (x_short()) { jmp_fix(lab, 1); ei(0x54000000 | A_CC[c]); } else { ei(0x54000040 | A_CC[inv(c)]); jmp_fix(lab, 2); ei(0x14000000); } /* past 1 MB (a large literal between): the opposite branch over a b */
}
static void jmp(int lab) {
    ev(E_JMP, lab); lastjmp_start = cpos;
    if (ARCH == X64) { if (x_short()) { e8(0xEB); jmp_fix(lab, 4); e8(0); } else { e8(0xE9); jmp_fix(lab, 0); e32(0); } }
    else { jmp_fix(lab, 2); ei(0x14000000); }
    lastjmp_end = cpos; lastjmp_lab = lab;
}
static void resolve_fixups(void) {
    for (int i = 0; i < nfix; i++) {
        int t = lab_pos[fix[i].lab], p = fix[i].pos; if (t < 0) die("unplaced label");
        if (fix[i].kind == 0) { int32_t rel = t - (p + 4); memcpy(cb + p, &rel, 4); }
        else if (fix[i].kind == 4) { int rel = t - (p + 1); if (rel < -128 || rel > 127) { jlong[fix[i].j] = 1; relax = 1; } cb[p] = (u8)rel; }
        else { u32 w; memcpy(&w, cb + p, 4); int32_t off = (t - p) / 4;
            if (fix[i].kind == 1) { if (off < -(1 << 18) || off >= 1 << 18) { jlong[fix[i].j] = 1; relax = 1; } w |= ((u32)off & 0x7ffff) << 5; }
            else if (fix[i].kind == 3) { int32_t b = t - p; w |= ((u32)b & 3) << 29 | ((u32)(b >> 2) & 0x7ffff) << 5; } /* adr */
            else w |= (u32)off & 0x3ffffff; memcpy(cb + p, &w, 4); }
    }
}

/* ---- memory: values are immutable blocks [len][elements]; A, B, C are scratch (rax rcx rdx | x9 x10 x11) */
static void x_abs(u8 op, int reg, u32 addr) { x_rex(reg, 0); e8(op); e8(0x04 | (reg & 7) << 3); e8(0x25); e32(addr); }
static void ld_abs(int r, u64 addr) { if (ARCH == X64) x_abs(0x8B, r, addr); else { a_movimm(16, addr); ei(0xF9400000 | 16 << 5 | r); } }
static void st_abs(u64 addr, int r) { if (ARCH == X64) x_abs(0x89, r, addr); else { a_movimm(16, addr); ei(0xF9000000 | 16 << 5 | r); } }
static void ld_word(int d, int base, int off) { if (ARCH == X64) x_mem((u8[]){ 0x8B }, 1, d, base, -1, 0, off); else ei(0xF9400000 | (u32)(off / 8) << 10 | base << 5 | d); }
static void st_word(int base, int off, int r) { if (ARCH == X64) x_mem((u8[]){ 0x89 }, 1, r, base, -1, 0, off); else ei(0xF9000000 | (u32)(off / 8) << 10 | base << 5 | r); }
/* d = element idx of block base (words or bytes, zero-extended) */
static void ld_elem(int d, int base, int idx, int byte) {
    if (ARCH == X64) { if (byte) x_mem((u8[]){ 0x0F, 0xB6 }, 2, d, base, idx, 0, 8); else x_mem((u8[]){ 0x8B }, 1, d, base, idx, 3, 8); return; }
    ei(0x8B000000 | idx << 16 | (byte ? 0 : 3) << 10 | base << 5 | 16);
    ei((byte ? 0x39400000 : 0xF9400000) | (byte ? 8 : 1) << 10 | 16 << 5 | d);
}
static void st_elem(int base, int idx, int r, int byte) {
    if (ARCH == X64) { if (byte) x_mem((u8[]){ 0x88 }, 1, r, base, idx, 0, 8); else x_mem((u8[]){ 0x89 }, 1, r, base, idx, 3, 8); return; }
    ei(0x8B000000 | idx << 16 | (byte ? 0 : 3) << 10 | base << 5 | 16);
    ei((byte ? 0x39000000 : 0xF9000000) | (byte ? 8 : 1) << 10 | 16 << 5 | r);
}
static void r_cmp(int a, int b) { if (ARCH == X64) x_rr((u8[]){ 0x3B }, 1, a, b); else ei(0xEB00001F | b << 16 | a << 5); }
static void r_add(int d, int s) { if (ARCH == X64) x_rr((u8[]){ 0x03 }, 1, d, s); else ei(0x8B000000 | s << 16 | d << 5 | d); }
static void trap(void) { if (ARCH == X64) { e8(0x0F); e8(0x0B); } else ei(0xD4200000); } /* ud2 | brk #0 */

/* Argument and parameter moves: every destination register receives its
 * source's value as it was before any of the moves (cycles broken with xchg
 * or x17).  Register sources first, then constants and memory, which read no
 * register that a move writes. */
static void par_move(int n, const int *dst, Op *src) {
    int pd[8], ps[8], np = 0;
    for (int i = 0; i < n; i++) { if (src[i].k == O_VS) use(src[i].v, 1); int s = peek(src[i]); if (s >= 0 && s != dst[i]) { pd[np] = dst[i]; ps[np] = s; np++; } }
    while (np) {
        int i, k;
        for (i = 0; i < np; i++) { for (k = 0; k < np; k++) if (k != i && ps[k] == pd[i]) break; if (k == np) break; }
        if (i < np) { mov_rr(pd[i], ps[i]); pd[i] = pd[np - 1]; ps[i] = ps[np - 1]; np--; continue; }
        int d = pd[0], s = ps[0]; /* every destination is still a source: a cycle */
        if (ARCH == X64) { x_rr((u8[]){ 0x87 }, 1, d, s); for (k = 1; k < np; k++) ps[k] = ps[k] == d ? s : ps[k] == s ? d : ps[k]; }
        else { a_mov(17, d); for (k = 1; k < np; k++) if (ps[k] == d) ps[k] = 17; a_mov(d, s); }
        pd[0] = pd[np - 1]; ps[0] = ps[np - 1]; np--;
        for (k = 0; k < np; k++) if (pd[k] == ps[k]) { pd[k] = pd[np - 1]; ps[k] = ps[np - 1]; np--; k--; }
    }
    for (int i = 0; i < n; i++) if (peek(src[i]) < 0) { if (src[i].k == O_VS) { if (ARCH == X64) x_mem((u8[]){ 0x8B }, 1, dst[i], 4, -1, 0, 8 * vmem[src[i].v]); else a_ldst(1, dst[i], src[i].v); } else mov_ri(dst[i], src[i].v); }
}

/* ---- expressions */
static Op gen(Node *e, int dst);
static void fill(Node *whole, Node *body, int byte, int iv, int p, Op lo, Op hi);
static Node *cg_body; static int cg_nloc; /* the body being compiled, after inlining, and its local count */
/* Facts in force while a loop body is generated.  sr: (* i k) with i the loop's counter and k
 * invariant in the loop is a running product t (t = lo*k on entry, t += k per step; equal at every
 * iteration under wrapping arithmetic).  safe: index i of block s is in [0, len s), because i counts
 * up from a constant >= 0 to (len s) and s, a local, is never reassigned. */
static struct { Node *mul; int t; } sr[64]; static int nsr;
static struct { int s, i; } safe[64]; static int nsafe;
static int safe_bound(Node *lo, Node *hi) { return lo->k == K_INT && lo->v >= 0 && hi->k == K_LEN && hi->kid[0]->k == K_LOC; }
static int bnd[4096], nbnd, bnd_iv, bnd_acc; /* locals bound inside the loop being scanned */
static void bound_in(Node *e) {
    if (e->k == K_LET || e->k == K_FOR || e->k == K_ARR || e->k == K_BYTES) { if (nbnd < 4096) bnd[nbnd++] = e->a; else nbnd = 4097; }
    if (e->k == K_FOR) { if (nbnd < 4096) bnd[nbnd++] = (int)e->v; else nbnd = 4097; }
    for (int i = 0; i < e->n; i++) if (e->kid[i]) bound_in(e->kid[i]);
}
static int invariant(int x) { if (x == bnd_iv || x == bnd_acc || nbnd > 4096) return 0; for (int i = 0; i < nbnd; i++) if (bnd[i] == x) return 0; return 1; }
static Node *sr_other(Node *m) { return m->kid[0]->k == K_LOC && m->kid[0]->a == bnd_iv ? m->kid[1] : m->kid[0]; }
static void find_muls(Node *e) {
    if (e->k == K_PRIM && e->op == P_MUL && nsr < 64 && ((e->kid[0]->k == K_LOC && e->kid[0]->a == bnd_iv) || (e->kid[1]->k == K_LOC && e->kid[1]->a == bnd_iv))) {
        Node *o = sr_other(e); i64 v = o->v;
        if (o->k == K_LOC ? invariant(o->a) : o->k == K_INT && !(v >= -1 && v <= 1) && (v & (v - 1)) && v != 3 && v != 5 && v != 9) { sr[nsr].mul = e; sr[nsr].t = -1; nsr++; }
    }
    for (int i = 0; i < e->n; i++) if (e->kid[i]) find_muls(e->kid[i]);
}

/* Loop versioning.  A checked read (get a x d) in a loop, with a an invariant local and x = i + c (i the
 * loop's counter, c a constant or invariant local), reads only indices in a run of consecutive integers: i
 * stays in [lo, hi) (narrowed by any guards (cmp i X) on the path to the read), so x stays in [Lo + c, Hi + c]
 * with Hi = hi - 1.  Before the loop, one check per read decides whether every such x is in [0, len a):
 * with wrapping arithmetic that is Lo+c <=u Hi+c (the run does not wrap) and Hi+c <u len a.  If all pass the
 * loop runs a copy whose reads are unchecked; otherwise the original.  Both copies compute the same values,
 * so the semantics (and the SMT encoding) are untouched. */
static int is_cmp(Node *e); static void gen_to(Node *e, int D);
/* x is invariant in the loop being planned and total, so it may be evaluated once before the loop */
static int inv_expr(Node *x) {
    if (x->k == K_INT) return 1;
    if (x->k == K_LOC) return invariant(x->a);
    if (x->k == K_LEN || (x->k == K_FIELD && x->op == 0)) return inv_expr(x->kid[0]);
    if (x->k == K_PRIM) { for (int i = 0; i < x->n; i++) if (!inv_expr(x->kid[i])) return 0; return 1; }
    return 0;
}
static Op mat(Node *x) { if (x->k == K_INT) return IMM(x->v); if (x->k == K_LOC) return VS(x->a); int t = alloc_tmp(); gen_to(x, t); return VS(t); }
typedef struct { int n, c[6]; Node *x[6]; } Gd;
typedef struct { Node *g, *off; int arr, neg; Gd gd; Op o, gx[6]; } Acc;
static Acc accs[64]; static int nacc;
static Node *unchk[256]; static int nunchk;
static int is_iv(Node *x) { return x->k == K_LOC && x->a == bnd_iv; }
static Gd gd_add(Gd g, Node *c, int truth) {
    if (c->k == K_PRIM && c->op == P_NOT) return gd_add(g, c->kid[0], !truth);
    if ((c->k == K_AND && truth) || (c->k == K_OR && !truth)) return gd_add(gd_add(g, c->kid[0], truth), c->kid[1], truth);
    if (!is_cmp(c) || c->op == P_NE) return g;
    int cc = c->op - P_EQ; Node *x, *l = c->kid[0], *r = c->kid[1];
    if (is_iv(l) && inv_expr(r)) x = r; else if (is_iv(r) && inv_expr(l)) { x = l; cc = swapc(cc); } else return g;
    if (!truth) { if (cc == C_EQ) return g; cc = inv(cc); }
    if (cc == C_EQ) { if (g.n + 2 > 6) return g; g.c[g.n] = C_LE; g.x[g.n++] = x; g.c[g.n] = C_GE; g.x[g.n++] = x; return g; }
    if (cc == C_NE || g.n == 6) return g;
    g.c[g.n] = cc; g.x[g.n++] = x; return g;
}
/* x = i + off (neg: i - off) */
static int affine(Node *x, Node **off, int *neg) {
    static Node zero = { K_INT }; *neg = 0;
    if (is_iv(x)) { *off = &zero; return 1; }
    if (x->k != K_PRIM || (x->op != P_ADD && x->op != P_SUB)) return 0;
    Node *l = x->kid[0], *r = x->kid[1];
    if (is_iv(l) && inv_expr(r)) { *off = r; *neg = x->op == P_SUB; return 1; }
    if (x->op == P_ADD && is_iv(r) && inv_expr(l)) { *off = l; return 1; }
    return 0;
}
static int nsize(Node *e, int lim) { int s = 1; for (int i = 0; i < e->n && s <= lim; i++) if (e->kid[i]) s += nsize(e->kid[i], lim - s); return s; }
static int acc_of(Node *e, Acc *a) {
    if ((e->k != K_GET && e->k != K_BGET) || e->kid[0]->k != K_LOC || !invariant(e->kid[0]->a) || !affine(e->kid[1], &a->off, &a->neg)) return 0;
    a->g = e; a->arr = e->kid[0]->a; return 1;
}
/* the checked reads of the loop body e (not of nested loops' bodies, which version themselves) */
static void scan_acc(Node *e, Gd g) {
    switch (e->k) {
    case K_FOR: for (int i = 0; i < 3; i++) scan_acc(e->kid[i], g); return;
    case K_ARR: case K_BYTES: scan_acc(e->kid[0], g); return;
    case K_IF: scan_acc(e->kid[0], g); scan_acc(e->kid[1], gd_add(g, e->kid[0], 1)); scan_acc(e->kid[2], gd_add(g, e->kid[0], 0)); return;
    case K_AND: case K_OR: scan_acc(e->kid[0], g); scan_acc(e->kid[1], gd_add(g, e->kid[0], e->k == K_AND)); return;
    case K_GET: case K_BGET: {
        Acc a; a.gd = g;
        if (nacc < 64 && acc_of(e, &a)) {
            int s = 0; for (int k = 0; k < nsafe; k++) s |= safe[k].s == a.arr && safe[k].i == bnd_iv && is_iv(e->kid[1]);
            if (!s) accs[nacc++] = a; }
        break; }
    }
    for (int i = 0; i < e->n; i++) if (e->kid[i]) scan_acc(e->kid[i], g);
}
static void vscope(int iv, int acc, Node *body, Node *cond) { nbnd = 0; bound_in(body); if (cond) bound_in(cond); bnd_iv = iv; bnd_acc = acc; }
/* plan versioning for a loop with counter iv over body (and condition) nodes; returns the number of reads.  A
 * search (while) nested in another loop usually stops after a step or two, so it is not versioned: the check
 * would cost more than the bounds checks it removes (bytes.find). */
static int ver_off = -1;
static int ver_on(void) { if (ver_off < 0) { const char *v = getenv("PURE_VERSION"); ver_off = v && *v == '0'; } return !ver_off; } /* PURE_VERSION=0: no versioning, splitting or block copies (A/B, bisecting) */
static int vplan(int iv, int acc, Node *body, Node *cond) {
    nacc = 0; if (!ver_on() || nunchk > 256 - 64 || nsize(body, 600) + (cond ? nsize(cond, 600) : 0) > 600) return 0;
    vscope(iv, acc, body, cond);
    Gd g = { 0 }; scan_acc(body, g); if (cond) scan_acc(cond, g);
    return nacc;
}
static void r_sub(int d, int s) { if (ARCH == X64) x_rr((u8[]){ 0x2B }, 1, d, s); else ei(0xCB000000 | s << 16 | d << 5 | d); }
static void r_cmov(int c, int d, int s) { if (ARCH == X64) x_rr((u8[]){ 0x0F, (u8)(0x40 + X_CC[c]) }, 2, d, s); else ei(0x9A800000 | d << 16 | (u32)A_CC[c] << 12 | s << 5 | d); }
static void r_addi(int d, int v) { if (ARCH == X64) x_alu_i(0, d, v); else ei((v < 0 ? 0xD1000000 : 0x91000000) | (u32)(v < 0 ? -v : v) << 10 | d << 5 | d); }
/* jump to slow unless every planned read is in range for counter values in [lo, hop).  The operands are
 * evaluated first: that may use the scratch registers the checks then hold their bounds in. */
static void vcheck(Op lo, Op hop, int slow) {
    int A = RA(), B = RB(), C = RC(), lfast = newlab();
    for (int k = 0; k < nacc; k++) { Acc *a = &accs[k]; a->o = mat(a->off); for (int j = 0; j < a->gd.n; j++) a->gx[j] = mat(a->gd.x[j]); }
    load(A, lo); load(B, hop); r_cmp(A, B); jcc(C_GE, lfast); /* an empty loop reads nothing */
    for (int k = 0; k < nacc; k++) { Acc *a = &accs[k]; int skip = newlab();
        i64 c = a->o.k == O_IMM ? (a->neg ? -a->o.v : a->o.v) : 0;
        if (!a->gd.n && lo.k == O_IMM && a->o.k == O_IMM && lo.v >= 0 && lo.v <= INT32_MAX && c >= -lo.v && c <= INT32_MAX) {
            /* a constant start x = lo + c >= 0: then x <= y (the loop is not empty), and y = hop - 1 + c <u len is
             * the whole check (a y that wrapped is huge unsigned) */
            load(B, hop); if (c - 1) { load(C, IMM(c - 1)); r_add(B, C); }
            load(C, VS(a->arr)); ld_word(C, C, 0); r_cmp(B, C); jcc(C_AE, slow); continue; }
        load(A, lo); load(B, hop); r_addi(B, -1);
        for (int j = 0; j < a->gd.n; j++) { int c = a->gd.c[j]; load(C, a->gx[j]);
            if (c == C_LT) { r_cmp(C, A); jcc(C_LE, skip); r_addi(C, -1); r_cmp(C, B); r_cmov(C_LT, B, C); }
            else if (c == C_LE) { r_cmp(C, B); r_cmov(C_LT, B, C); }
            else if (c == C_GT) { r_cmp(C, B); jcc(C_GE, skip); r_addi(C, 1); r_cmp(C, A); r_cmov(C_GT, A, C); }
            else { r_cmp(C, A); r_cmov(C_GT, A, C); } }
        if (a->gd.n) { r_cmp(A, B); jcc(C_GT, skip); }
        if (!(a->o.k == O_IMM && a->o.v == 0)) { load(C, a->o); if (a->neg) { r_sub(A, C); r_sub(B, C); } else { r_add(A, C); r_add(B, C); } }
        r_cmp(A, B); jcc(C_A, slow);
        load(C, VS(a->arr)); ld_word(C, C, 0); r_cmp(B, C); jcc(C_AE, slow);
        place(skip); }
    place(lfast);
}

/* ---- inlining (production code only).  A call to a small function becomes a copy of its body,
 * with fresh locals and its parameters bound by let (or replaced, when the argument is a local or a
 * constant, which have no effects to order).  The copy makes the caller's code depend on the
 * callee's body, so this is the one place codegen reads another definition: code_key hashes every
 * inlined body (inl_key), and an edit marks the definitions whose key changed for recompilation
 * (reinline in runtime.c).  Traced code never inlines: a test's trace stays one mark per executed
 * definition, and the edit loop still recompiles one definition per edit. */
#define INL_MAX 48      /* expanded nodes of an inlinable body */
#define INL_HOT 160     /* ... called from inside a loop of the body being expanded (a call per byte costs more than the copy) */
#define INL_BUDGET 1024 /* nodes a definition may gain by inlining at its own call sites */
static int inl_off = -1;
static int inl_on(void) { if (inl_off < 0) { const char *v = getenv("PURE_INLINE"); inl_off = v && *v == '0'; } return !inl_off; }
static int esize(Def *c);
/* whether a call is inlined depends on the callee's expanded size and on whether the call sits in a loop of
 * the body it appears in (the caller's, or an inlined callee's own): both are facts of that body alone */
static int esz_loop(Def *c) { esize(c); return c->esz & 1; }
static int inlinable(int sym, int inloop) { Def *c = defs[sym]; return inl_on() && c && c->kind == D_FN && !c->native && !memo_mark[sym] && c->body && (esize(c) <= INL_MAX || (inloop && esize(c) <= INL_HOT && !esz_loop(c))); } /* a cached function keeps its slot (src/memo.c) */
static int in_loop_kid(Node *e, int i) { return (e->k == K_FOR && i >= 3) || ((e->k == K_ARR || e->k == K_BYTES) && i == 1); }
static int esz_node(Node *e, int lim, int inloop) {
    int s = e->k == K_CALL && inlinable(e->a, inloop) ? esize(defs[e->a]) : e->k == K_STR ? 1 + (int)(e->v < 1 << 20 ? e->v : 1 << 20) / 16 : 1; /* a literal is copied into the code at every inlined site: a table of bytes (tzdata) must not be */
    for (int i = 0; i < e->n && s <= lim; i++) if (e->kid[i]) s += esz_node(e->kid[i], lim - s, inloop || in_loop_kid(e, i));
    return s;
}
/* esz: the expanded size (clamped) times 2, plus 1 if the body has a loop of its own (no hot inlining then):
 * one value, so the edit-time recheck below sees a change of either */
static int has_loop(Node *e) { if (e->k == K_FOR || e->k == K_ARR || e->k == K_BYTES) return 1; for (int i = 0; i < e->n; i++) if (e->kid[i] && has_loop(e->kid[i])) return 1; return 0; }
static int esize(Def *c) { if (!c->esz_ok) { int s = esz_node(c->body, INL_HOT, 0); c->esz = (s > INL_HOT ? INL_HOT + 1 : s) << 1 | has_loop(c->body); c->esz_ok = 1; } return c->esz >> 1; }
typedef struct IBlk { struct IBlk *next; size_t used, cap; char p[]; } IBlk;
static IBlk *ia;
static void *ialloc(size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (!ia || ia->used + n > ia->cap) { size_t c = n > 65536 ? n : 65536; IBlk *b = xmalloc(sizeof *b + c); b->next = ia; b->used = 0; b->cap = c; ia = b; }
    void *r = ia->p + ia->used; ia->used += n; memset(r, 0, n); return r;
}
static void ifree(void) { while (ia) { IBlk *n = ia->next; free(ia); ia = n; } }
typedef struct { int base, np; Node *sub[6]; } IMap;
static int inl_used;
/* the decision at a call site: inside an inlined body (depth > 0) it depends on the callee alone,
 * which is what lets inl_key memoise a callee's whole expansion as one hash */
static int inl_site(int sym, int depth, int inloop) {
    if (!inlinable(sym, inloop)) return 0;
    if (depth == 0) { if (inl_used + esize(defs[sym]) > INL_BUDGET) return 0; inl_used += esize(defs[sym]); }
    return 1;
}
static Node *inode(Node *e, int n) { Node *c = ialloc(sizeof *c); *c = *e; c->n = n; c->kid = n ? ialloc(n * sizeof(Node *)) : NULL; return c; }
static Node *inl(Node *e, IMap *m, int depth, int inloop) {
    if (e->k == K_LOC && e->a < m->np && m->sub[e->a]) return inode(m->sub[e->a], 0);
    Node *c = inode(e, e->n);
    if (e->k == K_LOC || e->k == K_LET || e->k == K_FOR || e->k == K_ARR || e->k == K_BYTES) c->a = e->a + m->base;
    if (e->k == K_FOR) c->v = e->v + m->base;
    for (int i = 0; i < e->n; i++) if (e->kid[i]) c->kid[i] = inl(e->kid[i], m, depth, inloop || in_loop_kid(e, i));
    if (e->k != K_CALL || !inl_site(e->a, depth, inloop)) return c;
    Def *f = defs[e->a]; IMap n = { cg_nloc, f->np }; Node *lets[6] = { 0 }; cg_nloc += f->nloc;
    for (int i = 0; i < f->np; i++) { Node *a = c->kid[i];
        if (a->k == K_INT || a->k == K_LOC) n.sub[i] = a;
        else { Node *l = ialloc(sizeof *l); l->k = K_LET; l->n = 2; l->kid = ialloc(2 * sizeof(Node *)); l->a = n.base + i; l->kid[0] = a; lets[i] = l; } }
    Node *r = inl(f->body, &n, depth + 1, 0);
    for (int i = f->np - 1; i >= 0; i--) if (lets[i]) { lets[i]->kid[1] = r; r = lets[i]; }
    return r;
}
static Node *imk(int k, int n) { Node *c = ialloc(sizeof *c); c->k = k; c->n = n; c->kid = n ? ialloc(n * sizeof(Node *)) : NULL; return c; }
/* After inlining, loops that own their accumulator are found again (own_loop in ast.c, own_post): an inlined callee
 * can make an append visible (bytes.concat's body on the accumulator), which conversion could not see behind the call.
 * The expansion is a fresh copy and a function of what code_key hashes, so this changes nothing traced or proved. */
static void inl_expand(Def *d, int trc) {
    ifree(); cg_nloc = d->nloc; cg_body = d->body; inl_used = 0;
    if (d->body && !trc && inl_on()) { IMap id = { 0 }; cg_body = inl(d->body, &id, 0, 0); own_mkfn = imk; own_post = 1; own_walk(cg_body); own_post = 0; }
}
/* What the expansion reads, site by site in inl's order (arguments before the call): whether the
 * call is inlined and, if so, the callee's body hash, its callee ids, the layouts of its records
 * and, recursively, its own expansion (ik, memoised per store generation). */
static void ik_walk(Buf *b, Node *e, int depth, int inloop);
/* whether a call's result is an int: what reclaiming reads of a callee it does not inline (rc_int), so keys name it.
 * A C primitive's declared type is not always its result's (set returns its array): only these are ints. */
static int call_int(Def *c) {
    return c && c->kind == D_FN && !tkind[c->rty] && (c->native ? c->nint : c->body != NULL); }
static void rk_int(Buf *b, Def *c) { u8 t = (u8)call_int(c); bput(b, &t, 1); }
static H ik(Def *f) {
    if (!f->ik_ok) { Buf b = { 0 }; ik_walk(&b, f->body, 1, 0); f->ik = hbytes(b.p, b.n); free(b.p); f->ik_ok = 1; }
    return f->ik;
}
static void ik_walk(Buf *b, Node *e, int depth, int inloop) {
    for (int i = 0; i < e->n; i++) if (e->kid[i]) ik_walk(b, e->kid[i], depth, inloop || in_loop_kid(e, i));
    if ((e->k == K_ARR || e->k == K_FOR) && tkind[e->ty]) bput(b, &e->ty, 4); /* rc_keep's */
    if (e->k != K_CALL) return;
    u8 ok = inl_site(e->a, depth, inloop); bput(b, &ok, 1); if (!ok) return;
    Def *f = defs[e->a]; bput(b, &f->sh, 16);
    for (int i = 0; i < f->ncallees; i++) { bput(b, &f->callees[i], 4); Def *r = defs[f->callees[i]]; if (r && r->kind == D_REC) bput(b, &r->sh, 16); else rk_int(b, r); }
    H h = ik(f); bput(b, &h, 16);
}
static void inl_key(Buf *b, Def *d) { inl_used = 0; if (inl_on()) ik_walk(b, d->body, 0, 0); }
/* Keep the memos exact after sym is replaced by d.  An ik includes its inlined callees' iks, so it
 * is stale above sym; an invalid ik has no valid one above it, so the walk stops there.  A caller's
 * size depends on sym's only through the clamped esize, so it is recomputed only while sizes
 * change: an edit pays for the callers its size change reaches, not for its whole caller cone. */
static void ik_inval(int sym) { for (int i = 0; i < nrdeps[sym]; i++) { Def *u = defs[rdeps[sym][i]]; if (u && u->ik_ok) { u->ik_ok = 0; ik_inval(u->sym); } } }
/* An ik also records, at each call site, whether the callee is inlinable, so a callee whose size
 * changes invalidates its direct callers' iks even when no body above it changed.  (Without this, a
 * caller that had not inlined u kept a valid ik after u became inlinable, so its key no longer
 * described its code: stale production code, and a key the code cache could match wrongly.) */
static void esz_recheck(int sym) {
    for (int i = 0; i < nrdeps[sym]; i++) { Def *u = defs[rdeps[sym][i]]; if (!u || !u->esz_ok) continue;
        int o = u->esz; u->esz_ok = 0; esize(u); if (u->esz == o) continue;
        for (int j = 0; j < nrdeps[u->sym]; j++) { Def *p = defs[rdeps[u->sym][j]]; if (p && p->ik_ok) { p->ik_ok = 0; ik_inval(p->sym); } }
        esz_recheck(u->sym); }
}
static void inl_replaced(Def *d, Def *old) {
    ik_inval(d->sym);
    if (!old || (old->esz_ok && (d->kind != D_FN || !d->body || (esize(d), d->esz != old->esz)))) esz_recheck(d->sym); /* !old: callers loaded before it sized it as missing */
}

/* Reclaiming a loop's garbage (production code, when the runtime sets ARENA[2]).  If every step's result is a scalar or a value from before the
 * loop, nothing made during a step outlives it, so the bump pointer goes back to where it was before the first step:
 * a loop of n steps that each allocate runs in one step's memory.  Decided from the expanded body, the layouts of its
 * records and whether the functions it calls return ints (all in code_key): results that are ints (rc_int), the
 * accumulator or index themselves, or an inner loop of the same kind whose start is one too.  The elements of
 * (arr N i BODY) and (bytes N i BODY) are steps too: with an int BODY each one's garbage goes back (eloop). */
static int rc_allocs(Node *e) { if (e->k == K_ARR || e->k == K_BYTES || e->k == K_NEW || e->k == K_CALL) return 1; for (int i = 0; i < e->n; i++) if (e->kid[i] && rc_allocs(e->kid[i])) return 1; return 0; }
/* An owning loop's step may end in in-place writes to its accumulator (set/bset in place, src/ast.c own_loop): the block
 * was made before the loop, and the writes store ints or bytes, so nothing the step made is kept either.  The
 * accumulators of the loop being decided and of inner loops started from them, with whether `set` stores ints into
 * them: a fresh (arr N j BODY) whose BODY is an int by construction (the element type is int), or an inner start from
 * such an accumulator.  `bset` needs only that its base is one of them. */
static int rc_acc[24], rc_iacc[24], rc_nacc;
static int rc_scalar(Node *e, int *ls, int nl);
/* an int whatever its locals hold: an element read's type is its default's */
static int rc_int(Node *e) {
    switch (e->k) {
    case K_INT: case K_PRIM: case K_LEN: case K_BGET: case K_AND: case K_OR: return 1;
    case K_FIELD: return e->op == 1 || (e->op == 0 && defs[e->a] && !tkind[defs[e->a]->fty[e->ix]]); /* a sum's tag, an int field */
    case K_CALL: return call_int(defs[e->a]);
    case K_GET: return rc_int(e->kid[2]);
    case K_IF: return rc_int(e->kid[1]) && rc_int(e->kid[2]);
    case K_LET: return rc_int(e->kid[1]);
    default: return 0;
    }
}
static int rc_ielem(Node *init) {
    if (init->k == K_ARR) { int l1[24] = { init->a }; return rc_scalar(init->kid[1], l1, 1); } /* ls grows in place up to 24 */
    if (init->k == K_LOC) for (int i = 0; i < rc_nacc; i++) if (rc_acc[i] == init->a) return rc_iacc[i];
    return 0; }
static int rc_inpl(Node *e) {
    static int si, bi; if (!si) { si = intern("set in place", 12); bi = intern("bset in place", 13); }
    if (e->k != K_CALL || e->n != 3 || (e->a != si && e->a != bi)) return 0;
    Node *x = e; while (x->k == K_CALL && x->n == 3 && x->a == e->a) x = x->kid[0];
    if (x->k != K_LOC) return 0;
    for (int i = 0; i < rc_nacc; i++) if (rc_acc[i] == x->a) return e->a == bi || rc_iacc[i];
    return 0; }
static int rc_scalar(Node *e, int *ls, int nl) {
    switch (e->k) {
    case K_CALL: return rc_inpl(e) || rc_int(e);
    case K_GET: case K_FIELD: case K_INT: case K_PRIM: case K_LEN: case K_BGET: case K_AND: case K_OR: return rc_int(e);
    case K_LOC: for (int i = 0; i < nl; i++) if (ls[i] == e->a) return 1; return 0;
    case K_IF: return rc_scalar(e->kid[1], ls, nl) && rc_scalar(e->kid[2], ls, nl);
    case K_LET: if (nl < 24 && rc_scalar(e->kid[0], ls, nl)) { ls[nl] = e->a; return rc_scalar(e->kid[1], ls, nl + 1); } return rc_scalar(e->kid[1], ls, nl);
    case K_FOR: if (nl + 2 > 24 || rc_nacc >= 24 || !rc_scalar(e->kid[2], ls, nl)) return 0; ls[nl] = (int)e->v; ls[nl + 1] = e->a;
        { int ie = rc_ielem(e->kid[2]); if (rc_nacc >= 24) return 0; rc_acc[rc_nacc] = (int)e->v; rc_iacc[rc_nacc++] = ie; } return rc_scalar(e->kid[4], ls, nl + 2);
    default: return 0;
    }
}
/* the arena's bump pointer now, or 0 when the runtime does not allow reclaiming; and back to it after a step */
static int rc_mark_at(void) { int m = alloc_tmp(), A = RA(), B = RB(); ld_abs(A, ARENA + 16); ld_abs(B, ARENA); arith(P_MUL, A, RG(A), RG(B)); store_r(m, A); return m; }
static void rc_back(int mark) { int lk = newlab(), A = opreg(VS(mark), RA()); jcc(inv(emit_cmp(C_NE, RG(A), IMM(0))), lk); st_abs(ARENA, A); place(lk); }
static int fill_mark = -1, fill_keep = -1; /* the arr or bytes being filled reclaims each element's garbage: elements of ints, or of this type (rc_keep) */
/* Steps whose results are made of blocks (bytes, records, arrays) keep those and give the rest back: once the steps since
 * the mark have left RC_KEEP bytes above it, their results' blocks move down to it ("keep in place", src/db.c), which
 * costs no more than half of what was allocated.  Blocks below the mark cannot point above it, because blocks are immutable
 * except an owned accumulator's: an element is made whole before it is stored, and a loop that writes in place is left
 * out.  Values holding a db are too (its nodes are not blocks of a type). */
#ifndef RC_KEEP /* a build with it at 0 moves every step's result: how to stress this */
#define RC_KEEP 65536
#endif
static int rc_keepable(int t, int dep) {
    if (dep > 24 || tkind[t] == 4) return 0; if (tkind[t] < 2) return 1; if (tkind[t] == 2) return rc_keepable(telem[t], dep + 1);
    static int on[24]; for (int i = 0; i < dep; i++) if (on[i] == t) return 1; /* inside itself: decided there */
    Def *r = defs[telem[t]]; if (!r || r->kind != D_REC || dep >= 24) return 0; on[dep] = t;
    if (!r->nv) { for (int i = 0; i < r->nf; i++) { on[dep] = t; if (!rc_keepable(r->fty[i], dep + 1)) return 0; } return 1; }
    for (int v = 0; v < r->nv; v++) for (int i = 0; i < r->vnf[v]; i++) { on[dep] = t; if (!rc_keepable(r->vfty[v][i], dep + 1)) return 0; }
    return 1;
}
static int rc_calls(Node *e) { if (e->k == K_CALL) return 1; for (int i = 0; i < e->n; i++) if (e->kid[i] && rc_calls(e->kid[i])) return 1; return 0; }
static int rc_writes(Node *e) { /* in place, anywhere in it, or a flat's chain (rc_flat) */
    if (e->k == K_NEW && e->op == 9) return 1;
    if (e->k == K_CALL) { const char *s = sym_name[e->a]; size_t n = strlen(s); if ((n > 9 && !strcmp(s + n - 9, " in place")) || !strcmp(s, "flat link")) return 1; } /* a flat's accumulator is a chain, not the bytes its type says */
    for (int i = 0; i < e->n; i++) if (e->kid[i] && rc_writes(e->kid[i])) return 1; return 0; }
static int rc_keeps(Node *body, int t) { return !traced && inl_on() && tkind[t] && rc_calls(body) && rc_keepable(t, 0); } /* the type is in code_key through ik_walk */
static int rc_slot(void) { static int S; return S ? S : (S = intern("keep in place", 13)); }
/* once more than the limit (thr, or RC_KEEP) lies above m: v or, with p >= 0, the elements [v, i] of p go down to m */
static void rc_keep(int v, int m, int thr, int t, int p, int i) {
    int A = RA(), lk = newlab(); ld_abs(A, ARENA); arith(P_SUB, A, RG(A), VS(m)); jcc(inv(emit_cmp(C_GT, RG(A), thr < 0 ? IMM(RC_KEEP) : VS(thr))), lk);
    ld_abs(A, ARENA + 16); jcc(inv(emit_cmp(C_NE, RG(A), IMM(0))), lk);
    Op a[5] = { VS(v), VS(m), IMM(t), p < 0 ? IMM(0) : VS(p), i < 0 ? IMM(0) : VS(i) }; int dr[5]; for (int k = 0; k < 5; k++) dr[k] = ARCH == X64 ? X_ARGS[k] : k;
    par_move(5, dr, a); if (counting) { ncalls++; ev(E_CALL, 0); }
    u64 slot = SLOTS_P + 8ULL * rc_slot(); if (ARCH == X64) { e8(0xFF); e8(0x14); e8(0x25); e32((u32)slot); } else { a_movimm(16, slot); ei(0xF9400000 | 16 << 5 | 16); ei(0xD63F0000 | 16 << 5); }
    store_r(v, RET); ld_abs(A, ARENA);
    if (thr < 0) store_r(m, A); /* what it kept stays: the next steps start above it */
    else { arith(P_SUB, A, RG(A), VS(m)); shift(P_SHL, A, RG(A), IMM(1)); arith(P_ADD, A, RG(A), IMM(RC_KEEP)); store_r(thr, A); } /* a loop's next limit: twice what it kept, which it may drop */
    place(lk);
}
/* (flat n i PIECE): the accumulator is a chain, whose links and pieces are older than what follows them */
#define RC_CHAIN -2
static int rc_flat(Node *e) { static int Sn, Sl; if (!Sn) { Sn = intern("flat nil", 8); Sl = intern("flat link", 9); }
    Node *a = e->kid[2], *b = e->kid[4]; return !traced && inl_on() && a->k == K_CALL && a->a == Sn && b->k == K_CALL && b->a == Sl && b->kid[0]->k == K_LOC && b->kid[0]->a == (int)e->v && rc_calls(b->kid[1]); }
static void gen_to(Node *e, int D) { put(D, gen(e, D)); }
static int simple(Node *e) { return e->k == K_INT || e->k == K_LOC; }
static Op opnd_of(Node *e) { if (e->k == K_INT) return IMM(e->v); return VS(e->a); }
static int is_cmp(Node *e) { return e->k == K_PRIM && e->op >= P_EQ && e->op <= P_GE; }
static int is_zero(Node *e) { return e->k == K_INT && e->v == 0; }
static int is_band(Node *e) { return e->k == K_PRIM && e->op == P_BAND; }
/* ops in e if it is total, cheap straight-line arithmetic on locals and constants, else a large number */
static int cheap(Node *e) {
    if (e->k == K_INT || e->k == K_LOC) return 0;
    if (e->k != K_PRIM || e->op == P_DIV || e->op == P_MOD || is_cmp(e) || e->op == P_NOT || e->op == P_MIN || e->op == P_MAX) return 99;
    int c = 1; for (int i = 0; i < e->n; i++) c += cheap(e->kid[i]); return c;
}
/* (and (>= x lo) (<= x hi)) with x a local and constants lo <= hi (> and < too): x in [lo, hi] is
 * one unsigned compare, (x - lo) <=u (hi - lo), exact under wrapping subtraction */
static int range_of(Node *c, i64 *lo, i64 *hi) {
    if (c->k != K_AND || !is_cmp(c->kid[0]) || !is_cmp(c->kid[1])) return 0;
    Node *a = c->kid[0], *b = c->kid[1];
    if (a->kid[0]->k != K_LOC || a->kid[1]->k != K_INT || b->kid[0]->k != K_LOC || b->kid[1]->k != K_INT || a->kid[0]->a != b->kid[0]->a) return 0;
    i64 l = a->kid[1]->v, h = b->kid[1]->v;
    if (a->op == P_GT) { if (l == INT64_MAX) return 0; l++; } else if (a->op != P_GE) return 0;
    if (b->op == P_LT) { if (h == INT64_MIN) return 0; h--; } else if (b->op != P_LE) return 0;
    if (l > h) return 0; *lo = l; *hi = h; return 1;
}
static int is_cond(Node *c) { i64 l, h; return is_cmp(c) || range_of(c, &l, &h); }
/* flags for comparison node c; returns the condition that holds when c is true */
static int emit_cond(Node *c) {
    i64 lo, hi; if (range_of(c, &lo, &hi)) { arith(P_SUB, RA(), VS(c->kid[0]->kid[0]->a), IMM(lo)); return emit_cmp(C_BE, RG(RA()), IMM((i64)((u64)hi - (u64)lo))); }
    int cc = c->op - P_EQ; Node *l = c->kid[0], *r = c->kid[1];
    if (cc == C_EQ || cc == C_NE) {
        Node *bn = is_zero(r) && is_band(l) ? l : is_zero(l) && is_band(r) ? r : NULL;
        if (bn) { Op x = gen(bn->kid[0], simple(bn->kid[1]) ? REGD(RA()) : ANY), y = gen(bn->kid[1], ANY); emit_test(x, y); return cc; }
    }
    Op a = gen(l, simple(r) ? REGD(RA()) : ANY), b = gen(r, ANY);
    return emit_cmp(cc, a, b);
}
/* jump to lab when the truth of c is want */
static void jump_if(Node *c, int lab, int want) {
    if (is_cond(c)) { int cc = emit_cond(c); jcc(want ? cc : inv(cc), lab); return; }
    if (c->k == K_PRIM && c->op == P_NOT) { jump_if(c->kid[0], lab, !want); return; }
    if (c->k == K_AND || c->k == K_OR) {
        if ((c->k == K_AND) == want) { int skip = newlab(); jump_if(c->kid[0], skip, !want); jump_if(c->kid[1], lab, want); place(skip); }
        else { jump_if(c->kid[0], lab, want); jump_if(c->kid[1], lab, want); }
        return;
    }
    if (c->k == K_INT) { if ((c->v != 0) == want) jmp(lab); return; }
    Op o = gen(c, REGD(RA()));
    if (ARCH == X64) { int r = opreg(o, XA); x_rr((u8[]){ 0x85 }, 1, r, r); jcc(want ? C_NE : C_EQ, lab); }
    else { int r = opreg(o, AA); ev(E_JCC, lab);
        if (x_short()) { jmp_fix(lab, 1); ei((want ? 0xB5000000 : 0xB4000000) | r); } else { ei((want ? 0xB4000040 : 0xB5000040) | r); jmp_fix(lab, 2); ei(0x14000000); } }
}
/* A fill loop's body (if (< i X) A B), X invariant, is two loops: A over [lo, m), B over [m, hi), with m = X
 * clamped to [lo, hi]; (bytes.concat a b) and cat3 become one loop per piece.  A piece that copies a run of
 * another block, (bget s (+ i c) d) with matching widths, is a block copy once vcheck has put the run in range. */
static int split_cond(Node *c, Node **x, i64 *adj, int *then_first) {
    if (!is_cmp(c)) return 0;
    int cc = c->op - P_EQ; Node *l = c->kid[0], *r = c->kid[1];
    if (is_iv(l) && inv_expr(r)) *x = r; else if (is_iv(r) && inv_expr(l)) { *x = l; cc = swapc(cc); } else return 0;
    *adj = 0;
    if (cc == C_GT || cc == C_LE) { if ((*x)->k != K_INT || (*x)->v == INT64_MAX) return 0; *adj = 1; cc = cc == C_GT ? C_GE : C_LT; }
    if (cc != C_LT && cc != C_GE) return 0;
    *then_first = cc == C_LT; return 1;
}
static void blkcopy(Acc *a, int byte, int p, Op lo, Op hi) {
    int A = RA(), B = RB(), C = RC(), sh = byte ? 0 : 3, has_off = !(a->o.k == O_IMM && a->o.v == 0);
    if (ARCH == X64) { /* rsi = source, rdi = destination, rcx = bytes: rep movsb (fast strings) */
        load(B, hi); load(C, lo); r_sub(B, C); if (sh) shift(P_SHL, B, RG(B), IMM(sh));
        load(A, lo); if (has_off) { load(C, a->o); if (a->neg) r_sub(A, C); else r_add(A, C); } if (sh) shift(P_SHL, A, RG(A), IMM(sh));
        load(C, VS(a->arr)); r_add(A, C); r_addi(A, 8);
        load(C, lo); if (sh) shift(P_SHL, C, RG(C), IMM(sh)); x_rm((u8[]){ 0x03 }, 1, C, VS(p)); r_addi(C, 8);
        e8(0x57); e8(0x56); mov_rr(6, A); mov_rr(7, C); e8(0xF3); e8(0xA4); e8(0x5E); e8(0x5F);
        return;
    }
    /* x9 = source, x10 = destination, x11 = bytes; 16 bytes a step with ldp/stp, then single bytes */
    load(C, hi); load(A, lo); r_sub(C, A); if (sh) shift(P_SHL, C, RG(C), IMM(sh));
    if (has_off) { load(B, a->o); if (a->neg) r_sub(A, B); else r_add(A, B); } if (sh) shift(P_SHL, A, RG(A), IMM(sh));
    load(B, VS(a->arr)); r_add(A, B); r_addi(A, 8);
    load(B, lo); if (sh) shift(P_SHL, B, RG(B), IMM(sh)); load(16, VS(p)); r_add(B, 16); r_addi(B, 8);
    int l16 = newlab(), ltail = newlab(), l1 = newlab(), ldone = newlab();
    ei(0xF1004000 | C << 5 | C); jcc(C_LT, ltail);                            /* subs x11, x11, #16 */
    place(l16); ei(0xA8C10000 | 17 << 10 | A << 5 | 16); ei(0xA8810000 | 17 << 10 | B << 5 | 16); /* ldp/stp x16, x17, post #16 */
    ei(0xF1004000 | C << 5 | C); jcc(C_GE, l16);
    place(ltail); ei(0xB1004000 | C << 5 | C); jcc(C_EQ, ldone);              /* adds x11, x11, #16 */
    place(l1); ei(0x38401400 | A << 5 | 16); ei(0x38001400 | B << 5 | 16);    /* ldrb/strb w16, post #1 */
    ei(0xF1000400 | C << 5 | C); jcc(C_NE, l1);
    place(ldone);
}
static void eloop(Node *body, int byte, int iv, int p, Op lo, Op hi, int version) {
    int A = RA(), B = RB(), C = RC();
    int km = -1, kj = -1; if (fill_keep >= 0) { km = alloc_tmp(); kj = alloc_tmp(); ld_abs(A, ARENA); store_r(km, A); put(kj, lo); } /* the first element not yet kept */
    int nv = version ? vplan(iv, -1, body, NULL) : 0, lslow = newlab(), lend = newlab(), nu0 = nunchk;
    if (nv) { vcheck(lo, hi, lslow); for (int k = 0; k < nv; k++) unchk[nunchk++] = accs[k].g; }
    for (int ver = 0; ver < 1 + !!nv; ver++) {
        if (ver) { nunchk = nu0; jmp(lend); place(lslow); }
        int ltop = newlab(), lbody = newlab(); put(iv, lo); jmp(ltop);
        loopdepth++; place(lbody);
        { int fk = fill_keep; fill_keep = -1; int fm = fill_mark; fill_mark = -1; Op v = gen(body, REGD(A)); fill_mark = fm; int rv = opreg(v, A), rp = opreg(VS(p), B), ri = opreg(VS(iv), C); st_elem(rp, ri, rv, byte); if (fm >= 0) rc_back(fm); if (fk >= 0) rc_keep(kj, km, -1, fk, p, iv); fill_keep = fk; }
        { int d = dst_reg(iv); arith(P_ADD, d, VS(iv), IMM(1)); store_r(iv, d); }
        place(ltop); jcc(emit_cmp(C_LT, VS(iv), hi), lbody); loopdepth--;
    }
    place(lend); nunchk = nu0;
}
static void fill(Node *whole, Node *body, int byte, int iv, int p, Op lo, Op hi) {
    int A = RA(), B = RB(); Node *x; i64 adj; int tf; Acc a;
    vscope(iv, -1, whole, NULL);
    if (!ver_on()) { eloop(body, byte, iv, p, lo, hi, 0); return; }
    if (body->k == K_IF && split_cond(body->kid[0], &x, &adj, &tf)) {
        Op xo = adj ? IMM(x->v + 1) : mat(x); int m = alloc_tmp();
        load(A, xo); load(B, lo); r_cmp(A, B); r_cmov(C_LT, A, B); load(B, hi); r_cmp(A, B); r_cmov(C_GT, A, B); store_r(m, A);
        fill(whole, body->kid[tf ? 1 : 2], byte, iv, p, lo, VS(m));
        fill(whole, body->kid[tf ? 2 : 1], byte, iv, p, VS(m), hi);
        return;
    }
    if (nunchk <= 256 - 64 && acc_of(body, &a) && (body->k == K_BGET) == byte) {
        int lslow = newlab(), lend = newlab(); a.gd.n = 0; accs[0] = a; nacc = 1;
        vcheck(lo, hi, lslow); blkcopy(&accs[0], byte, p, lo, hi); jmp(lend);
        place(lslow); eloop(body, byte, iv, p, lo, hi, 0); place(lend);
        return;
    }
    eloop(body, byte, iv, p, lo, hi, 1);
}
static Op gen(Node *e, int dst) {
    switch (e->k) {
    case K_INT: case K_LOC: return opnd_of(e);
    case K_PRIM: {
        int p = e->op;
        if (p == P_MUL) for (int k = nsr - 1; k >= 0; k--) if (sr[k].mul == e) return VS(sr[k].t);
        if (p == P_NEG || p == P_NOT || p >= P_CLZ) {
            Op a = gen(e->kid[0], REGD(RA())); int D = dst == ANY ? alloc_tmp() : dst, d = dst_reg(D);
            if (a.k == O_IMM) mov_ri(d, fold(p, a.v, 0));
            else if (p >= P_CLZ) { /* x86: lzcnt/tzcnt/popcnt (64 for 0, as ARM64 clz); ARM64: clz, rbit+clz, cnt+addv through v31 */
                if (ARCH == X64) { load(d, a); e8(0xF3); x_rex(d, d); e8(0x0F); e8(p == P_CLZ ? 0xBD : p == P_CTZ ? 0xBC : 0xB8); e8(0xC0 | (d & 7) << 3 | (d & 7)); }
                else { int ra = opreg(a, AA);
                    if (p == P_CLZ) ei(0xDAC01000 | ra << 5 | d);
                    else if (p == P_CTZ) { ei(0xDAC00000 | ra << 5 | d); ei(0xDAC01000 | d << 5 | d); }
                    else { ei(0x9E67001F | ra << 5); ei(0x0E205BFF); ei(0x0E31BBFF); ei(0x0E013FE0 | d); } } }
            else if (p == P_NEG) { if (ARCH == X64) { load(d, a); x_neg(d); } else { int ra = opreg(a, AA); ei(0xCB0003E0 | ra << 16 | d); } }
            else setcc_to(emit_cmp(C_EQ, a, IMM(0)), d);
            return done(D, d);
        }
        if (is_cmp(e)) { int cc = emit_cond(e); int D = dst == ANY ? alloc_tmp() : dst, d = dst_reg(D); setcc_to(cc, d); return done(D, d); }
        if ((p == P_ADD || p == P_SUB) && e->kid[1]->k == K_INT) { /* (+ (+ x c1) c2) is (+ x c1+c2) under wrapping */
            u64 c = 0; Node *x = e;
            while (x->k == K_PRIM && (x->op == P_ADD || x->op == P_SUB) && x->kid[1]->k == K_INT) { c += x->op == P_ADD ? (u64)x->kid[1]->v : -(u64)x->kid[1]->v; x = x->kid[0]; }
            Op a = gen(x, REGD(RA())); int D = dst == ANY ? alloc_tmp() : dst, d = dst_reg(D);
            arith(P_ADD, d, a, IMM((i64)c)); return done(D, d);
        }
        Op a = gen(e->kid[0], simple(e->kid[1]) ? REGD(RA()) : ANY), b = gen(e->kid[1], ANY);
        int D = dst == ANY ? alloc_tmp() : dst, d = dst_reg(D);
        if (p <= P_MOD || (p >= P_BAND && p <= P_BXOR)) { if (p == P_DIV || p == P_MOD) divmod(p == P_MOD, d, a, b); else arith(p, d, a, b); }
        else if (p == P_SHL || p == P_SHR) shift(p, d, a, b);
        else { /* min / max */
            if (a.k == O_IMM && b.k == O_IMM) mov_ri(d, fold(p, a.v, b.v));
            else if (ARCH == X64) {
                load(XA, a); if (b.k == O_IMM) { mov_ri(XB, b.v); b = RG(XB); }
                x_rm((u8[]){ 0x3B }, 1, XA, b); x_rm((u8[]){ 0x0F, (u8)(p == P_MIN ? 0x4F : 0x4C) }, 2, XA, b); mov_rr(d, XA);
            } else { int ra = opreg(a, AA), rb = opreg(b, AB); ei(0xEB00001F | rb << 16 | ra << 5); ei(0x9A800000 | rb << 16 | (u32)A_CC[p == P_MIN ? C_LT : C_GT] << 12 | ra << 5 | d); }
        }
        return done(D, d);
    }
    case K_IF: {
        if (is_cond(e->kid[0]) && e->kid[1]->k == K_INT && e->kid[2]->k == K_INT && e->kid[1]->v + e->kid[2]->v == 1 && (e->kid[1]->v | e->kid[2]->v) == 1) { /* (if c 1 0) is c */
            int cc = emit_cond(e->kid[0]); int D = dst == ANY ? alloc_tmp() : dst, d = dst_reg(D); setcc_to(e->kid[1]->v ? cc : inv(cc), d); return done(D, d);
        }
        if (is_cond(e->kid[0]) && cheap(e->kid[1]) <= 2 && cheap(e->kid[2]) <= 2) { /* both arms are a few total ops: compute both and select, no branch to mispredict */
            Op t = gen(e->kid[1], ANY), f = gen(e->kid[2], ANY);
            if (t.k == O_IMM) { int r = alloc_tmp(); put(r, t); t = VS(r); }
            if (f.k == O_IMM) { int r = alloc_tmp(); put(r, f); f = VS(r); }
            int cc = emit_cond(e->kid[0]); int D = dst == ANY ? alloc_tmp() : dst, d = dst_reg(D);
            if (ARCH == X64) {
                if (peek(t) == d) { if (t.k == O_VS) use(t.v, 1); t = f; cc = inv(cc); } else load(d, f); /* mov leaves the flags alone */
                x_rm((u8[]){ 0x0F, (u8)(0x40 + X_CC[cc]) }, 2, d, t);
            } else { int rt = opreg(t, AA), rf = opreg(f, AB); ei(0x9A800000 | rf << 16 | (u32)A_CC[cc] << 12 | rt << 5 | d); }
            return done(D, d);
        }
        int D = dst == ANY ? alloc_tmp() : dst, le = newlab(), lend = newlab();
        jump_if(e->kid[0], le, 0);
        gen_to(e->kid[1], D); jmp(lend);
        place(le); gen_to(e->kid[2], D); place(lend);
        return D <= -2 ? RG(-2 - D) : VS(D);
    }
    case K_AND: case K_OR: {
        int lf = newlab(), lend = newlab();
        jump_if(e, lf, 0);
        int D = dst == ANY ? alloc_tmp() : dst, d = dst_reg(D);
        mov_ri(d, 1); jmp(lend); place(lf); mov_ri(d, 0); place(lend);
        return done(D, d);
    }
    case K_LET: gen_to(e->kid[0], e->a); return gen(e->kid[1], dst);
    case K_FOR: { /* rotated: one conditional branch per iteration */
        int iv = e->a, acc = (int)e->v;
        gen_to(e->kid[0], iv);
        Op hop; if (simple(e->kid[1])) hop = opnd_of(e->kid[1]); else { int h = alloc_tmp(); gen_to(e->kid[1], h); hop = VS(h); }
        int kt = rc_keeps(e->kid[4], e->ty) && !rc_writes(e->kid[4]) && !(e->kid[3] && rc_writes(e->kid[3])) ? e->ty : -1, km = -1, kl = -1;
        if (rc_flat(e)) { kt = RC_CHAIN; km = alloc_tmp(); int A = RA(); ld_abs(A, ARENA); store_r(km, A); }
        else if (kt >= 0) { km = alloc_tmp(); kl = alloc_tmp(); int A = RA(); ld_abs(A, ARENA); store_r(km, A); put(kl, IMM(RC_KEEP)); } /* before the start value: what a step keeps is all above it */
        gen_to(e->kid[2], acc);
        int mark = -1; /* reclaim: the arena's bump pointer before the first iteration, or 0 when the runtime does not allow it */
        if (!traced && rc_allocs(e->kid[4]) | (e->kid[3] && rc_allocs(e->kid[3]))) { int ls[24] = { acc, iv }; rc_nacc = 0; int ie = rc_ielem(e->kid[2]); rc_nacc = 0; rc_acc[0] = acc; rc_iacc[0] = ie; rc_nacc = 1; if (rc_scalar(e->kid[4], ls, 2)) {
            mark = rc_mark_at(); } }
        int sr0 = nsr, sf0 = nsafe, ng = 0, gt[8]; Op gk[8];
        if (safe_bound(e->kid[0], e->kid[1]) && nsafe < 64) { safe[nsafe].s = e->kid[1]->kid[0]->a; safe[nsafe].i = iv; nsafe++; }
        { nbnd = 0; bound_in(e->kid[4]); if (e->kid[3]) bound_in(e->kid[3]); bnd_iv = iv; bnd_acc = acc;
          int m0 = nsr; find_muls(e->kid[4]); if (e->kid[3]) find_muls(e->kid[3]);
          for (int k = m0; k < nsr; k++) { Node *o = sr_other(sr[k].mul); Op op = o->k == K_INT ? IMM(o->v) : VS(o->a); int g;
              for (g = 0; g < ng; g++) if (gk[g].k == op.k && gk[g].v == op.v) break;
              if (g == ng) { if (ng == 8) { nsr = k; break; } gk[ng] = op; gt[ng] = alloc_tmp(); int d = dst_reg(gt[ng]); arith(P_MUL, d, VS(iv), op); store_r(gt[ng], d); ng++; }
              sr[k].t = gt[g]; } }
        int nv = e->kid[3] && loopdepth ? 0 : vplan(iv, acc, e->kid[4], e->kid[3]), lslow = newlab(), lall = newlab(), nu0 = nunchk;
        if (nv) { vcheck(VS(iv), hop, lslow); for (int k = 0; k < nv; k++) unchk[nunchk++] = accs[k].g; }
        for (int ver = 0; ver < 1 + !!nv; ver++) {
            if (ver) { nunchk = nu0; jmp(lall); place(lslow); }
            int ltop = newlab(), ldone = newlab(), lbody = newlab();
            if (e->kid[3] || e->kid[0]->k != K_INT || hop.k != O_IMM || e->kid[0]->v >= hop.v) jmp(ltop);
            loopdepth++; place(lbody);
            gen_to(e->kid[4], acc);
            if (mark >= 0) rc_back(mark); else if (km >= 0) rc_keep(acc, km, kl, kt, -1, -1);
            { int d = dst_reg(iv); arith(P_ADD, d, VS(iv), IMM(1)); store_r(iv, d); }
            for (int g = 0; g < ng; g++) { int d = dst_reg(gt[g]); arith(P_ADD, d, VS(gt[g]), gk[g]); store_r(gt[g], d); }
            place(ltop);
            int cc = emit_cmp(C_LT, VS(iv), hop);
            if (e->kid[3]) { jcc(inv(cc), ldone); jump_if(e->kid[3], lbody, 1); } else jcc(cc, lbody);
            loopdepth--; place(ldone);
        }
        place(lall); nunchk = nu0; nsr = sr0; nsafe = sf0;
        return VS(acc);
    }
    case K_CALL: {
        Op args[6]; for (int i = 0; i < e->n; i++) args[i] = gen(e->kid[i], ANY);
        u64 slot = (traced ? SLOTS_T : SLOTS_P) + 8ULL * e->a;
        int dregs[6]; for (int i = 0; i < e->n; i++) dregs[i] = ARCH == X64 ? X_ARGS[i] : i;
        par_move(e->n, dregs, args);
        if (counting) { ncalls++; ev(E_CALL, 0); }
        if (ARCH == X64) { e8(0xFF); e8(0x14); e8(0x25); e32((u32)slot); }
        else { a_movimm(16, slot); ei(0xF9400000 | 16 << 5 | 16); ei(0xD63F0000 | 16 << 5); }
        int D = dst == ANY ? alloc_tmp() : dst, d = dst_reg(D); mov_rr(d, RET); return done(D, d);
    }
    case K_NEW: { /* [nfields][fields] */
        Op v[256]; if (e->n > 256) die("too many fields");
        if (e->op == 9) { /* an owned record accumulator (own_rtail in ast.c): every value first, then the stores into its block */
            for (int i = 0; i < e->n; i++) v[i] = gen(e->kid[i], ANY);
            int A = RA(), C = RC(), rb = opreg(v[0], C); if (rb != C) mov_rr(C, rb);
            for (int i = 0, j = 1; i < 64; i++) if ((u64)e->v >> i & 1) st_word(C, 8 + 8 * i, opreg(v[j++], A));
            int D = dst == ANY ? alloc_tmp() : dst, d = dst_reg(D); mov_rr(d, C); return done(D, d); }
        for (int i = 0; i < e->n; i++) v[i] = gen(e->kid[i], ANY);
        int ltrap = newlab(), lend = newlab(), A = RA(), B = RB(), C = RC();
        mov_ri(A, 8 + 8LL * e->n); ld_abs(C, ARENA); r_add(A, C); ld_abs(B, ARENA + 8); r_cmp(A, B); jcc(C_A, ltrap); st_abs(ARENA, A);
        mov_ri(A, e->n); st_word(C, 0, A);
        for (int i = 0; i < e->n; i++) st_word(C, 8 + 8 * i, opreg(v[i], A));
        jmp(lend); place(ltrap); trap(); place(lend);
        int D = dst == ANY ? alloc_tmp() : dst, d = dst_reg(D); mov_rr(d, C); return done(D, d);
    }
    case K_FIELD: case K_LEN: {
        Op a = gen(e->kid[0], REGD(RA())); int ra = opreg(a, RA());
        int D = dst == ANY ? alloc_tmp() : dst, d = dst_reg(D); ld_word(d, ra, e->k == K_LEN ? 0 : 8 + 8 * e->ix); return done(D, d);
    }
    case K_STR: { /* immutable, so the block lives in the code itself: jump over it, take its address */
        int ldata = newlab(), lover = newlab(), D = dst == ANY ? alloc_tmp() : dst, d = dst_reg(D);
        if (ARCH == A64) { jmp_fix(ldata, 3); ei(0x10000000 | d); } /* before the data: adr reaches 1 MB, and a literal may be larger */
        jmp(lover);
        if (ARCH == A64) while (cpos & 3) e8(0); else while (cpos & 7) e8(0x90);
        if (e->v > (i64)sizeof cb - (1 << 20) - cpos) die("definition too large: its literals pass 15 MB (read a file instead)");
        place(ldata); memcpy(cb + cpos, &e->v, 8); cpos += 8; if (e->v) memcpy(cb + cpos, e->str, e->v); cpos += e->v;
        if (ARCH == A64) while (cpos & 3) e8(0);
        place(lover);
        if (ARCH == X64) { e8(0x48 | (d >> 3) << 2); e8(0x8D); e8(0x05 | (d & 7) << 3); jmp_fix(ldata, 0); e32(0); }
        return done(D, d);
    }
    case K_GET: case K_BGET: { /* (get a i d): element i, or d when i is outside [0, len) (one unsigned compare) */
        if (e->kid[0]->k == K_LOC && e->kid[1]->k == K_LOC) for (int k = 0; k < nsafe; k++) if (safe[k].s == e->kid[0]->a && safe[k].i == e->kid[1]->a) {
            int D = dst == ANY ? alloc_tmp() : dst, d = dst_reg(D), ri = opreg(VS(e->kid[1]->a), RA()), rb = opreg(VS(e->kid[0]->a), RB());
            ld_elem(d, rb, ri, e->k == K_BGET); return done(D, d); }
        for (int k = 0; k < nunchk; k++) if (unchk[k] == e) { /* in range: checked before the loop (vcheck) */
            Op pa = gen(e->kid[0], ANY), pi = gen(e->kid[1], REGD(RA()));
            int D = dst == ANY ? alloc_tmp() : dst, d = dst_reg(D), ri = opreg(pi, RA()), rb = opreg(pa, RB());
            ld_elem(d, rb, ri, e->k == K_BGET); return done(D, d); }
        Op pa = gen(e->kid[0], ANY), pi = gen(e->kid[1], REGD(RA()));
        int D = dst == ANY ? alloc_tmp() : dst, d = dst_reg(D), ld = newlab(), lend = newlab();
        int ri = opreg(pi, RA()), rb = opreg(pa, RB());
        ld_word(RC(), rb, 0); r_cmp(ri, RC()); jcc(C_AE, ld);
        ld_elem(d, rb, ri, e->k == K_BGET); if (D >= 0) store_r(D, d); jmp(lend);
        place(ld); gen_to(e->kid[2], D); place(lend);
        return D <= -2 ? RG(-2 - D) : VS(D);
    }
    case K_ARR: case K_BYTES: { /* bump-allocate [len][elems], then fill: element i = body */
        int byte = e->k == K_BYTES, iv = e->a, ltrap = newlab(), lok = newlab(), lend = newlab(), A = RA(), B = RB(), C = RC();
        load(A, gen(e->kid[0], REGD(A)));
        int p = alloc_tmp(), h = alloc_tmp();
        jcc(emit_cmp(C_GE, RG(A), IMM(0)), lok); mov_ri(A, 0); place(lok);
        mov_ri(B, MAXLEN); r_cmp(A, B); jcc(C_GT, ltrap);
        store_r(h, A);
        if (byte) { arith(P_ADD, A, RG(A), IMM(15)); arith(P_BAND, A, RG(A), IMM(~7LL)); }
        else { shift(P_SHL, A, RG(A), IMM(3)); arith(P_ADD, A, RG(A), IMM(8)); }
        ld_abs(C, ARENA); r_add(A, C); ld_abs(B, ARENA + 8); r_cmp(A, B); jcc(C_A, ltrap); st_abs(ARENA, A);
        store_r(p, C); st_word(C, 0, opreg(VS(h), A));
        int sf0 = nsafe; if (e->kid[0]->k == K_LEN && e->kid[0]->kid[0]->k == K_LOC && nsafe < 64) { safe[nsafe].s = e->kid[0]->kid[0]->a; safe[nsafe].i = iv; nsafe++; }
        int fm = fill_mark, fk = fill_keep; fill_mark = fill_keep = -1; if (!byte && rc_keeps(e->kid[1], telem[e->ty])) fill_keep = telem[e->ty]; else
        if (!traced && rc_allocs(e->kid[1])) { int ls[24] = { iv }; rc_nacc = 0; if (rc_scalar(e->kid[1], ls, 1)) fill_mark = rc_mark_at(); }
        fill(e->kid[1], e->kid[1], byte, iv, p, IMM(0), VS(h)); fill_mark = fm; fill_keep = fk;
        nsafe = sf0;
        jmp(lend); place(ltrap); trap(); place(lend);
        if (dst == ANY) return VS(p);
        put(dst, VS(p)); return dst <= -2 ? RG(-2 - dst) : VS(dst);
    }
    }
    die("bad node"); return (Op){ 0 };
}

static void trace_mark(int sym) {
    if (ARCH == X64) { e8(0xC6); e8(0x04); e8(0x25); e32((u32)(TRACE + sym)); e8(1); }
    else { a_movimm(16, TRACE + sym); ei(0x52800031); ei(0x39000000 | 16 << 5 | 17); }
}
static int rec_used[256], nrec_used;
static void collect_recs(Node *e) {
    if (e->k == K_NEW || e->k == K_FIELD) { int seen = 0; for (int i = 0; i < nrec_used; i++) seen |= rec_used[i] == e->a; if (!seen && nrec_used < 256) rec_used[nrec_used++] = e->a; else if (!seen) die("too many records in one definition"); }
    for (int i = 0; i < e->n; i++) if (e->kid[i]) collect_recs(e->kid[i]);
}
/* A function's code also depends on the layout of the records its body builds
 * or reads (field offsets), so executing it marks those records as executed
 * too: editing a record then selects exactly the tests that ran code using it. */
static void trace_marks(Def *d) { trace_mark(d->sym); nrec_used = 0; collect_recs(d->body); for (int i = 0; i < nrec_used; i++) trace_mark(rec_used[i]); }
/* Frames: x86-64 pushes only the callee-saved registers it uses and keeps
 * spilled slots at [rsp + 8k], aligning rsp only when it calls; ARM64 stores
 * x30 only when it calls.  A leaf whose values fit the caller-saved registers
 * has no prologue at all. */
static int frame_x(void) { int S = 8 * nmem; if (!leaf && !((nsaved + nmem) & 1)) S += 8; return S; }
static int frame_a(void) { int F = (8 * (nmem + nsaved + !leaf) + 15) & ~15; if (F > 4095) die("frame too large"); return F; }
static void emit_body(Def *d) {
    cpos = 0; nlab = 0; nfix = 0; lastjmp_end = -1; loopdepth = 0; ntmp = cg_nloc; nsr = nsafe = 0; nev = 0; njmp = 0; relax = 0;
    if (ARCH == X64) {
        for (int i = 0; i < nsaved; i++) { int r = saved[i]; if (r >= 8) e8(0x41); e8(0x50 + (r & 7)); }
        int S = frame_x(); if (S) x_alu_i(5, 4, S);
    } else {
        int F = frame_a();
        if (F) ei(0xD10003FF | (u32)F << 10);
        if (!leaf) ei(0xF9000000 | (u32)((F - 8) / 8) << 10 | 31 << 5 | 30);
        for (int i = 0; i < nsaved; i++) ei(0xF9000000 | (u32)(nmem + i) << 10 | 31 << 5 | saved[i]);
    }
    if (traced) trace_marks(d);
    { /* parameters to their homes */
        int dr[6], n = 0; Op s[6];
        for (int i = 0; i < d->np; i++) { int a = ARCH == X64 ? X_ARGS[i] : i; if (vreg[i] < 0) store_r(i, a); }
        for (int i = 0; i < d->np; i++) if (vreg[i] >= 0) { dr[n] = vreg[i]; s[n] = RG(ARCH == X64 ? X_ARGS[i] : i); n++; }
        par_move(n, dr, s);
    }
    load(RET, gen(cg_body, REGD(RET)));
    if (ARCH == X64) {
        int S = frame_x(); if (S) x_alu_i(0, 4, S);
        for (int i = nsaved - 1; i >= 0; i--) { int r = saved[i]; if (r >= 8) e8(0x41); e8(0x58 + (r & 7)); }
        e8(0xC3);
    } else {
        int F = frame_a();
        for (int i = 0; i < nsaved; i++) ei(0xF9400000 | (u32)(nmem + i) << 10 | 31 << 5 | saved[i]);
        if (!leaf) ei(0xF9400000 | (u32)((F - 8) / 8) << 10 | 31 << 5 | 30);
        if (F) ei(0x910003FF | (u32)F << 10);
        ei(0xD65F03C0);
    }
    resolve_fixups();
}
static int vs_cmp(const void *x, const void *y) { double a = weight[*(int *)x], b = weight[*(int *)y]; return a < b ? 1 : a > b ? -1 : *(int *)x - *(int *)y; }
static int order_buf[MAXVS], asg[MAXVS], lab_blk[1 << 16]; static u8 cross[MAXVS];
static u64 *interf; static int iw; /* interference bit matrix, iw words per row; NULL: everything interferes */
static int conflict(int a, int b) { return !interf || (interf[(size_t)a * iw + (b >> 6)] >> (b & 63) & 1); }
/* backward liveness over the logged control-flow graph; fills interf and cross */
static void liveness(int n) {
    free(interf); interf = NULL; memset(cross, 0, n);
    int W = (n + 63) / 64, nb = 0;
    int *bs = xmalloc((nev + 2) * sizeof(int));
    for (int i = 0; i < nev; i++) {
        if (i == 0 || evk[i] == E_LAB || evk[i - 1] == E_JMP || evk[i - 1] == E_JCC) bs[nb++] = i;
        if (evk[i] == E_LAB) lab_blk[eva[i]] = nb - 1;
    }
    bs[nb] = nev;
    if ((double)nb * W * 4 + (double)n * W > 1 << 23) { /* too large to analyse: every slot conflicts and crosses any call */
        memset(cross, ncalls > 0, n); free(bs); return;
    }
    u64 *gen = xcalloc((size_t)nb * W * 4, 8), *kill = gen + (size_t)nb * W, *lin = kill + (size_t)nb * W, *lout = lin + (size_t)nb * W;
    for (int b = 0; b < nb; b++) for (int i = bs[b + 1] - 1; i >= bs[b]; i--) {
        int v = eva[i]; u64 m = 1ULL << (v & 63);
        if (evk[i] == E_R) gen[(size_t)b * W + (v >> 6)] |= m;
        else if (evk[i] == E_W) { gen[(size_t)b * W + (v >> 6)] &= ~m; kill[(size_t)b * W + (v >> 6)] |= m; }
    }
    for (int changed = 1; changed;) {
        changed = 0;
        for (int b = nb - 1; b >= 0; b--) {
            u64 *o = lout + (size_t)b * W, *in = lin + (size_t)b * W; int last = bs[b + 1] - 1, s1 = -1, s2 = -1;
            if (evk[last] == E_JMP) s1 = lab_blk[eva[last]];
            else { if (evk[last] == E_JCC) s1 = lab_blk[eva[last]]; if (b + 1 < nb) s2 = b + 1; }
            for (int w = 0; w < W; w++) {
                u64 x = (s1 >= 0 ? lin[(size_t)s1 * W + w] : 0) | (s2 >= 0 ? lin[(size_t)s2 * W + w] : 0);
                u64 y = gen[(size_t)b * W + w] | (x & ~kill[(size_t)b * W + w]);
                o[w] = x; if (y != in[w]) { in[w] = y; changed = 1; }
            }
        }
    }
    iw = W; interf = xcalloc((size_t)n * W, 8);
    u64 *live = xmalloc(W * 8);
    for (int b = 0; b < nb; b++) {
        memcpy(live, lout + (size_t)b * W, W * 8);
        for (int i = bs[b + 1] - 1; i >= bs[b]; i--) {
            int v = eva[i];
            if (evk[i] == E_W) {
                live[v >> 6] &= ~(1ULL << (v & 63));
                for (int w = 0; w < W; w++) for (u64 x = live[w]; x; x &= x - 1) { int u = w * 64 + __builtin_ctzll(x);
                    interf[(size_t)v * W + (u >> 6)] |= 1ULL << (u & 63); interf[(size_t)u * W + (v >> 6)] |= 1ULL << (v & 63); }
            } else if (evk[i] == E_R) live[v >> 6] |= 1ULL << (v & 63);
            else if (evk[i] == E_CALL) for (int w = 0; w < W; w++) for (u64 x = live[w]; x; x &= x - 1) cross[w * 64 + __builtin_ctzll(x)] = 1;
        }
    }
    free(live); free(gen); free(bs);
}
static int codegen(Def *d, int arch, int trc) {
    ARCH = arch; traced = trc; cur_sym = d->sym;
    counting = 1; nsaved = 0; nmem = 0; leaf = 0; ncalls = 0; nmoves = 0;
    inl_expand(d, trc);
    for (int i = 0; i < cg_nloc; i++) vs_init(i); vinit = cg_nloc;
    emit_body(d); int total = ntmp;
    leaf = ncalls == 0;
    liveness(total);
    if (interf) for (int i = 0; i < d->np; i++) for (int j = 0; j < d->np; j++) if (i != j) interf[(size_t)i * iw + (j >> 6)] |= 1ULL << (j & 63); /* parameters arrive together */
    int n = 0; for (int v = 0; v < total; v++) { vreg[v] = -1; vmem[v] = -1; if (nread[v]) order_buf[n++] = v; }
    qsort(order_buf, n, sizeof(int), vs_cmp);
    const int *caller = arch == X64 ? X_CALLER : A_CALLER, *callee = arch == X64 ? X_CALLEE : A_CALLEE;
    int ncaller = arch == X64 ? 6 : 13, ncallee = arch == X64 ? 6 : 10, nasg = 0;
    for (int i = 0; i < n; i++) {
        int v = order_buf[i], got = -1, cand[96], nc = 0;
        for (int m = 0; m < nmoves && nc < 16; m++) { int u = mv_a[m] == v ? mv_b[m] : mv_b[m] == v ? mv_a[m] : -1; if (u >= 0 && vreg[u] >= 0) cand[nc++] = vreg[u]; }
        if (!cross[v]) {
            if (v < d->np) { int a = arch == X64 ? X_ARGS[v] : v; for (int k = 0; k < ncaller; k++) if (caller[k] == a) cand[nc++] = a; }
            for (int k = 0; k < ncaller; k++) cand[nc++] = caller[k];
        }
        for (int k = 0; k < nsaved; k++) cand[nc++] = saved[k];
        for (int k = 0; k < ncallee; k++) cand[nc++] = callee[k];
        for (int c = 0; c < nc && got < 0; c++) {
            int r = cand[c], ok = 1;
            if (cross[v]) { ok = 0; for (int k = 0; k < ncallee; k++) ok |= callee[k] == r; } /* a move partner's caller-saved register */
            for (int j = 0; j < nasg && ok; j++) if (vreg[asg[j]] == r && conflict(v, asg[j])) ok = 0;
            if (ok) got = r;
        }
        if (got >= 0) {
            vreg[v] = got; int is_callee = 0; for (int k = 0; k < ncallee; k++) is_callee |= callee[k] == got;
            if (is_callee) { int s = 0; for (int k = 0; k < nsaved; k++) s |= saved[k] == got; if (!s) saved[nsaved++] = got; }
        } else {
            int slot = 0; for (;; slot++) { int ok = 1; for (int j = 0; j < nasg && ok; j++) if (vreg[asg[j]] < 0 && vmem[asg[j]] == slot && conflict(v, asg[j])) ok = 0; if (ok) break; }
            vmem[v] = slot; if (slot >= nmem) nmem = slot + 1;
        }
        asg[nasg++] = v;
    }
    counting = 0; memset(jlong, 0, njmp); do emit_body(d); while (relax); return cpos;
}
