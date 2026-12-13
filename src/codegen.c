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
#define SLOTS_P 0x1000000000UL
#define SLOTS_T 0x1004000000UL
#define TRACE   0x1008000000UL
#define ARENA   0x100C000000UL
#else
#define SLOTS_P 0x10000000UL
#define SLOTS_T 0x14000000UL
#define TRACE   0x20000000UL
#define ARENA   0x24000000UL /* [0] bump pointer, [8] limit; the arena itself is mapped anywhere */
#endif
#define MAXLEN  (1LL << 32)  /* longer arrays trap like arena exhaustion: a resource limit, not a value */
static u8 cb[1 << 22]; static int cpos;
static void e8(u8 b) { cb[cpos++] = b; }
static void e32(u32 w) { memcpy(cb + cpos, &w, 4); cpos += 4; }
static void ei(u32 w) { e32(w); } /* one ARM64 instruction */

#define MAXVS 4096
static int vreg[MAXVS], vmem[MAXVS], nvs, nsaved, nmem, tt, tmax, counting, loopdepth, traced, cur_sym;
static double weight[MAXVS];
static const int X_SAVED[] = { 3, 12, 13, 14, 15 }, X_ARGS[] = { 7, 6, 2, 1, 8, 9 };
static const int A_SAVED[] = { 19, 20, 21, 22, 23, 24, 25, 26, 27, 28 };
#define XA 0
#define XB 1
#define AA 9
#define AB 10
#define AC 11
static int RA(void) { return ARCH == X64 ? XA : AA; }
static int RB(void) { return ARCH == X64 ? XB : AB; }

static int lab_pos[1 << 16], nlab; static struct { int pos, lab, kind; } fix[1 << 16]; static int nfix;
static int newlab(void) { lab_pos[nlab] = -1; return nlab++; }
static void place(int l) { lab_pos[l] = cpos; }

static void use(int vs) { if (counting) weight[vs] += loopdepth > 6 ? 1e6 : (double[]){ 1, 8, 64, 512, 4096, 32768, 262144 }[loopdepth]; }
static int alloc_tmp(void) { int r = tt++; if (tt > tmax) tmax = tt; if (tt >= MAXVS) die("too many temps"); return r; }

/* ---- x86-64 helpers */
static int xmem_disp(int vs) { return -8 * (nsaved + 1 + vmem[vs]); }
static void x_rex(int reg, int rm) { e8(0x48 | ((reg >> 3) << 2) | (rm >> 3)); }
static void x_rr(const u8 *op, int nop, int reg, int rm) { x_rex(reg, rm); for (int i = 0; i < nop; i++) e8(op[i]); e8(0xC0 | ((reg & 7) << 3) | (rm & 7)); }
static void x_rvs(const u8 *op, int nop, int reg, int vs) {
    use(vs);
    if (vreg[vs] >= 0) { x_rr(op, nop, reg, vreg[vs]); return; }
    x_rex(reg, 5); for (int i = 0; i < nop; i++) e8(op[i]);
    int d = xmem_disp(vs);
    if (d >= -128) { e8(0x45 | ((reg & 7) << 3)); e8((u8)d); } else { e8(0x85 | ((reg & 7) << 3)); e32(d); }
}
static void x_movimm(int r, i64 v) {
    if (v >= 0 && v <= 0xffffffffLL) { if (r >= 8) e8(0x41); e8(0xB8 + (r & 7)); e32((u32)v); }
    else if (v >= INT32_MIN && v <= INT32_MAX) { x_rex(0, r); e8(0xC7); e8(0xC0 | (r & 7)); e32((u32)v); }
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
static void a_ldst(int ld, int r, int vs) { use(vs); ei((ld ? 0xF9400000 : 0xF9000000) | (u32)vmem[vs] << 10 | 31 << 5 | r); }

typedef struct { int k; i64 v; } Op; enum { O_IMM, O_VS, O_A };

static void load(int r, Op o) {
    if (o.k == O_A) { if (r != RA()) { if (ARCH == X64) x_rr((u8[]){ 0x89 }, 1, XA, r); else a_mov(r, AA); } return; }
    if (o.k == O_IMM) { if (ARCH == X64) x_movimm(r, o.v); else a_movimm(r, o.v); return; }
    int vs = o.v;
    if (vreg[vs] >= 0) { use(vs); if (vreg[vs] != r) { if (ARCH == X64) x_rr((u8[]){ 0x89 }, 1, vreg[vs], r); else a_mov(r, vreg[vs]); } return; }
    if (ARCH == X64) x_rvs((u8[]){ 0x8B }, 1, r, vs); else a_ldst(1, r, vs);
}
static void store(int vs, int r) {
    if (vreg[vs] >= 0) { use(vs); if (vreg[vs] != r) { if (ARCH == X64) x_rr((u8[]){ 0x89 }, 1, r, vreg[vs]); else a_mov(vreg[vs], r); } return; }
    if (ARCH == X64) x_rvs((u8[]){ 0x89 }, 1, r, vs); else a_ldst(0, r, vs);
}
/* register holding operand o (ARM): its home register, or B after a load */
static int a_reg(Op o, int scratch) { if (o.k == O_VS && vreg[o.v] >= 0) { use(o.v); return vreg[o.v]; } load(scratch, o); return scratch; }

enum { C_EQ, C_NE, C_LT, C_LE, C_GT, C_GE, C_B, C_AE, C_A, C_BE };
static const u8 X_CC[] = { 4, 5, 0xC, 0xE, 0xF, 0xD, 2, 3, 7, 6 }, A_CC[] = { 0, 1, 11, 13, 12, 10, 3, 2, 8, 9 };
static int inv(int c) { static const int I[] = { C_NE, C_EQ, C_GE, C_GT, C_LE, C_LT, C_AE, C_B, C_BE, C_A }; return I[c]; }

/* A = A op b, for + - * band bor bxor */
static void binop(int p, Op b) {
    if (ARCH == X64) {
        static const u8 ext[] = { [P_ADD] = 0, [P_SUB] = 5, [P_BAND] = 4, [P_BOR] = 1, [P_BXOR] = 6 };
        static const u8 opc[] = { [P_ADD] = 0x03, [P_SUB] = 0x2B, [P_BAND] = 0x23, [P_BOR] = 0x0B, [P_BXOR] = 0x33 };
        if (b.k == O_IMM && b.v >= INT32_MIN && b.v <= INT32_MAX) {
            if (p == P_MUL) { x_rr((u8[]){ 0x69 }, 1, XA, XA); e32((u32)b.v); }
            else { x_rex(0, XA); e8(0x81); e8(0xC0 | ext[p] << 3 | XA); e32((u32)b.v); }
            return;
        }
        if (b.k == O_IMM) { load(XB, b); b = (Op){ O_VS, -1 }; }
        if (b.v == -1) { if (p == P_MUL) x_rr((u8[]){ 0x0F, 0xAF }, 2, XA, XB); else x_rr(&opc[p], 1, XA, XB); return; }
        if (p == P_MUL) x_rvs((u8[]){ 0x0F, 0xAF }, 2, XA, b.v); else x_rvs(&opc[p], 1, XA, b.v);
        return;
    }
    if (b.k == O_IMM && (p == P_ADD || p == P_SUB) && b.v > -4096 && b.v < 4096) {
        int sub = (p == P_SUB) ^ (b.v < 0); u64 im = b.v < 0 ? -b.v : b.v;
        ei((sub ? 0xD1000000 : 0x91000000) | (u32)im << 10 | AA << 5 | AA); return;
    }
    int m = a_reg(b, AB);
    static const u32 base[] = { [P_ADD] = 0x8B000000, [P_SUB] = 0xCB000000, [P_BAND] = 0x8A000000, [P_BOR] = 0xAA000000, [P_BXOR] = 0xCA000000 };
    if (p == P_MUL) ei(0x9B007C00 | m << 16 | AA << 5 | AA); else ei(base[p] | m << 16 | AA << 5 | AA);
}
static void cmp(Op b) {
    if (ARCH == X64) {
        if (b.k == O_IMM && b.v >= INT32_MIN && b.v <= INT32_MAX) { x_rex(0, XA); e8(0x81); e8(0xF8 | XA); e32((u32)b.v); return; }
        if (b.k == O_IMM) { load(XB, b); x_rr((u8[]){ 0x3B }, 1, XA, XB); return; }
        x_rvs((u8[]){ 0x3B }, 1, XA, b.v); return;
    }
    if (b.k == O_IMM && b.v >= 0 && b.v < 4096) { ei(0xF100001F | (u32)b.v << 10 | AA << 5); return; }
    int m = a_reg(b, AB); ei(0xEB00001F | m << 16 | AA << 5);
}
static void setcc(int c) {
    if (ARCH == X64) { e8(0x0F); e8(0x90 + X_CC[c]); e8(0xC0); e8(0x0F); e8(0xB6); e8(0xC0); }
    else ei(0x9A9F07E0 | (u32)(A_CC[c] ^ 1) << 12 | AA);
}
static void jmp_fix(int lab, int kind) { fix[nfix].pos = cpos; fix[nfix].lab = lab; fix[nfix].kind = kind; nfix++; }
static void jcc(int c, int lab) {
    if (ARCH == X64) { e8(0x0F); e8(0x80 + X_CC[c]); jmp_fix(lab, 0); e32(0); }
    else { jmp_fix(lab, 1); ei(0x54000000 | A_CC[c]); }
}
static void jmp(int lab) { if (ARCH == X64) { e8(0xE9); jmp_fix(lab, 0); e32(0); } else { jmp_fix(lab, 2); ei(0x14000000); } }
static void jz(int lab, int nz) { /* jump if A == 0 (nz: if A != 0) */
    if (ARCH == X64) { x_rr((u8[]){ 0x85 }, 1, XA, XA); jcc(nz ? C_NE : C_EQ, lab); }
    else { jmp_fix(lab, 1); ei((nz ? 0xB5000000 : 0xB4000000) | AA); }
}
static void resolve_fixups(void) {
    for (int i = 0; i < nfix; i++) {
        int t = lab_pos[fix[i].lab], p = fix[i].pos; if (t < 0) die("unplaced label");
        if (fix[i].kind == 0) { int32_t rel = t - (p + 4); memcpy(cb + p, &rel, 4); }
        else { u32 w; memcpy(&w, cb + p, 4); int32_t off = (t - p) / 4;
            if (fix[i].kind == 1) w |= ((u32)off & 0x7ffff) << 5;
            else if (fix[i].kind == 3) { int32_t b = t - p; w |= ((u32)b & 3) << 29 | ((u32)(b >> 2) & 0x7ffff) << 5; } /* adr */
            else w |= (u32)off & 0x3ffffff; memcpy(cb + p, &w, 4); }
    }
}
static void divmod(int ismod) { /* A = A / B or A % B, ARM64 semantics */
    if (ARCH == A64) {
        if (!ismod) ei(0x9AC00C00 | AB << 16 | AA << 5 | AA);
        else { ei(0x9AC00C00 | AB << 16 | AA << 5 | AC); ei(0x9B008000 | AB << 16 | AA << 10 | AC << 5 | AA); }
        return;
    }
    int lz = newlab(), lm1 = newlab(), ld = newlab();
    x_rr((u8[]){ 0x85 }, 1, XB, XB); jcc(C_EQ, lz);
    x_rex(0, XB); e8(0x83); e8(0xF8 | XB); e8(0xFF); jcc(C_EQ, lm1);    /* cmp rcx, -1 */
    e8(0x48); e8(0x99); x_rex(0, XB); e8(0xF7); e8(0xF8 | XB);          /* cqo; idiv rcx */
    if (ismod) x_rr((u8[]){ 0x89 }, 1, 2, XA);                         /* mov rax, rdx */
    jmp(ld); place(lm1);
    if (ismod) { e8(0x31); e8(0xC0); } else { x_rex(0, XA); e8(0xF7); e8(0xD8); } /* xor eax,eax | neg rax */
    jmp(ld); place(lz); if (!ismod) { e8(0x31); e8(0xC0); } place(ld);
}

/* ---- memory: values are immutable blocks [len][elements]; A, B, C are scratch (rax rcx rdx | x9 x10 x11) */
static int RC(void) { return ARCH == X64 ? 2 : AC; }
/* x86 [base + idx*scale + disp] operand; idx < 0 for none */
static void x_mem(const u8 *op, int nop, int reg, int base, int idx, int sc, int disp) {
    e8(0x48 | ((reg >> 3) << 2) | (idx >= 0 ? (idx >> 3) << 1 : 0) | (base >> 3)); for (int i = 0; i < nop; i++) e8(op[i]);
    int md = disp == 0 && (base & 7) != 5 ? 0 : disp >= -128 && disp < 128 ? 1 : 2;
    if (idx >= 0 || (base & 7) == 4) { e8(md << 6 | (reg & 7) << 3 | 4); e8((idx >= 0 ? sc << 6 | (idx & 7) << 3 : 4 << 3) | (base & 7)); }
    else e8(md << 6 | (reg & 7) << 3 | (base & 7));
    if (md == 1) e8((u8)disp); else if (md == 2) e32(disp);
}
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

/* ---- expressions */
static Op gen(Node *e, int wantA);
static Op finish(int wantA) { if (wantA) return (Op){ O_A, 0 }; int r = alloc_tmp(); store(r, RA()); return (Op){ O_VS, r }; }
static int simple(Node *e) { return e->k == K_INT || e->k == K_LOC; }
static Op opnd_of(Node *e) { if (e->k == K_INT) return (Op){ O_IMM, e->v }; return (Op){ O_VS, e->a }; }
static int is_cmp(Node *e) { return e->k == K_PRIM && e->op >= P_EQ && e->op <= P_GE; }
static void jump_false(Node *c, int lab);
static void jump_true(Node *c, int lab) {
    if (is_cmp(c)) { int m = tt; Op a = gen(c->kid[0], simple(c->kid[1])), b = gen(c->kid[1], 0); load(RA(), a); cmp(b); tt = m; jcc(c->op - P_EQ, lab); return; }
    if (c->k == K_OR) { jump_true(c->kid[0], lab); jump_true(c->kid[1], lab); return; }
    if (c->k == K_PRIM && c->op == P_NOT) { jump_false(c->kid[0], lab); return; }
    int m = tt; load(RA(), gen(c, 1)); tt = m; jz(lab, 1);
}
static void jump_false(Node *c, int lab) {
    if (is_cmp(c)) { int m = tt; Op a = gen(c->kid[0], simple(c->kid[1])), b = gen(c->kid[1], 0); load(RA(), a); cmp(b); tt = m; jcc(inv(c->op - P_EQ), lab); return; }
    if (c->k == K_AND) { jump_false(c->kid[0], lab); jump_false(c->kid[1], lab); return; }
    if (c->k == K_PRIM && c->op == P_NOT) { jump_true(c->kid[0], lab); return; }
    int m = tt; load(RA(), gen(c, 1)); tt = m; jz(lab, 0);
}
static Op gen(Node *e, int wantA) {
    int m = tt;
    switch (e->k) {
    case K_INT: case K_LOC: return opnd_of(e);
    case K_PRIM: {
        int p = e->op;
        if (p == P_NEG || p == P_NOT) {
            load(RA(), gen(e->kid[0], 1)); tt = m;
            if (p == P_NEG) { if (ARCH == X64) { x_rex(0, XA); e8(0xF7); e8(0xD8); } else ei(0xCB0003E0 | AA << 16 | AA); }
            else { cmp((Op){ O_IMM, 0 }); setcc(C_EQ); }
            return finish(wantA);
        }
        Op a = gen(e->kid[0], simple(e->kid[1])), b = gen(e->kid[1], 0);
        load(RA(), a);
        if (p <= P_MUL || (p >= P_BAND && p <= P_BXOR)) binop(p, b);
        else if (p >= P_EQ) { cmp(b); setcc(p - P_EQ); }
        else {
            load(RB(), b);
            if (p == P_DIV || p == P_MOD) divmod(p == P_MOD);
            else if (p == P_SHL || p == P_SHR) {
                if (ARCH == X64) { x_rex(0, XA); e8(0xD3); e8(0xC0 | (p == P_SHL ? 4 : 7) << 3 | XA); }
                else ei((p == P_SHL ? 0x9AC02000 : 0x9AC02800) | AB << 16 | AA << 5 | AA);
            } else { /* min / max */
                if (ARCH == X64) { x_rr((u8[]){ 0x3B }, 1, XA, XB); x_rr((u8[]){ 0x0F, (u8)(p == P_MIN ? 0x4F : 0x4C) }, 2, XA, XB); }
                else { ei(0xEB00001F | AB << 16 | AA << 5); ei(0x9A800000 | AB << 16 | (u32)A_CC[p == P_MIN ? C_LT : C_GT] << 12 | AA << 5 | AA); }
            }
        }
        tt = m; return finish(wantA);
    }
    case K_IF: {
        int r = wantA ? -1 : alloc_tmp(), le = newlab(), lend = newlab(), base = tt;
        jump_false(e->kid[0], le);
        load(RA(), gen(e->kid[1], 1)); tt = base; jmp(lend);
        place(le); load(RA(), gen(e->kid[2], 1)); tt = base; place(lend);
        if (r < 0) return (Op){ O_A, 0 };
        store(r, RA()); return (Op){ O_VS, r };
    }
    case K_AND: case K_OR: {
        int lf = newlab(), lend = newlab();
        if (e->k == K_AND) jump_false(e, lf); else jump_true(e, lf);
        load(RA(), (Op){ O_IMM, e->k == K_AND }); jmp(lend); place(lf); load(RA(), (Op){ O_IMM, e->k != K_AND }); place(lend);
        tt = m; return finish(wantA);
    }
    case K_LET:
        load(RA(), gen(e->kid[0], 1)); tt = m; store(e->a, RA());
        return gen(e->kid[1], wantA);
    case K_FOR: {
        int iv = e->a, acc = (int)e->v;
        load(RA(), gen(e->kid[0], 1)); tt = m; store(iv, RA());
        Op hi = gen(e->kid[1], 1); int h;
        if (hi.k == O_IMM) h = -1; else { load(RA(), hi); tt = m; h = alloc_tmp(); store(h, RA()); }
        int base = tt; load(RA(), gen(e->kid[2], 1)); tt = base; store(acc, RA());
        Op hop = h < 0 ? hi : (Op){ O_VS, h };
        int ltop = newlab(), ldone = newlab(), lbody = newlab();
        loopdepth++;
        if (!e->kid[3]) jmp(ltop); else place(ltop);
        if (e->kid[3]) { load(RA(), (Op){ O_VS, iv }); cmp(hop); jcc(C_GE, ldone); jump_false(e->kid[3], ldone); }
        place(lbody);
        load(RA(), gen(e->kid[4], 1)); tt = base; store(acc, RA());
        load(RA(), (Op){ O_VS, iv }); binop(P_ADD, (Op){ O_IMM, 1 }); store(iv, RA());
        if (e->kid[3]) jmp(ltop);
        else { place(ltop); load(RA(), (Op){ O_VS, iv }); cmp(hop); jcc(C_LT, lbody); }
        loopdepth--; place(ldone);
        tt = m; return (Op){ O_VS, acc };
    }
    case K_CALL: {
        Op args[6]; for (int i = 0; i < e->n; i++) args[i] = gen(e->kid[i], i == e->n - 1);
        u64 slot = (traced ? SLOTS_T : SLOTS_P) + 8ULL * e->a;
        if (ARCH == X64) {
            for (int i = 0; i < e->n; i++) load(X_ARGS[i], args[i]);
            e8(0xFF); e8(0x14); e8(0x25); e32((u32)slot);
        } else {
            for (int i = 0; i < e->n; i++) load(i, args[i]);
            a_movimm(16, slot);
            ei(0xF9400000 | 16 << 5 | 16); ei(0xD63F0000 | 16 << 5); a_mov(AA, 0);
        }
        tt = m; return finish(wantA);
    }
    case K_NEW: { /* [nfields][fields] */
        Op v[256]; if (e->n > 256) die("too many fields");
        for (int i = 0; i < e->n; i++) { v[i] = gen(e->kid[i], 0); if (v[i].k == O_A) die("internal: field in A"); }
        int ltrap = newlab(), lend = newlab();
        load(RA(), (Op){ O_IMM, 8 + 8LL * e->n }); ld_abs(RC(), ARENA); r_add(RA(), RC()); ld_abs(RB(), ARENA + 8); r_cmp(RA(), RB()); jcc(C_A, ltrap); st_abs(ARENA, RA());
        load(RA(), (Op){ O_IMM, e->n }); st_word(RC(), 0, RA());
        for (int i = 0; i < e->n; i++) { load(RA(), v[i]); st_word(RC(), 8 + 8 * i, RA()); }
        jmp(lend); place(ltrap); trap(); place(lend);
        if (ARCH == X64) x_rr((u8[]){ 0x89 }, 1, 2, XA); else a_mov(AA, AC);
        tt = m; return finish(wantA);
    }
    case K_FIELD: load(RA(), gen(e->kid[0], 1)); ld_word(RA(), RA(), 8 + 8 * e->ix); tt = m; return finish(wantA);
    case K_STR: { /* immutable, so the block lives in the code itself: jump over it, take its address */
        int ldata = newlab(), lover = newlab(); jmp(lover);
        if (ARCH == A64) while (cpos & 3) e8(0); else while (cpos & 7) e8(0x90);
        place(ldata); memcpy(cb + cpos, &e->v, 8); cpos += 8; memcpy(cb + cpos, e->str, e->v); cpos += e->v;
        if (ARCH == A64) while (cpos & 3) e8(0);
        place(lover);
        if (ARCH == X64) { e8(0x48); e8(0x8D); e8(0x05); jmp_fix(ldata, 0); e32(0); } else { jmp_fix(ldata, 3); ei(0x10000000 | AA); }
        return finish(wantA);
    }
    case K_LEN: load(RA(), gen(e->kid[0], 1)); ld_word(RA(), RA(), 0); tt = m; return finish(wantA);
    case K_GET: case K_BGET: { /* (get a i d): element i, or d when i is outside [0, len) (one unsigned compare) */
        Op pa = gen(e->kid[0], 0), pi = gen(e->kid[1], 1); int ld = newlab(), lend = newlab(), r = wantA ? -1 : alloc_tmp(), base = tt;
        load(RA(), pi); load(RB(), pa); ld_word(RC(), RB(), 0); r_cmp(RA(), RC()); jcc(C_AE, ld);
        ld_elem(RA(), RB(), RA(), e->k == K_BGET); tt = base; jmp(lend);
        place(ld); load(RA(), gen(e->kid[2], 1)); tt = base; place(lend);
        if (r < 0) { tt = m; return (Op){ O_A, 0 }; }
        store(r, RA()); return (Op){ O_VS, r };
    }
    case K_ARR: case K_BYTES: { /* bump-allocate [len][elems], then fill: element i = body */
        int byte = e->k == K_BYTES, iv = e->a, ltrap = newlab(), lok = newlab(), lend = newlab(), ltop = newlab(), lbody = newlab();
        load(RA(), gen(e->kid[0], 1)); tt = m;
        int p = alloc_tmp(), h = alloc_tmp(), base = tt; /* p first: it outlives h as the result */
        cmp((Op){ O_IMM, 0 }); jcc(C_GE, lok); load(RA(), (Op){ O_IMM, 0 }); place(lok);
        load(RB(), (Op){ O_IMM, MAXLEN }); r_cmp(RA(), RB()); jcc(C_GT, ltrap);
        store(h, RA());
        if (byte) { binop(P_ADD, (Op){ O_IMM, 15 }); binop(P_BAND, (Op){ O_IMM, ~7LL }); }
        else { load(RB(), (Op){ O_IMM, 3 }); if (ARCH == X64) { x_rex(0, XA); e8(0xD3); e8(0xE0 | XA); } else ei(0x9AC02000 | AB << 16 | AA << 5 | AA); binop(P_ADD, (Op){ O_IMM, 8 }); }
        ld_abs(RC(), ARENA); r_add(RA(), RC()); ld_abs(RB(), ARENA + 8); r_cmp(RA(), RB()); jcc(C_A, ltrap); st_abs(ARENA, RA());
        store(p, RC()); load(RA(), (Op){ O_VS, h }); st_word(RC(), 0, RA());
        load(RA(), (Op){ O_IMM, 0 }); store(iv, RA()); jmp(ltop);
        loopdepth++; place(lbody);
        load(RA(), gen(e->kid[1], 1)); tt = base; load(RB(), (Op){ O_VS, p }); load(RC(), (Op){ O_VS, iv }); st_elem(RB(), RC(), RA(), byte);
        load(RA(), (Op){ O_VS, iv }); binop(P_ADD, (Op){ O_IMM, 1 }); store(iv, RA());
        place(ltop); load(RA(), (Op){ O_VS, iv }); cmp((Op){ O_VS, h }); jcc(C_LT, lbody); loopdepth--;
        jmp(lend); place(ltrap); trap(); place(lend);
        if (wantA) { load(RA(), (Op){ O_VS, p }); tt = m; return (Op){ O_A, 0 }; }
        tt = p + 1; return (Op){ O_VS, p };
    }
    }
    die("bad node"); return (Op){ 0 };
}

static int vs_cmp(const void *x, const void *y) { double a = weight[*(int *)x], b = weight[*(int *)y]; return a < b ? 1 : a > b ? -1 : *(int *)x - *(int *)y; }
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
static void emit_body(Def *d) {
    cpos = 0; nlab = 0; nfix = 0; tt = d->nloc; tmax = tt; loopdepth = 0;
    int nr = ARCH == X64 ? 5 : 10, k = nsaved;
    if (ARCH == X64) {
        e8(0x55); e8(0x48); e8(0x89); e8(0xE5);
        for (int i = 0; i < k; i++) { int r = X_SAVED[i]; if (r >= 8) e8(0x41); e8(0x50 + (r & 7)); }
        int S = 8 * nmem + (((k + nmem) & 1) ? 8 : 0);
        if (S) { x_rex(0, 4); e8(0x81); e8(0xEC); e32(S); }
        if (traced) trace_marks(d);
        for (int i = 0; i < d->np; i++) store(i, X_ARGS[i]);
    } else {
        int F = (8 * nmem + 8 * k + 16 + 15) & ~15; if (F > 4095) die("frame too large");
        ei(0xD10003FF | (u32)F << 10);
        ei(0xF9000000 | (u32)((F - 16) / 8) << 10 | 31 << 5 | 29); ei(0xF9000000 | (u32)((F - 8) / 8) << 10 | 31 << 5 | 30);
        ei(0x91000000 | (u32)(F - 16) << 10 | 31 << 5 | 29);
        for (int i = 0; i < k; i++) ei(0xF9000000 | (u32)(nmem + i) << 10 | 31 << 5 | A_SAVED[i]);
        if (traced) trace_marks(d);
        for (int i = 0; i < d->np; i++) store(i, i);
    }
    (void)nr;
    load(RA(), gen(d->body, 1));
    if (ARCH == X64) {
        if (k) { e8(0x48); e8(0x8D); e8(0x65); e8((u8)(-8 * k)); }
        for (int i = k - 1; i >= 0; i--) { int r = X_SAVED[i]; if (r >= 8) e8(0x41); e8(0x58 + (r & 7)); }
        e8(0x5D); e8(0xC3);
    } else {
        int F = (8 * nmem + 8 * k + 16 + 15) & ~15;
        a_mov(0, AA);
        for (int i = 0; i < k; i++) ei(0xF9400000 | (u32)(nmem + i) << 10 | 31 << 5 | A_SAVED[i]);
        ei(0xF9400000 | (u32)((F - 16) / 8) << 10 | 31 << 5 | 29); ei(0xF9400000 | (u32)((F - 8) / 8) << 10 | 31 << 5 | 30);
        ei(0x910003FF | (u32)F << 10); ei(0xD65F03C0);
    }
    resolve_fixups();
}
/* two passes: count weighted uses with everything in memory, then give the
 * heaviest slots registers and emit for real */
static int codegen(Def *d, int arch, int trc) {
    ARCH = arch; traced = trc; cur_sym = d->sym;
    counting = 1; nsaved = 0; nvs = MAXVS; for (int i = 0; i < MAXVS; i++) { vreg[i] = -1; vmem[i] = i; weight[i] = 0; }
    emit_body(d); int total = tmax;
    int order[MAXVS]; for (int i = 0; i < total; i++) order[i] = i; qsort(order, total, sizeof(int), vs_cmp);
    int nr = arch == X64 ? 5 : 10; nsaved = 0; nmem = 0;
    for (int i = 0; i < total; i++) { int vs = order[i];
        if (nsaved < nr && weight[vs] > 0) vreg[vs] = (arch == X64 ? X_SAVED : A_SAVED)[nsaved++]; else { vreg[vs] = -1; vmem[vs] = nmem++; } }
    counting = 0; emit_body(d); return cpos;
}

