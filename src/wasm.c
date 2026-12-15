/* ------------------------------------------------------------ WebAssembly: a third back end, for browsers
 * `pure wasm FILES -o OUT.wasm ROOT...` writes one module holding the static call closure of the roots, each
 * exported under its own name with i64 parameters and result (BigInt in JS).  The module has no imports, so
 * it runs in any engine with the Wasm MVP plus bulk memory (docs/frontend-wasm.md, Compatibility).
 * Values are the same 64-bit words as on the native targets: an int, or the address of a block in linear
 * memory, laid out exactly as natively ([len][elements], records [n][fields], sums [n][tag][fields]).  wasm32
 * addresses fit an i64 zero-extended, and are wrapped to i32 at each load and store.  String literals live in
 * the data segment; the per-call arena is the rest of memory, bump-allocated by `pure_alloc`, reset by
 * `pure_reset`, grown a page at a time, trapping past 4 GB (the native arena traps at 16 GB: both are
 * resource limits, never values).
 * The meaning is the native one, so a module can be checked against the machine code: `pure wasm-check FILES`
 * runs every test of FILES in both and compares the results word for word (it needs node on PATH).  What
 * differs is spelled out at each spot: Wasm's i64.div_s traps on 0 and on MIN/-1 and i64.rem_s on 0, so
 * division is guarded to give ARM64's x/0 = 0, x%0 = x, MIN/-1 = MIN; shift counts are already mod 64.
 * Codegen of a definition reads only its own body, like the native back ends (calls name the callee's
 * function index; hot reload will put them behind a funcref table, as the slot table is natively). */
enum { W_UNREACH = 0x00, W_BLOCK = 0x02, W_LOOP = 0x03, W_IF = 0x04, W_ELSE = 0x05, W_END = 0x0B, W_BR = 0x0C, W_BRIF = 0x0D, W_RET = 0x0F,
       W_CALL = 0x10, W_DROP = 0x1A, W_SELECT = 0x1B, W_LGET = 0x20, W_LSET = 0x21, W_LTEE = 0x22, W_GGET = 0x23, W_GSET = 0x24,
       W_LD = 0x29, W_LD8U = 0x31, W_ST = 0x37, W_ST8 = 0x3C, W_MSIZE = 0x3F, W_MGROW = 0x40, W_I32C = 0x41, W_I64C = 0x42,
       W_I32EQZ = 0x45, W_I32EQ = 0x46, W_I32LTS = 0x48, W_EQZ = 0x50, W_EQ = 0x51, W_NE = 0x52, W_LTS = 0x53, W_LTU = 0x54, W_GTS = 0x55, W_GTU = 0x56,
       W_LES = 0x57, W_LEU = 0x58, W_GES = 0x59, W_GEU = 0x5A, W_I32ADD = 0x6A, W_ADD = 0x7C, W_SUB = 0x7D, W_MUL = 0x7E, W_DIVS = 0x7F,
       W_REMS = 0x81, W_AND = 0x83, W_OR = 0x84, W_XOR = 0x85, W_SHL = 0x86, W_SHRS = 0x87, W_SHRU = 0x88, W_WRAP = 0xA7, W_EXTS = 0xAC, W_EXTU = 0xAD };
#define WT_I64 0x7E
#define WT_I32 0x7F
#define WT_NONE 0x40
static Buf wb; static int w_nloc, w_ntmp, w_inloop; /* w_inloop: inside a loop body, where speed beats size */ /* the function being emitted: its body and locals (i64 all) */
static void wbyte(Buf *b, u8 x) { bput(b, &x, 1); }
static void wuleb(Buf *b, u64 v) { do { u8 c = v & 0x7f; v >>= 7; if (v) c |= 0x80; wbyte(b, c); } while (v); }
static void wsleb(Buf *b, i64 v) { for (;;) { u8 c = v & 0x7f; v >>= 7; if ((v == 0 && !(c & 0x40)) || (v == -1 && (c & 0x40))) { wbyte(b, c); return; } wbyte(b, c | 0x80); } }
static void wo(u8 op) { wbyte(&wb, op); }
static u8 w_hused[64]; /* helpers a body calls: the others are emitted as `unreachable` */
static void wi(u8 op, u64 imm) { wo(op); wuleb(&wb, imm); if (op == 0x10 && imm < 64) w_hused[imm] = 1; }
static void wc(i64 v) { wo(W_I64C); wsleb(&wb, v); }
static void wc32(int v) { wo(W_I32C); wsleb(&wb, v); }
static void wmem(u8 op, int align, u32 off) { wo(op); wuleb(&wb, align); wuleb(&wb, off); } /* address (i32) already on the stack */
static void wfc(int sub) { wo(0xFC); wuleb(&wb, sub); if (sub == 10) { wo(0); wo(0); } else wo(0); } /* memory.copy dst src n / memory.fill dst v n (i32 operands) */
static int wtmp(void) { return w_nloc + w_ntmp++; }
/* local.set x right before local.get x is local.tee x: no branch can land between two instructions in a row */
static size_t w_setpos, w_setend; static int w_setidx;
static void wget(int l) { if (wb.n && wb.n == w_setend && w_setidx == l) { wb.p[w_setpos] = 0x22; w_setend = 0; return; } wi(W_LGET, l); }
static void wset(int l) { w_setpos = wb.n; wi(W_LSET, l); w_setend = wb.n; w_setidx = l; } static void wtee(int l) { wi(W_LTEE, l); }
static void waddr(int l) { wget(l); wo(W_WRAP); } /* a block's address as the i32 every load and store takes */

/* helper functions: fixed indices before the definitions; each takes and returns i64s */
/* The float primitives from f+ to bits->f (DB_FADD..DB_BITSF, in that order) are helpers WH_F0.. : a float is its
 * IEEE bits in the i64, reinterpreted at each operation, as natively (src/db.c). */
enum { WH_ALLOC, WH_RESET, WH_SAME, WH_ACOPY, WH_BCOPY, WH_SETI, WH_BSETI, WH_SET, WH_BSET, WH_FNIL, WH_FLINK, WH_FJOIN, WH_ORDI, WH_ORDB, WH_GET, WH_BGET, WH_NEWA, WH_NEWB, WH_REC, WH_RUNA, WH_RUNB, WH_F0,
       WH_N = WH_F0 + DB_BITSF - DB_FADD + 1 };
static const int wh_np0[WH_F0] = { 1, 0, 2, 1, 1, 3, 3, 3, 3, 0, 2, 1, 1, 1, 3, 3, 1, 1, 1, 6, 6 };
static int wh_np(int h) { int p = DB_FADD + h - WH_F0; return h < WH_F0 ? wh_np0[h] : p <= DB_FMAX || (p >= DB_FLT && p <= DB_FEQ) ? 2 : 1; }
static int wh_of_native(int p) {
    switch (p) { case DB_SAME: return WH_SAME; case DB_ACOPY: return WH_ACOPY; case DB_BCOPY: return WH_BCOPY; case DB_SETI: return WH_SETI; case DB_BSETI: return WH_BSETI;
    case DB_SET: return WH_SET; case DB_BSET: return WH_BSET; case DB_FNIL: return WH_FNIL; case DB_FLINK: return WH_FLINK; case DB_FJOIN: return WH_FJOIN;
    case DB_ORDI: return WH_ORDI; case DB_ORDB: return WH_ORDB; }
    if (p >= DB_FADD && p <= DB_BITSF) return WH_F0 + p - DB_FADD;
    return -1;
}
/* globals: 0 the bump pointer, 1 the arena's base (pure_reset returns the bump there) */
static void w_alloc_call(void) { wi(W_CALL, WH_ALLOC); }
static void w_copy_bytes(int dst, int doff, int src, int soff, int n) { /* memory.copy(dst+doff, src+soff, n): all locals */
    waddr(dst); if (doff) { wc32(doff); wo(W_I32ADD); } waddr(src); if (soff) { wc32(soff); wo(W_I32ADD); } waddr(n); wfc(10);
}
/* f64 opcodes; floats travel as i64 bits */
enum { WF_EQ = 0x61, WF_LT = 0x63, WF_LE = 0x65, WF_ABS = 0x99, WF_NEG = 0x9A, WF_CEIL = 0x9B, WF_FLOOR = 0x9C, WF_TRUNC = 0x9D, WF_SQRT = 0x9F,
       WF_ADD = 0xA0, WF_SUB = 0xA1, WF_MUL = 0xA2, WF_DIV = 0xA3, WF_COPYSIGN = 0xA6, W_TRUNCF = 0xB0, WF_CONV = 0xB9, W_FBITS = 0xBD, WF_OFBITS = 0xBF };
static void wf(int l) { wget(l); wo(WF_OFBITS); } /* local l as an f64 */
static void w_float(int p) {
    /* Every float result leaves as the canonical quiet NaN 0x7FF8000000000000 when it is a NaN, natively too (df in
     * src/db.c): IEEE fixes a NaN's existence, not its sign or payload, and x86-64, ARM64 and Wasm engines choose
     * differently (0/0 is 0xFFF8... on x86-64, 0x7FF8... on ARM64), so without this f->bits would tell the machines apart. */
    int a = 0, b = 1, r = wtmp(), t = wtmp();
    switch (p) {
    case DB_FADD: case DB_FSUB: case DB_FMUL: case DB_FDIV: { static const u8 O[] = { WF_ADD, WF_SUB, WF_MUL, WF_DIV }; wf(a); wf(b); wo(O[p - DB_FADD]); break; }
    case DB_FMIN: case DB_FMAX: /* IEEE minNum/maxNum: a NaN operand is ignored; else a < b ? a : b (so (fmin -0.0 0.0) is b), as flt_min */
        wf(a); wf(a); wo(WF_EQ); wo(W_I32EQZ); wo(W_IF); wo(WT_I64); wget(b);
        wo(W_ELSE); wf(b); wf(b); wo(WF_EQ); wo(W_I32EQZ); wo(W_IF); wo(WT_I64); wget(a);
        wo(W_ELSE); wget(a); wget(b); if (p == DB_FMIN) { wf(a); wf(b); } else { wf(b); wf(a); } wo(WF_LT); wo(W_SELECT); wo(W_END); wo(W_END);
        wo(WF_OFBITS); break;
    case DB_FNEG: case DB_FABS: case DB_FSQRT: case DB_FFLOOR: case DB_FCEIL: case DB_FTRUNC: {
        static const u8 O[] = { WF_NEG, WF_ABS, WF_SQRT, WF_FLOOR, WF_CEIL, WF_TRUNC }; wf(a); wo(O[p - DB_FNEG]); break; }
    case DB_FROUND: /* C's round: half away from zero.  t = trunc a; a - t is exact, so |a - t| >= 0.5 decides (no a + 0.5 double rounding) */
        wf(a); wo(WF_TRUNC); wo(W_FBITS); wset(t);
        wf(t); wc(0x3FF0000000000000LL); wo(WF_OFBITS); wf(a); wo(WF_COPYSIGN); wo(WF_ADD); wf(t);
        wc(0x3FE0000000000000LL); wo(WF_OFBITS); wf(a); wf(t); wo(WF_SUB); wo(WF_ABS); wo(WF_LE); wo(W_SELECT); break;
    case DB_FLT: case DB_FLE: case DB_FEQ: { static const u8 O[] = { WF_LT, WF_LE, WF_EQ }; wf(a); wf(b); wo(O[p - DB_FLT]); wo(W_EXTU); return; }
    case DB_FNAN: wf(a); wf(a); wo(WF_EQ); wo(W_I32EQZ); wo(W_EXTU); return;
    case DB_ITOF: wget(a); wo(WF_CONV); break;
    case DB_FTOI: /* toward zero, saturating, NaN 0 (MVP's i64.trunc_f64_s traps outside the range) */
        wf(a); wf(a); wo(WF_EQ); wo(W_I32EQZ); wo(W_IF); wo(WT_I64); wc(0);
        wo(W_ELSE); wf(a); wc(0x43E0000000000000LL); wo(WF_OFBITS); wo(0x66 /* f64.ge */); wo(W_IF); wo(WT_I64); wc(INT64_MAX);
        wo(W_ELSE); wf(a); wc((i64)0xC3E0000000000000ULL); wo(WF_OFBITS); wo(WF_LE); wo(W_IF); wo(WT_I64); wc(INT64_MIN);
        wo(W_ELSE); wf(a); wo(W_TRUNCF); wo(W_END); wo(W_END); wo(W_END); return;
    case DB_FBITS: case DB_BITSF: wget(a); return; /* the bits as they are: no operation, so no canonical NaN */
    }
    wo(W_FBITS); wset(r); /* canonical NaN */
    wc(0x7FF8000000000000LL); wget(r); wget(r); wc(INT64_MAX); wo(W_AND); wc(0x7FF0000000000000LL); wo(W_GTU); wo(W_SELECT);
}
static void wh_body(int h) {
    int a = 0, b = 1, c = 2;
    switch (h) {
    case WH_ALLOC: { /* p = bump; bump += n (a multiple of 8); grow when it passes the memory; trap past 4 GB */
        int p = wtmp(), nb = wtmp();
        wo(W_GGET); wuleb(&wb, 0); wtee(p); wget(a); wo(W_ADD); wtee(nb);
        wc(1LL << 32); wo(W_GTU); wo(W_IF); wo(WT_NONE); wo(W_UNREACH); wo(W_END);
        wget(nb); wo(W_MSIZE); wo(0); wo(W_EXTU); wc(16); wo(W_SHL); wo(W_GTU);
        wo(W_IF); wo(WT_NONE);
          wget(nb); wo(W_MSIZE); wo(0); wo(W_EXTU); wc(16); wo(W_SHL); wo(W_SUB); wc(65535); wo(W_ADD); wc(16); wo(W_SHRU); wo(W_WRAP);
          wo(W_MGROW); wo(0); wc32(-1); wo(W_I32EQ); wo(W_IF); wo(WT_NONE); wo(W_UNREACH); wo(W_END);
        wo(W_END);
        wget(nb); wo(W_GSET); wuleb(&wb, 0); wget(p); break; }
    case WH_RESET: wo(W_GGET); wuleb(&wb, 5); wo(W_GSET); wuleb(&wb, 0); wc(0); break; /* after the state, which lives at the arena's base */
    case WH_SAME: { /* lengths equal and every byte equal */
        int i = wtmp(), n = wtmp(), r = wtmp();
        waddr(a); wmem(W_LD, 3, 0); wtee(n); waddr(b); wmem(W_LD, 3, 0); wo(W_EQ); wo(W_EXTU); wset(r);
        wc(0); wset(i);
        wo(W_BLOCK); wo(WT_NONE); wo(W_LOOP); wo(WT_NONE);
          wget(r); wo(W_EQZ); wget(i); wget(n); wo(W_GEU); wo(0x72 /* i32.or */); wi(W_BRIF, 1);
          wget(a); wget(i); wo(W_ADD); wo(W_WRAP); wmem(W_LD8U, 0, 8); wget(b); wget(i); wo(W_ADD); wo(W_WRAP); wmem(W_LD8U, 0, 8); wo(W_EQ); wo(W_EXTU); wset(r);
          wget(i); wc(1); wo(W_ADD); wset(i); wi(W_BR, 0);
        wo(W_END); wo(W_END); wget(r); break; }
    case WH_ACOPY: case WH_BCOPY: { /* a fresh block with the same length and elements */
        int n = wtmp(), p = wtmp(), m = wtmp(); waddr(a); wmem(W_LD, 3, 0); wset(n);
        if (h == WH_ACOPY) { wget(n); wc(3); wo(W_SHL); wset(m); wget(m); wc(8); wo(W_ADD); }
        else { wget(n); wset(m); wget(n); wc(15); wo(W_ADD); wc(~7LL); wo(W_AND); }
        w_alloc_call(); wset(p); waddr(p); wget(n); wmem(W_ST, 3, 0);
        w_copy_bytes(p, 8, a, 8, m); wget(p); break; }
    case WH_SETI: case WH_BSETI: /* element b becomes c when b is in [0, len) (one unsigned compare) */
        wget(b); waddr(a); wmem(W_LD, 3, 0); wo(W_LTU); wo(W_IF); wo(WT_NONE);
          if (h == WH_SETI) { wget(a); wget(b); wc(3); wo(W_SHL); wo(W_ADD); wo(W_WRAP); wget(c); wmem(W_ST, 3, 8); }
          else { wget(a); wget(b); wo(W_ADD); wo(W_WRAP); wget(c); wmem(W_ST8, 0, 8); }
        wo(W_END); wget(a); break;
    case WH_SET: case WH_BSET: wget(a); wi(W_CALL, h == WH_SET ? WH_ACOPY : WH_BCOPY); wget(b); wget(c); wi(W_CALL, h == WH_SET ? WH_SETI : WH_BSETI); break;
    case WH_RUNA: case WH_RUNB: { /* elements [lo, hi) of p (params 0-2) are s's from `from` on (3, 4), or d (5) past s's
         * ends: one memory.copy when the whole run is inside s (w_fill's run, shared so each comprehension calls it) */
        int sh = h == WH_RUNA ? 3 : 0, P = 0, lo = 1, hi = 2, S = 3, from = 4, d = 5, i = wtmp(), k = wtmp();
        wget(from); wc(0); wo(W_GES); wget(from); waddr(S); wmem(W_LD, 3, 0); wget(hi); wget(lo); wo(W_SUB); wo(W_SUB); wo(W_LES); wo(0x71);
        wo(W_IF); wo(WT_NONE);
          wget(P); wget(lo); if (sh) { wc(sh); wo(W_SHL); } wo(W_ADD); wo(W_WRAP); wc32(8); wo(W_I32ADD);
          wget(S); wget(from); if (sh) { wc(sh); wo(W_SHL); } wo(W_ADD); wo(W_WRAP); wc32(8); wo(W_I32ADD);
          wget(hi); wget(lo); wo(W_SUB); if (sh) { wc(sh); wo(W_SHL); } wo(W_WRAP); wfc(10);
        wo(W_ELSE);
          wget(lo); wset(i);
          wo(W_BLOCK); wo(WT_NONE); wo(W_LOOP); wo(WT_NONE);
            wget(i); wget(hi); wo(W_GES); wi(W_BRIF, 1);
            wget(P); wget(i); if (sh) { wc(sh); wo(W_SHL); } wo(W_ADD); wo(W_WRAP);
            wget(from); wget(i); wo(W_ADD); wget(lo); wo(W_SUB); wtee(k); waddr(S); wmem(W_LD, 3, 0); wo(W_LTU); wo(W_IF); wo(WT_I64);
              wget(S); wget(k); if (sh) { wc(sh); wo(W_SHL); } wo(W_ADD); wo(W_WRAP); if (sh) wmem(W_LD, 3, 8); else wmem(W_LD8U, 0, 8);
            wo(W_ELSE); wget(d); wo(W_END);
            if (sh) wmem(W_ST, 3, 8); else wmem(W_ST8, 0, 8);
            wget(i); wc(1); wo(W_ADD); wset(i); wi(W_BR, 0);
          wo(W_END); wo(W_END);
        wo(W_END); wc(0); break; }
    case WH_FNIL: wc(0); break;
    case WH_FLINK: { /* [l][piece][running length] */
        int p = wtmp(); wc(24); w_alloc_call(); wset(p);
        waddr(p); wget(a); wmem(W_ST, 3, 0); waddr(p); wget(b); wmem(W_ST, 3, 8);
        waddr(p); wget(a); wo(W_EQZ); wo(W_IF); wo(WT_I64); wc(0); wo(W_ELSE); waddr(a); wmem(W_LD, 3, 16); wo(W_END);
        waddr(b); wmem(W_LD, 3, 0); wo(W_ADD); wmem(W_ST, 3, 16); wget(p); break; }
    case WH_FJOIN: { /* one block of the total length; the pieces copied in from the end, newest first */
        int n = wtmp(), o = wtmp(), x = wtmp(), m = wtmp(), q = wtmp();
        wget(a); wo(W_EQZ); wo(W_IF); wo(WT_I64); wc(0); wo(W_ELSE); waddr(a); wmem(W_LD, 3, 16); wo(W_END); wset(n);
        wget(n); wc(15); wo(W_ADD); wc(~7LL); wo(W_AND); w_alloc_call(); wset(o); waddr(o); wget(n); wmem(W_ST, 3, 0);
        wget(a); wset(x);
        wo(W_BLOCK); wo(WT_NONE); wo(W_LOOP); wo(WT_NONE);
          wget(x); wo(W_EQZ); wi(W_BRIF, 1);
          waddr(x); wmem(W_LD, 3, 8); wset(q); waddr(q); wmem(W_LD, 3, 0); wset(m); wget(n); wget(m); wo(W_SUB); wset(n);
          wget(o); wget(n); wo(W_ADD); wo(W_WRAP); wc32(8); wo(W_I32ADD); waddr(q); wc32(8); wo(W_I32ADD); waddr(m); wfc(10);
          waddr(x); wmem(W_LD, 3, 0); wset(x); wi(W_BR, 0);
        wo(W_END); wo(W_END); wget(o); break; }
    case WH_ORDI: case WH_ORDB: { /* the stable permutation sorting the keys: bottom-up merge sort, ties take the left run */
        int n = wtmp(), r = wtmp(), t = wtmp(), w = wtmp(), s = wtmp(), mid = wtmp(), e = wtmp(), i = wtmp(), j = wtmp(), o = wtmp(), x = wtmp(), y = wtmp(), le = wtmp();
        int k = wtmp(), kx = wtmp(), ky = wtmp(), mx = wtmp(), my = wtmp(), cmp = wtmp();
        waddr(a); wmem(W_LD, 3, 0); wset(n);
        for (int z = 0; z < 2; z++) { int dst = z ? t : r; wget(n); wc(3); wo(W_SHL); wc(8); wo(W_ADD); w_alloc_call(); wset(dst); waddr(dst); wget(n); wmem(W_ST, 3, 0); }
        wc(0); wset(i); wo(W_BLOCK); wo(WT_NONE); wo(W_LOOP); wo(WT_NONE); wget(i); wget(n); wo(W_GES); wi(W_BRIF, 1);
          wget(r); wget(i); wc(3); wo(W_SHL); wo(W_ADD); wo(W_WRAP); wget(i); wmem(W_ST, 3, 8); wget(i); wc(1); wo(W_ADD); wset(i); wi(W_BR, 0); wo(W_END); wo(W_END);
        wc(1); wset(w);
        wo(W_BLOCK); wo(WT_NONE); wo(W_LOOP); wo(WT_NONE); wget(w); wget(n); wo(W_GES); wi(W_BRIF, 1);
          wc(0); wset(s);
          wo(W_BLOCK); wo(WT_NONE); wo(W_LOOP); wo(WT_NONE); wget(s); wget(n); wo(W_GES); wi(W_BRIF, 1);
            wget(s); wget(w); wo(W_ADD); wtee(mid); wget(n); wget(mid); wget(n); wo(W_LTS); wo(W_SELECT); wset(mid);
            wget(s); wget(w); wc(1); wo(W_SHL); wo(W_ADD); wtee(e); wget(n); wget(e); wget(n); wo(W_LTS); wo(W_SELECT); wset(e);
            wget(s); wset(i); wget(mid); wset(j); wget(s); wset(o);
            wo(W_BLOCK); wo(WT_NONE); wo(W_LOOP); wo(WT_NONE);
              wget(o); wget(e); wo(W_GES); wi(W_BRIF, 1);
              /* take the left one unless the left run is done, or the right run has one and it sorts strictly first */
              wget(r); wget(i); wc(3); wo(W_SHL); wo(W_ADD); wo(W_WRAP); wmem(W_LD, 3, 8); wset(x);
              wget(r); wget(j); wc(3); wo(W_SHL); wo(W_ADD); wo(W_WRAP); wmem(W_LD, 3, 8); wset(y);
              wget(i); wget(mid); wo(W_LTS); wo(W_EXTU); wset(le);
              wget(le); wget(j); wget(e); wo(W_LTS); wo(W_EXTU); wo(W_AND); wo(W_EQZ); wo(W_I32EQZ); wo(W_IF); wo(WT_NONE);
                wget(a); wget(x); wc(3); wo(W_SHL); wo(W_ADD); wo(W_WRAP); wmem(W_LD, 3, 8); wset(kx);
                wget(a); wget(y); wc(3); wo(W_SHL); wo(W_ADD); wo(W_WRAP); wmem(W_LD, 3, 8); wset(ky);
                if (h == WH_ORDI) { wget(kx); wget(ky); wo(W_LES); wo(W_EXTU); wset(le); }
                else { /* bytewise unsigned, then shorter first: le = x <= y */
                  waddr(kx); wmem(W_LD, 3, 0); wset(mx); waddr(ky); wmem(W_LD, 3, 0); wset(my); wc(0); wset(cmp); wc(0); wset(k);
                  wo(W_BLOCK); wo(WT_NONE); wo(W_LOOP); wo(WT_NONE);
                    wget(cmp); wo(W_EQZ); wo(W_I32EQZ); wget(k); wget(mx); wo(W_GES); wo(0x72); wget(k); wget(my); wo(W_GES); wo(0x72); wi(W_BRIF, 1);
                    wget(kx); wget(k); wo(W_ADD); wo(W_WRAP); wmem(W_LD8U, 0, 8); wget(ky); wget(k); wo(W_ADD); wo(W_WRAP); wmem(W_LD8U, 0, 8); wo(W_SUB); wset(cmp);
                    wget(k); wc(1); wo(W_ADD); wset(k); wi(W_BR, 0);
                  wo(W_END); wo(W_END);
                  wget(cmp); wo(W_EQZ); wo(W_IF); wo(WT_I64); wget(mx); wget(my); wo(W_LES); wo(W_EXTU); wo(W_ELSE); wget(cmp); wc(0); wo(W_LTS); wo(W_EXTU); wo(W_END); wset(le); }
              wo(W_END);
              wget(t); wget(o); wc(3); wo(W_SHL); wo(W_ADD); wo(W_WRAP);
              wget(x); wget(y); wget(le); wo(W_WRAP); wo(W_SELECT); wmem(W_ST, 3, 8);
              wget(i); wget(le); wo(W_ADD); wset(i); wget(j); wc(1); wget(le); wo(W_SUB); wo(W_ADD); wset(j);
              wget(o); wc(1); wo(W_ADD); wset(o); wi(W_BR, 0);
            wo(W_END); wo(W_END);
            wget(s); wget(w); wc(1); wo(W_SHL); wo(W_ADD); wset(s); wi(W_BR, 0);
          wo(W_END); wo(W_END);
          wget(r); wget(t); wset(r); wset(t); /* swap the buffers */
          wget(w); wc(1); wo(W_SHL); wset(w); wi(W_BR, 0);
        wo(W_END); wo(W_END); wget(r); break; }
    case WH_GET: case WH_BGET: /* element b of a, or c when b is outside [0, len): a get whose default is a constant or a local */
        wget(b); waddr(a); wmem(W_LD, 3, 0); wo(W_LTU); wo(W_IF); wo(WT_I64);
          wget(a); wget(b); if (h == WH_GET) { wc(3); wo(W_SHL); } wo(W_ADD); wo(W_WRAP); if (h == WH_BGET) wmem(W_LD8U, 0, 8); else wmem(W_LD, 3, 8);
        wo(W_ELSE); wget(c); wo(W_END); break;
    case WH_NEWA: case WH_NEWB: /* a block of max(a, 0) elements, its length stored; longer than 2^32 traps */
        wget(a); wc(0); wget(a); wc(0); wo(W_GTS); wo(W_SELECT); wset(a);
        wget(a); wc(MAXLEN); wo(W_GTS); wo(W_IF); wo(WT_NONE); wo(W_UNREACH); wo(W_END);
        if (h == WH_NEWB) { wget(a); wc(15); wo(W_ADD); wc(~7LL); wo(W_AND); } else { wget(a); wc(3); wo(W_SHL); wc(8); wo(W_ADD); }
        { int p = wtmp(); w_alloc_call(); wset(p); waddr(p); wget(a); wmem(W_ST, 3, 0); wget(p); } break;
    case WH_REC: { int p = wtmp(); wget(a); wc(3); wo(W_SHL); wc(8); wo(W_ADD); w_alloc_call(); wset(p); waddr(p); wget(a); wmem(W_ST, 3, 0); wget(p); break; } /* a record of a fields, its count stored */
    default: w_float(DB_FADD + h - WH_F0); break;
    }
}

/* ---- primitives written in Pure for Wasm: the float functions that are not one IEEE operation (lib/fm.pure,
 * bit-identical to src/float.c and src/db.c's decimal conversions) and compression (lib/zl.pure, the same bytes,
 * statuses and end offsets as src/deflate.c) and grouping (lib/grp.pure, through the sort), each checked by its file's tests; a file is loaded into the store the
 * first time a module reaches one of its primitives, and the primitive's call becomes a call of the definition. */
static const char *w_fm_name(int p) {
    switch (p) { case DB_FSIN: return "fm.sin"; case DB_FCOS: return "fm.cos"; case DB_FTAN: return "fm.tan"; case DB_FATAN: return "fm.atan";
    case DB_FEXP: return "fm.exp"; case DB_FLOG: return "fm.log"; case DB_FATAN2: return "fm.atan2"; case DB_FPOW: return "fm.pow";
    case DB_FTOS: return "fm.fmt"; case DB_STOF: return "fm.parse";
    case DB_INFL: return "zl.inflate"; case DB_DEFL: return "zl.deflate"; case DB_CRC32: return "zl.crc32";
    case DB_GRPI: return "grp.ints"; case DB_GRPB: return "grp.bytes";
    case DB_EMPTY: return "wdb.empty"; case DB_PUT: case DB_PUTI: return "wdb.put"; case DB_DEL: case DB_DELI: return "wdb.del";
    case DB_GET: return "wdb.get"; case DB_HAS: return "wdb.has"; case DB_SEEK: return "wdb.seek"; case DB_COUNT: return "wdb.count";
    case DB_NEXT: return "wdb.next"; case DB_PREV: return "wdb.prev"; case DB_RANK: return "wdb.rank"; case DB_NTH: return "wdb.nth"; case DB_DCOPY: return "wdb.copy"; }
    return NULL;
}
static int w_fm_file(int p) { return p == DB_INFL || p == DB_DEFL || p == DB_CRC32 ? 1 : p == DB_GRPI || p == DB_GRPB ? 2 : p >= DB_EMPTY && p <= DB_NTH || p == DB_PUTI || p == DB_DELI || p == DB_DCOPY ? 3 : 0; } /* fm.pure, zl.pure, grp.pure, wdb.pure */
static int w_fm_sym(int p) { const char *n = w_fm_name(p); return n ? intern(n, strlen(n)) : -1; }
static int w_need_fm; static char *w_fm_paths[4]; static int w_nfm, w_trace; /* loaded here, for trace_note */
static void trace_note(int *syms, int n, char **extra, int nextra); /* src/drivers.c */
static void w_load_fm(int f) { /* lib/fm.pure, lib/zl.pure or lib/grp.pure beside the binary's build/ directory, or under $PURE_LIB */
    const char *nm = f == 3 ? "wdb.pure" : f == 2 ? "grp.pure" : f ? "zl.pure" : "fm.pure"; char path[4200], exe[4096]; const char *lib = getenv("PURE_LIB");
    const char *mk = f == 3 ? "wdb.lt" : f == 2 ? "grp.ids" : f ? "zl.crc32" : "fm.fmt"; if (defs[intern(mk, strlen(mk))]) return; /* the program loaded it itself (lib/float.pure needs lib/fm.pure) */
    if (lib) snprintf(path, sizeof path, "%s/%s", lib, nm);
    else { if (os_self_exe(exe, sizeof exe)) die("wasm: cannot find lib/%s (set PURE_LIB)", nm); char *sl = strrchr(exe, '/'); if (sl) *sl = 0;
        snprintf(path, sizeof path, "%s/../lib/%s", exe, nm); }
    if (access(path, R_OK)) die("wasm: these primitives need %s (set PURE_LIB to the directory holding %s)", path, nm);
    size_t n; char *src = read_file(path, &n); load_text(src, n); if (w_nfm < 4) w_fm_paths[w_nfm++] = strdup(path);
}

/* ---- definitions */
static int *w_fidx; static Buf w_data; static i64 w_database; /* function index per symbol; the data segment and its address */
static int w_bad; static char w_why[256];
static i64 w_str(Node *e) { /* a literal's block in the data segment: [len][bytes][zero padding] */
    for (size_t at = 0; at + 8 <= w_data.n; at += 8) { i64 n; memcpy(&n, w_data.p + at, 8);
        if (n == e->v && at + 8 + n <= w_data.n && !memcmp(w_data.p + at + 8, e->str, n)) return w_database + at; }
    i64 at = w_data.n; bput(&w_data, &e->v, 8); if (e->v) bput(&w_data, e->str, e->v); while (w_data.n & 7) wbyte(&w_data, 0); return w_database + at;
}
static void w_expr(Node *e);
/* Variants no reachable code makes: a sum value is only ever made by (make S V), or is a zero (variant 0), so a case
 * arm testing for a variant this module never makes cannot run, and neither can what only it calls.  w_live and
 * w_made come from w_walk, a fixpoint over the module's bodies that skips such arms (docs/frontend-wasm.md, Size). */
static u64 *w_made; static u8 *w_live; static int w_grew;
static int w_dead_test(Node *c) {
    return w_made && c->k == K_PRIM && c->op == P_EQ && c->n == 2 && c->kid[0]->k == K_FIELD && c->kid[0]->op == 1
        && c->kid[1]->k == K_INT && c->kid[1]->op == 1 && c->kid[1]->v > 0 && c->kid[1]->v < 64 && !(w_made[c->kid[1]->a] >> c->kid[1]->v & 1);
}
static void w_cond(Node *e) { /* an i32 that is nonzero when e is */
    static const u8 C[] = { W_EQ, W_NE, W_LTS, W_LES, W_GTS, W_GES };
    if (e->k == K_PRIM && (e->op == P_EQ || e->op == P_NE) && e->kid[1]->k == K_INT && e->kid[1]->v == 0 && !e->kid[1]->op) { /* against 0: eqz */
        w_expr(e->kid[0]); wo(W_EQZ); if (e->op == P_NE) wo(W_I32EQZ); return; }
    if (e->k == K_PRIM && e->op >= P_EQ && e->op <= P_GE) { w_expr(e->kid[0]); w_expr(e->kid[1]); wo(C[e->op - P_EQ]); return; }
    if (e->k == K_PRIM && e->op == P_NOT) { w_expr(e->kid[0]); wo(W_EQZ); return; }
    if (e->k == K_AND || e->k == K_OR) { /* an i32 throughout: no widening and no compare with 0 */
        w_cond(e->kid[0]); wo(W_IF); wo(WT_I32);
        if (e->k == K_AND) { w_cond(e->kid[1]); wo(W_ELSE); wc32(0); } else { wc32(1); wo(W_ELSE); w_cond(e->kid[1]); }
        wo(W_END); return; }
    w_expr(e); wo(W_EQZ); wo(W_I32EQZ);
}
static int w_uses(Node *e, int loc) { if (!e) return 0; if (e->k == K_LOC) return e->a == loc; for (int i = 0; i < e->n; i++) if (w_uses(e->kid[i], loc)) return 1; return 0; }
static int w_is(Node *e, int loc) { return e->k == K_LOC && e->a == loc; }
/* The stores of a fill, element i = b for i in [lo, hi) of block p, as the native back end compiles them
 * (codegen.c, split_cond/blkcopy): (if (< i X) A B) with X not reading i is A over [lo, m) then B over [m, hi),
 * m = X clamped to [lo, hi]; (bget s (+ i c) d), s and c not reading i, is one memory.copy when the run is
 * inside s, else the plain loop.  So bytes.concat, cat3, slice and join copy blocks instead of bytes.  Pure
 * expressions have no effects, so evaluating X, s and c once instead of per element gives the same block. */
static void w_fill(Node *b, int iv, int p, int lo, int hi, int byte, int depth) {
    if (depth < 8 && b->k == K_IF && b->kid[0]->k == K_PRIM && (b->kid[0]->op == P_LT || b->kid[0]->op == P_GE)
        && w_is(b->kid[0]->kid[0], iv) && !w_uses(b->kid[0]->kid[1], iv)) {
        int m = wtmp(), lt = b->kid[0]->op == P_LT;
        w_expr(b->kid[0]->kid[1]); wset(m);
        wget(m); wget(lo); wget(m); wget(lo); wo(W_GTS); wo(W_SELECT); wset(m);
        wget(m); wget(hi); wget(m); wget(hi); wo(W_LTS); wo(W_SELECT); wset(m);
        w_fill(lt ? b->kid[1] : b->kid[2], iv, p, lo, m, byte, depth + 1); w_fill(lt ? b->kid[2] : b->kid[1], iv, p, m, hi, byte, depth + 1); return;
    }
    Node *off = NULL; int neg = 0, run = 0;
    if (b->k == (byte ? K_BGET : K_GET) && !w_uses(b->kid[0], iv)) {
        Node *x = b->kid[1];
        if (w_is(x, iv)) run = 1;
        else if (x->k == K_PRIM && x->op == P_ADD && w_is(x->kid[0], iv) && !w_uses(x->kid[1], iv)) { off = x->kid[1]; run = 1; }
        else if (x->k == K_PRIM && x->op == P_ADD && w_is(x->kid[1], iv) && !w_uses(x->kid[0], iv)) { off = x->kid[0]; run = 1; }
        else if (x->k == K_PRIM && x->op == P_SUB && w_is(x->kid[0], iv) && !w_uses(x->kid[1], iv)) { off = x->kid[1]; neg = 1; run = 1; }
    }
    int sh = byte ? 0 : 3;
    if (run && !w_uses(b->kid[2], iv)) { /* the run by the shared helper: the default is computed once, which only a
         * run that leaves s would have done per element (it is pure and terminates, so the result is the same) */
        wget(p); wget(lo); wget(hi); w_expr(b->kid[0]);
        if (off) { if (neg) wc(0); w_expr(off); if (neg) wo(W_SUB); } else wc(0); wget(lo); wo(W_ADD);
        w_expr(b->kid[2]); wi(W_CALL, byte ? WH_RUNB : WH_RUNA); wo(W_DROP); return;
    }
    if (run) { /* from = lo + c: the run [from, from + hi - lo) is inside s (hi >= lo always: m is clamped) */
        int s = wtmp(), from = wtmp();
        w_expr(b->kid[0]); wset(s);
        if (off) { if (neg) wc(0); w_expr(off); if (neg) wo(W_SUB); } else wc(0); wget(lo); wo(W_ADD); wset(from);
        wget(from); wc(0); wo(W_GES); wget(from); waddr(s); wmem(W_LD, 3, 0); wget(hi); wget(lo); wo(W_SUB); wo(W_SUB); wo(W_LES); wo(0x71); /* i32.and */
        wo(W_IF); wo(WT_NONE);
          wget(p); wget(lo); if (sh) { wc(sh); wo(W_SHL); } wo(W_ADD); wo(W_WRAP); wc32(8); wo(W_I32ADD);
          wget(s); wget(from); if (sh) { wc(sh); wo(W_SHL); } wo(W_ADD); wo(W_WRAP); wc32(8); wo(W_I32ADD);
          wget(hi); wget(lo); wo(W_SUB); if (sh) { wc(sh); wo(W_SHL); } wo(W_WRAP); wfc(10);
        wo(W_ELSE);
    }
    wget(lo); wset(iv);
    wo(W_BLOCK); wo(WT_NONE); wo(W_LOOP); wo(WT_NONE);
      wget(iv); wget(hi); wo(W_GES); wi(W_BRIF, 1);
      wget(p); wget(iv); if (sh) { wc(sh); wo(W_SHL); } wo(W_ADD); wo(W_WRAP);
      w_expr(b); if (byte) wmem(W_ST8, 0, 8); else wmem(W_ST, 3, 8);
      wget(iv); wc(1); wo(W_ADD); wset(iv); wi(W_BR, 0);
    wo(W_END); wo(W_END);
    if (run) wo(W_END);
}
static void w_expr(Node *e) {
    switch (e->k) {
    case K_INT: wc(e->v); return;
    case K_LOC: wget(e->a); return;
    case K_STR: wc(w_str(e)); return;
    case K_LET: w_expr(e->kid[0]); wset(e->a); w_expr(e->kid[1]); return;
    case K_IF: if (w_dead_test(e->kid[0])) { w_expr(e->kid[2]); return; }
        w_cond(e->kid[0]); wo(W_IF); wo(WT_I64); w_expr(e->kid[1]); wo(W_ELSE); w_expr(e->kid[2]); wo(W_END); return;
    case K_AND: case K_OR: /* 1 or 0, the right side only when it decides */
        w_cond(e->kid[0]); wo(W_IF); wo(WT_I64);
        if (e->k == K_AND) { w_cond(e->kid[1]); wo(W_EXTU); wo(W_ELSE); wc(0); } else { wc(1); wo(W_ELSE); w_cond(e->kid[1]); wo(W_EXTU); }
        wo(W_END); return;
    case K_PRIM: {
        int p = e->op;
        if (p == P_NEG) { wc(0); w_expr(e->kid[0]); wo(W_SUB); return; }
        if (p >= P_CLZ) { w_expr(e->kid[0]); wo(p == P_CLZ ? 0x79 : p == P_CTZ ? 0x7A : 0x7B); return; } /* i64.clz/ctz/popcnt: 64 for 0 too */
        if (p == P_NOT || (p >= P_EQ && p <= P_GE)) { w_cond(e); wo(W_EXTU); return; }
        if (p == P_DIV || p == P_MOD || p == P_MIN || p == P_MAX) {
            int x = wtmp(), y = wtmp(); w_expr(e->kid[0]); wset(x); w_expr(e->kid[1]); wset(y);
            if (p == P_MIN || p == P_MAX) { wget(x); wget(y); wget(x); wget(y); wo(p == P_MIN ? W_LTS : W_GTS); wo(W_SELECT); return; }
            /* ARM64: x/0 = 0, MIN/-1 = MIN (= 0 - MIN, wrapping); x%0 = x, x%-1 = 0 (Wasm traps on 0 and on MIN/-1) */
            wget(y); wo(W_EQZ); wo(W_IF); wo(WT_I64); if (p == P_DIV) wc(0); else wget(x);
            wo(W_ELSE); wget(y); wc(-1); wo(W_EQ); wo(W_IF); wo(WT_I64); if (p == P_DIV) { wc(0); wget(x); wo(W_SUB); } else wc(0);
            wo(W_ELSE); wget(x); wget(y); wo(p == P_DIV ? W_DIVS : W_REMS); wo(W_END); wo(W_END); return; }
        static const u8 O[NPRIM] = { [P_ADD] = W_ADD, [P_SUB] = W_SUB, [P_MUL] = W_MUL, [P_BAND] = W_AND, [P_BOR] = W_OR, [P_BXOR] = W_XOR, [P_SHL] = W_SHL, [P_SHR] = W_SHRS };
        w_expr(e->kid[0]); w_expr(e->kid[1]); wo(O[p]); return; }
    case K_FOR: { /* lo, hi (once), init; then while i < hi [and cond]: acc = body; i++ */
        int iv = e->a, acc = (int)e->v, h = wtmp();
        w_expr(e->kid[0]); wset(iv); w_expr(e->kid[1]); wset(h); w_expr(e->kid[2]); wset(acc);
        wo(W_BLOCK); wo(WT_NONE); wo(W_LOOP); wo(WT_NONE);
          wget(iv); wget(h); wo(W_GES); wi(W_BRIF, 1);
          w_inloop++; if (e->kid[3]) { w_cond(e->kid[3]); wo(W_I32EQZ); wi(W_BRIF, 1); }
          w_expr(e->kid[4]); w_inloop--; wset(acc); wget(iv); wc(1); wo(W_ADD); wset(iv); wi(W_BR, 0);
        wo(W_END); wo(W_END); wget(acc); return; }
    case K_CALL: {
        Def *c = defs[e->a]; int f = -1;
        if (c && c->native && w_fm_name(c->native - 1) && defs[w_fm_sym(c->native - 1)]) f = w_fidx[w_fm_sym(c->native - 1)];
        else if (c && c->native) { int hh = wh_of_native(c->native - 1); if (hh < 0) { if (!w_bad) snprintf(w_why, sizeof w_why, "%s has no WebAssembly version", sym_name[e->a]); w_bad = 1; } f = hh; }
        else if (c && c->fix) { if (!w_bad) snprintf(w_why, sizeof w_why, "fixture %s is not available in WebAssembly", sym_name[e->a]); w_bad = 1; }
        else f = w_fidx[e->a];
        for (int i = 0; i < e->n; i++) w_expr(e->kid[i]);
        if (f < 0) { wo(W_UNREACH); return; } wi(W_CALL, f); return; }
    case K_NEW: { /* fields first (they may allocate), then [n][fields] */
        int t[256], p = wtmp(); if (e->n > 256) die("too many fields");
        /* (with R r ...): the fields kept are reads of one local at their own index, so the whole block (header
         * included: same record, same count) is one memory.copy and only the replaced fields are stored, which is
         * smaller than a load and store per field once a few are kept */
        int src = -1, kept = 0; if (!e->op) for (int i = 0; i < e->n; i++) { Node *k = e->kid[i];
            if (k->k == K_FIELD && !k->op && k->a == e->a && k->ix == i && k->kid[0]->k == K_LOC && (src < 0 || src == k->kid[0]->a)) { src = k->kid[0]->a; kept++; } }
        if (kept >= 3) {
            for (int i = 0; i < e->n; i++) { Node *k = e->kid[i]; t[i] = -1; if (k->k == K_FIELD && !k->op && k->a == e->a && k->ix == i && k->kid[0]->k == K_LOC && k->kid[0]->a == src) continue; t[i] = wtmp(); w_expr(k); wset(t[i]); }
            wc(8 + 8LL * e->n); w_alloc_call(); wset(p);
            waddr(p); waddr(src); wc32(8 + 8 * e->n); wfc(10);
            for (int i = 0; i < e->n; i++) if (t[i] >= 0) { waddr(p); wget(t[i]); wmem(W_ST, 3, 8 + 8 * i); }
            wget(p); return; }
        /* the block first, then each field stored as it is computed: a field that allocates lands after the record, which
         * nothing depends on (blocks never move), and no temporaries are needed */
        wc(e->n); wi(W_CALL, WH_REC); wset(p);
        for (int i = 0; i < e->n; i++) { waddr(p); w_expr(e->kid[i]); wmem(W_ST, 3, 8 + 8 * i); }
        wget(p); return; }
    case K_FIELD: case K_LEN: w_expr(e->kid[0]); wo(W_WRAP); wmem(W_LD, 3, e->k == K_LEN ? 0 : 8 + 8 * e->ix); return;
    case K_GET: case K_BGET: { /* element i, or the default when i is outside [0, len): one unsigned compare */
        int byte = e->k == K_BGET; Node *d = e->kid[2];
        if (!w_inloop && (d->k == K_INT || d->k == K_LOC || d->k == K_STR)) { /* outside loops, a default with no work to skip: the shared helper, a call instead of the check inline */
            w_expr(e->kid[0]); w_expr(e->kid[1]); w_expr(d); wi(W_CALL, byte ? WH_BGET : WH_GET); return; }
        int a = wtmp(), i = wtmp();
        w_expr(e->kid[0]); wset(a); w_expr(e->kid[1]); wset(i);
        wget(i); waddr(a); wmem(W_LD, 3, 0); wo(W_LTU); wo(W_IF); wo(WT_I64);
          wget(a); wget(i); if (!byte) { wc(3); wo(W_SHL); } wo(W_ADD); wo(W_WRAP); if (byte) wmem(W_LD8U, 0, 8); else wmem(W_LD, 3, 8);
        wo(W_ELSE); w_expr(e->kid[2]); wo(W_END); return; }
    case K_ARR: case K_BYTES: { /* [len][elements]: element i = body for i in [0, max(n, 0)); longer than 2^32 traps */
        int byte = e->k == K_BYTES, n = wtmp(), p = wtmp(), iv = e->a;
        w_expr(e->kid[0]); wi(W_CALL, byte ? WH_NEWB : WH_NEWA); wset(p); waddr(p); wmem(W_LD, 3, 0); wset(n); /* the length, clamped at 0 */
        { int lo = wtmp(); wc(0); wset(lo); w_fill(e->kid[1], iv, p, lo, n, byte, 0); }
        wget(p); return; }
    }
    die("wasm: bad node %d", e->k);
}

/* ---- the browser host's step (`--step ENTRY`), the counterpart of `pure run`'s program step (docs/programs.md):
 * ENTRY takes one record and returns one, bound by field name.  Input: `state` (any T: the previous step's, the
 * zero value of T first), `in` (bytes from the page), `now` (ms), `step` (0, 1, ...).  Output: `state` (T) and
 * `out` (bytes to the page).  The module knows no DOM: what `in` and `out` mean is the framework's
 * (framework/ui.pure, framework/ui.js).  Between steps the state is copied out of the arena by its type, so
 * memory is one step's work plus the state, as natively: the copy is built above everything the step
 * allocated, with its pointers already relocated to the arena's base, then moved down there in one
 * memory.copy (which allows the overlap), and the next step's allocations start after it. */
static int w_ntypes, w_types[256], w_copy0, w_step_ty; /* block types the state reaches, each with a copy function */
static int w_tdb(int t) { return tkind[t] == 4 ? arr_of(T_BYTES) : t; } /* in Wasm a db is lib/wdb.pure's array */
static int w_type_ix(int t) { t = w_tdb(t); for (int i = 0; i < w_ntypes; i++) if (w_types[i] == t) return i; return -1; }
static void w_collect(int t) {
    t = w_tdb(t); if (tkind[t] == 0 || w_type_ix(t) >= 0) return;
    if (w_ntypes == 256) die("wasm --step: the state's type is too large"); w_types[w_ntypes++] = t;
    if (tkind[t] == 2) w_collect(telem[t]);
    if (tkind[t] == 3) { Def *r = defs[telem[t]]; if (r->nv) { for (int v = 0; v < r->nv; v++) for (int i = 0; i < r->vnf[v]; i++) w_collect(r->vfty[v][i]); } else for (int i = 0; i < r->nf; i++) w_collect(r->fty[i]); }
}
static void w_copy_field(int src, int off, int dst, int t) { /* dst[off] = copy of src[off] (relocated) */
    waddr(dst); waddr(src); wmem(W_LD, 3, off); if (tkind[t]) wi(W_CALL, w_copy0 + w_type_ix(t)); wmem(W_ST, 3, off);
}
static void w_copy_body(int t) { /* param 0: the block; returns the copy's address minus global 4 (the relocation) */
    int a = 0, n = wtmp(), d = wtmp(), m = wtmp(), i = wtmp();
    waddr(a); wmem(W_LD, 3, 0); wset(n);
    if (tkind[t] == 1) { wget(n); wc(15); wo(W_ADD); wc(~7LL); wo(W_AND); w_alloc_call(); wset(d); waddr(d); wget(n); wmem(W_ST, 3, 0); w_copy_bytes(d, 8, a, 8, n); }
    else {
        wget(n); wc(3); wo(W_SHL); wc(8); wo(W_ADD); wtee(m); w_alloc_call(); wset(d); w_copy_bytes(d, 0, a, 0, m); /* every word; then the blocks again */
        Def *r = tkind[t] == 3 ? defs[telem[t]] : NULL;
        if (r && r->nv) { for (int v = 0; v < r->nv; v++) { int any = 0; for (int k = 0; k < r->vnf[v]; k++) any |= tkind[r->vfty[v][k]] != 0; if (!any) continue;
                waddr(a); wmem(W_LD, 3, 8); wc(v); wo(W_EQ); wo(W_IF); wo(WT_NONE);
                for (int k = 0; k < r->vnf[v]; k++) if (tkind[r->vfty[v][k]]) w_copy_field(a, 16 + 8 * k, d, r->vfty[v][k]);
                wo(W_END); } }
        else if (r) { for (int k = 0; k < r->nf; k++) if (tkind[r->fty[k]]) w_copy_field(a, 8 + 8 * k, d, r->fty[k]); }
        else if (tkind[telem[t]]) {
            wc(0); wset(i); wo(W_BLOCK); wo(WT_NONE); wo(W_LOOP); wo(WT_NONE); wget(i); wget(n); wo(W_GES); wi(W_BRIF, 1);
              wget(d); wget(i); wc(3); wo(W_SHL); wo(W_ADD); wo(W_WRAP); wget(a); wget(i); wc(3); wo(W_SHL); wo(W_ADD); wo(W_WRAP); wmem(W_LD, 3, 8);
              wi(W_CALL, w_copy0 + w_type_ix(telem[t])); wmem(W_ST, 3, 8);
              wget(i); wc(1); wo(W_ADD); wset(i); wi(W_BR, 0); wo(W_END); wo(W_END); }
    }
    wget(d); wo(W_GGET); wuleb(&wb, 4); wo(W_SUB);
}
static void w_zero(int t, int depth) { /* the zero value of t on the stack, as (zero T) builds it */
    if (depth > 32) die("wasm --step: the state's type nests too deeply"); t = w_tdb(t);
    if (tkind[t] == 0) { wc(0); return; }
    if (tkind[t] == 1) { Node e = { .k = K_STR, .v = 0, .str = (u8 *)"" }; wc(w_str(&e)); return; }
    int nf, d = wtmp(); Def *r = tkind[t] == 3 ? defs[telem[t]] : NULL; int vals[256];
    nf = tkind[t] == 2 ? 0 : r->nv ? 1 + r->vnf[0] : r->nf; if (nf > 255) die("too many fields");
    for (int i = 0; i < nf; i++) { vals[i] = wtmp(); if (r && r->nv) { if (i == 0) wc(0); else w_zero(r->vfty[0][i - 1], depth + 1); } else w_zero(r->fty[i], depth + 1); wset(vals[i]); }
    wc(8 + 8LL * nf); w_alloc_call(); wset(d); waddr(d); wc(nf); wmem(W_ST, 3, 0);
    for (int i = 0; i < nf; i++) { waddr(d); wget(vals[i]); wmem(W_ST, 3, 8 + 8 * i); }
    wget(d);
}
static int w_field(Def *r, const char *name) { for (int i = 0; i < r->nf; i++) if (!strcmp(sym_name[r->fname[i]], name)) return i; return -1; }
static void w_step_body(Def *e) { /* params: 0 the message (a bytes block), 1 now */
    Def *I = defs[telem[e->pty[0]]], *O = defs[telem[e->rty]]; int x = wtmp(), r = wtmp(), ns = wtmp(), no = wtmp(), mid = wtmp(), p = wtmp();
    int si = w_field(I, "state"), so = w_field(O, "state"), oo = w_field(O, "out");
    wo(W_GGET); wuleb(&wb, 3); wo(W_EQZ); wo(W_IF); wo(WT_NONE); w_zero(w_step_ty, 0); wo(W_GSET); wuleb(&wb, 2); wo(W_END);
    wc(8 + 8LL * I->nf); w_alloc_call(); wset(x); waddr(x); wc(I->nf); wmem(W_ST, 3, 0);
    for (int i = 0; i < I->nf; i++) { const char *f = sym_name[I->fname[i]]; waddr(x);
        if (!strcmp(f, "state")) { wo(W_GGET); wuleb(&wb, 2); } else if (!strcmp(f, "in")) wget(0); else if (!strcmp(f, "now")) wget(1); else { wo(W_GGET); wuleb(&wb, 3); }
        wmem(W_ST, 3, 8 + 8 * i); }
    wget(x); wi(W_CALL, w_fidx[e->sym]); wset(r);
    wo(W_GGET); wuleb(&wb, 0); wtee(p); wo(W_GGET); wuleb(&wb, 1); wo(W_SUB); wo(W_GSET); wuleb(&wb, 4); /* relocation: P - B */
    if (so >= 0) { waddr(r); wmem(W_LD, 3, 8 + 8 * so); if (tkind[w_step_ty]) wi(W_CALL, w_copy0 + w_type_ix(w_step_ty)); }
    else { wo(W_GGET); wuleb(&wb, 2); if (tkind[w_step_ty]) wi(W_CALL, w_copy0 + w_type_ix(w_step_ty)); } wset(ns);
    wo(W_GGET); wuleb(&wb, 0); wset(mid);
    if (oo >= 0) { waddr(r); wmem(W_LD, 3, 8 + 8 * oo); wi(W_CALL, w_copy0 + w_type_ix(T_BYTES)); } else { Node em = { .k = K_STR, .v = 0, .str = (u8 *)"" }; wc(w_str(&em)); } wset(no);
    wo(W_GGET); wuleb(&wb, 1); wo(W_WRAP); waddr(p); wo(W_GGET); wuleb(&wb, 0); wget(p); wo(W_SUB); wo(W_WRAP); wfc(10);
    wget(ns); wo(W_GSET); wuleb(&wb, 2);
    wo(W_GGET); wuleb(&wb, 1); wget(mid); wget(p); wo(W_SUB); wo(W_ADD); wo(W_GSET); wuleb(&wb, 5);
    wo(W_GGET); wuleb(&wb, 1); wo(W_GGET); wuleb(&wb, 0); wget(p); wo(W_SUB); wo(W_ADD); wo(W_GSET); wuleb(&wb, 0);
    wo(W_GGET); wuleb(&wb, 3); wc(1); wo(W_ADD); wo(W_GSET); wuleb(&wb, 3);
    wget(no);
}
static void w_step_check(Def *e) {
    const char *nm = sym_name[e->sym];
    if (e->kind != D_FN || e->np != 1 || tkind[e->pty[0]] != 3 || tkind[e->rty] != 3) die("wasm --step %s: the entry takes one record and returns one", nm);
    Def *I = defs[telem[e->pty[0]]], *O = defs[telem[e->rty]]; if (I->nv || O->nv) die("wasm --step %s: records, not sums", nm);
    int ts = -1;
    for (int i = 0; i < I->nf; i++) { const char *f = sym_name[I->fname[i]]; int t = I->fty[i];
        if (!strcmp(f, "state")) ts = t; else if (!strcmp(f, "in")) { if (t != T_BYTES) die("wasm --step %s: in is bytes", nm); }
        else if (!strcmp(f, "now") || !strcmp(f, "step")) { if (t != T_INT) die("wasm --step %s: %s is an int", nm, f); }
        else die("wasm --step %s: the input field %s is not one the browser host fills (state in now step)", nm, f); }
    for (int i = 0; i < O->nf; i++) { const char *f = sym_name[O->fname[i]]; int t = O->fty[i];
        if (!strcmp(f, "state")) { if (ts >= 0 && t != ts) die("wasm --step %s: state has one type in and out", nm); ts = t; }
        else if (!strcmp(f, "out")) { if (t != T_BYTES) die("wasm --step %s: out is bytes", nm); }
        else die("wasm --step %s: the output field %s is not one the browser host reads (state out)", nm, f); }
    w_step_ty = ts < 0 ? T_INT : ts;
}

/* ---- the module */
static void wsec(Buf *m, int id, Buf *s) { wbyte(m, id); wuleb(m, s->n); bput(m, s->p, s->n); free(s->p); memset(s, 0, sizeof *s); }
static void wname(Buf *b, const char *s) { wuleb(b, strlen(s)); bput(b, s, strlen(s)); }
static void w_walk(Node *e) {
    if (!e) return;
    if (e->k == K_IF && w_dead_test(e->kid[0])) { w_walk(e->kid[2]); return; }
    if (e->k == K_NEW && e->op == 1 && e->kid[0]->k == K_INT) { int v = (int)e->kid[0]->v; if (v >= 0 && v < 64 && !(w_made[e->a] >> v & 1)) { w_made[e->a] |= 1ULL << v; w_grew = 1; } }
    if (e->k == K_CALL && !w_live[e->a]) { int s = e->a; w_live[s] = 1; Def *d = defs[s];
        if (d && d->native && w_fm_name(d->native - 1)) { s = w_fm_sym(d->native - 1); w_live[s] = 1; d = defs[s]; }
        if (d && !d->native && !d->fix && (d->kind == D_FN || d->kind == D_TEST)) w_walk(d->body); }
    for (int i = 0; i < e->n; i++) w_walk(e->kid[i]);
}
static void w_reach(int *roots, int nroots, Def *step) { /* w_live and w_made, to a fixpoint (w_made only grows) */
    if (!w_made) { w_made = xcalloc(MAXSYM, sizeof(u64)); w_live = xcalloc(MAXSYM, 1); }
    memset(w_made, 0, MAXSYM * sizeof(u64));
    do { w_grew = 0; memset(w_live, 0, MAXSYM);
        for (int i = 0; i <= nroots; i++) { int r = i < nroots ? roots[i] : step ? step->sym : -1; if (r < 0 || w_live[r]) continue;
            w_live[r] = 1; Def *d = defs[r]; if (d && !d->native && !d->fix && (d->kind == D_FN || d->kind == D_TEST)) w_walk(d->body); }
    } while (w_grew);
}
static int w_closure(int s, int *order, int n, u8 *seen) {
    if (seen[s] || (w_made && !w_live[s])) return n; seen[s] = 1; Def *d = defs[s];
    if (d && d->native && w_fm_name(d->native - 1)) { int f = w_fm_sym(d->native - 1); if (!defs[f]) { w_need_fm |= 1 << w_fm_file(d->native - 1); return n; } return w_closure(f, order, n, seen); }
    if (!d || d->kind == D_REC || d->native || d->fix) return n;
    if (d->kind != D_FN && d->kind != D_TEST) die("%s: not a function", sym_name[s]);
    for (int i = 0; i < d->ncallees; i++) n = w_closure(d->callees[i], order, n, seen);
    order[n++] = s; return n;
}
/* the module for roots: returns its size; *bad lists definitions that cannot run in Wasm (they trap there) */
typedef struct { int nfn, code, data; } WStat;
static int *w_fsz, *w_fsym, w_nfsz; /* --sizes: each function's code bytes, and its definition (-1: a helper or a copy) */
static int w_names; /* --names (and --watch): a name section, so a trap's stack in the browser names Pure functions */
static Buf w_module(int *roots, int nroots, const char **names, WStat *st, int quiet, Def *step) {
    int *order = xmalloc(MAXSYM * sizeof(int)), n = 0; u8 *seen = xcalloc(MAXSYM, 1);
    for (int pass = 0; pass < 3; pass++) { /* again after loading lib/fm.pure or lib/zl.pure, when a pass reached a primitive defined there */
        n = 0; memset(seen, 0, MAXSYM); w_need_fm = 0; w_reach(roots, nroots, step);
        for (int i = 0; i < nroots; i++) n = w_closure(roots[i], order, n, seen);
        if (step) { w_step_check(step); n = w_closure(step->sym, order, n, seen); }
        if (!w_need_fm) break; for (int f = 0; f < 4; f++) if (w_need_fm >> f & 1) w_load_fm(f);
    }
    w_ntypes = 0; if (step) { w_collect(T_BYTES); w_collect(w_step_ty); }
    int nx = step ? w_ntypes + 2 : 0; w_copy0 = WH_N + n; /* copies, then pure_step and pure_in */
    if (!w_fidx) w_fidx = xmalloc(MAXSYM * sizeof(int));
    for (int i = 0; i < MAXSYM; i++) w_fidx[i] = -1;
    for (int i = 0; i < n; i++) w_fidx[order[i]] = WH_N + i;
    free(w_data.p); memset(&w_data, 0, sizeof w_data); w_database = 16; /* address 0 stays unused: (flat nil) is 0 */
    Buf code = { 0 }, m = { 0 }, s = { 0 }; int codebytes = 0;
    wuleb(&code, WH_N + n + nx);
    /* the definitions first, then the helpers from the last down (a helper only calls helpers before it), so each
     * helper's use is known when it is emitted; the bodies are then written in index order */
    int nf = WH_N + n + nx; Buf *fns = xcalloc(nf, sizeof(Buf)); memset(w_hused, 0, sizeof w_hused); w_hused[WH_ALLOC] = w_hused[WH_RESET] = 1; /* exported */
    if (WH_N > 64) die("wasm: too many helpers");
    for (int g = 0; g < nf; g++) { int f = g < n + nx ? WH_N + g : WH_N - 1 - (g - n - nx);
        free(wb.p); memset(&wb, 0, sizeof wb); w_ntmp = 0; w_setend = 0;
        if (f < WH_N && !w_hused[f]) { w_nloc = wh_np(f); wo(W_UNREACH); }
        else if (f < WH_N) { w_nloc = wh_np(f); wh_body(f); }
        else if (f >= WH_N + n) { int k = f - WH_N - n; w_nloc = k < w_ntypes ? 1 : k == w_ntypes ? 2 : 1;
            if (k < w_ntypes) w_copy_body(w_types[k]); else if (k == w_ntypes) w_step_body(step);
            else { int pp = wtmp(); wget(0); wc(15); wo(W_ADD); wc(~7LL); wo(W_AND); w_alloc_call(); wset(pp); waddr(pp); wget(0); wmem(W_ST, 3, 0); wget(pp); } }
        else { Def *d = defs[order[f - WH_N]]; w_nloc = d->nloc > d->np ? d->nloc : d->np; w_bad = 0; w_expr(d->body);
            if (w_bad && !quiet) fprintf(stderr, "wasm: %s: %s (it traps there)\n", sym_name[d->sym], w_why); }
        wo(W_END);
        int np = f < WH_N ? wh_np(f) : f >= WH_N + n ? (f - WH_N - n == w_ntypes ? 2 : 1) : defs[order[f - WH_N]]->np, nl = w_nloc + w_ntmp - np;
        Buf fn = { 0 }; if (nl) { wuleb(&fn, 1); wuleb(&fn, nl); wbyte(&fn, WT_I64); } else wuleb(&fn, 0);
        bput(&fn, wb.p, wb.n); fns[f] = fn;
    }
    free(w_fsz); free(w_fsym); w_fsz = xmalloc(nf * sizeof(int)); w_fsym = xmalloc(nf * sizeof(int)); w_nfsz = nf;
    for (int f = 0; f < nf; f++) { Buf fn = fns[f]; wuleb(&code, fn.n); bput(&code, fn.p, fn.n); codebytes += fn.n;
        w_fsz[f] = (int)fn.n; w_fsym[f] = f >= WH_N && f < WH_N + n ? order[f - WH_N] : -1; free(fn.p); }
    free(fns);
    static const u8 magic[8] = { 0, 'a', 's', 'm', 1, 0, 0, 0 }; bput(&m, magic, 8);
    for (int k = 0; k <= 6; k++) { if (!k) wuleb(&s, 7); wbyte(&s, 0x60); wuleb(&s, k); for (int i = 0; i < k; i++) wbyte(&s, WT_I64); wuleb(&s, 1); wbyte(&s, WT_I64); }
    wsec(&m, 1, &s);
    wuleb(&s, WH_N + n + nx); for (int f = 0; f < WH_N; f++) wuleb(&s, wh_np(f)); for (int i = 0; i < n; i++) wuleb(&s, defs[order[i]]->np);
    for (int k = 0; k < nx; k++) wuleb(&s, k == w_ntypes ? 2 : 1); wsec(&m, 3, &s);
    u64 heap = (w_database + w_data.n + 15) & ~15ULL, pages = (heap + 65535) / 65536 + 1;
    wuleb(&s, 1); wbyte(&s, 1); wuleb(&s, pages); wuleb(&s, 65536); wsec(&m, 5, &s);
    /* globals: 0 bump, 1 the arena's base, 2 the state, 3 the step count, 4 the relocation of a state copy, 5 the end of the state */
    wuleb(&s, 6); for (int g = 0; g < 6; g++) { wbyte(&s, WT_I64); wbyte(&s, 1); wbyte(&s, W_I64C); wsleb(&s, g == 0 || g == 1 || g == 5 ? (i64)heap : 0); wbyte(&s, W_END); } wsec(&m, 6, &s);
    wuleb(&s, 3 + nroots + (step ? 2 : 0));
    if (step) { wname(&s, "pure_step"); wbyte(&s, 0); wuleb(&s, w_copy0 + w_ntypes); wname(&s, "pure_in"); wbyte(&s, 0); wuleb(&s, w_copy0 + w_ntypes + 1); } wname(&s, "memory"); wbyte(&s, 2); wuleb(&s, 0);
    wname(&s, "pure_alloc"); wbyte(&s, 0); wuleb(&s, WH_ALLOC); wname(&s, "pure_reset"); wbyte(&s, 0); wuleb(&s, WH_RESET);
    for (int i = 0; i < nroots; i++) { wname(&s, names ? names[i] : sym_name[roots[i]]); wbyte(&s, 0); wuleb(&s, w_fidx[roots[i]]); }
    wsec(&m, 7, &s);
    wbyte(&m, 10); wuleb(&m, code.n); bput(&m, code.p, code.n); free(code.p);
    wuleb(&s, 1); wbyte(&s, 0); wbyte(&s, W_I32C); wsleb(&s, (int32_t)w_database); wbyte(&s, W_END); wuleb(&s, w_data.n); bput(&s, w_data.p, w_data.n); wsec(&m, 11, &s);
    if (w_names) { Buf ns = { 0 }; int cnt = 0; for (int f = 0; f < w_nfsz; f++) cnt += w_fsym[f] >= 0;
        wuleb(&ns, cnt); for (int f = 0; f < w_nfsz; f++) if (w_fsym[f] >= 0) { wuleb(&ns, f); wname(&ns, sym_name[w_fsym[f]]); } /* no imports: code index = function index */
        wname(&s, "name"); wbyte(&s, 1); wuleb(&s, ns.n); bput(&s, ns.p, ns.n); free(ns.p); wsec(&m, 0, &s); }
    if (st) { st->nfn = n; st->code = codebytes; st->data = (int)w_data.n; }
    if (w_trace) trace_note(order, n, w_fm_paths, w_nfm); /* what the module was built from: tools/verify.py */
    free(order); free(seen); return m;
}
static int w_bysz(const void *a, const void *b) { return w_fsz[*(const int *)b] - w_fsz[*(const int *)a]; }
static void w_sizes(void) { /* where the code bytes go: per name prefix (the part before the first dot), then the largest functions */
    char *pf[512]; int pb[512], pn[512], np = 0, *ix = xmalloc(w_nfsz * sizeof(int));
    for (int f = 0; f < w_nfsz; f++) { ix[f] = f; const char *nm = w_fsym[f] < 0 ? "(runtime: helpers and state copies)" : sym_name[w_fsym[f]]; const char *dot = w_fsym[f] < 0 ? NULL : strchr(nm, '.');
        int l = dot ? (int)(dot - nm) : (int)strlen(nm), k = 0; for (; k < np; k++) if ((int)strlen(pf[k]) == l && !strncmp(pf[k], nm, l)) break;
        if (k == np && np < 512) { pf[np] = strndup(nm, l); pb[np] = pn[np] = 0; np++; } if (k < np) { pb[k] += w_fsz[f]; pn[k]++; } }
    for (int i = 0; i < np; i++) for (int j = i + 1; j < np; j++) if (pb[j] > pb[i]) { int t = pb[i]; pb[i] = pb[j]; pb[j] = t; t = pn[i]; pn[i] = pn[j]; pn[j] = t; char *c = pf[i]; pf[i] = pf[j]; pf[j] = c; }
    fprintf(stderr, "code bytes by prefix:\n"); for (int i = 0; i < np; i++) { fprintf(stderr, "  %7d  %4d fns  %s\n", pb[i], pn[i], pf[i]); free(pf[i]); }
    qsort(ix, w_nfsz, sizeof(int), w_bysz); fprintf(stderr, "largest functions:\n");
    for (int i = 0; i < w_nfsz && i < 20; i++) fprintf(stderr, "  %7d  %s\n", w_fsz[ix[i]], w_fsym[ix[i]] < 0 ? "(runtime)" : sym_name[w_fsym[ix[i]]]);
    free(ix);
}
static int wasm_main(int argc, char **argv) { /* pure wasm FILES -o OUT ROOT... */
    if (argc < 6 || strcmp(argv[3], "-o")) usage(); /* pure wasm FILES -o OUT [--step ENTRY] [FN...] */
    int nr = 0, *roots = xmalloc(argc * sizeof(int)); Def *step = NULL;
    for (int i = 5; i < argc; i++) { if (!strcmp(argv[i], "--step") && i + 1 < argc) { int s = intern(argv[i + 1], strlen(argv[i + 1])); step = defs[s]; if (!step) die("no function %s", argv[i + 1]); i++; continue; }
        if (!strcmp(argv[i], "--watch") || !strcmp(argv[i], "--names")) { w_names = 1; continue; }
        if (!strcmp(argv[i], "--sizes") || !strcmp(argv[i], "--gzip")) continue;
        int s = intern(argv[i], strlen(argv[i])); Def *d = defs[s]; if (!d || d->kind != D_FN) die("no function %s", argv[i]); roots[nr++] = s; }
    double t0 = now(); WStat st; w_trace = 1; Buf m = w_module(roots, nr, NULL, &st, 0, step); w_trace = 0;
    /* written beside and renamed over: pure serve --files maps the old file, which must not change under it (src/blob.c) */
    char tp[4200]; snprintf(tp, sizeof tp, "%s.%d.tmp", argv[4], (int)getpid());
    FILE *f = fopen(tp, "wb"); if (!f || fwrite(m.p, 1, m.n, f) != m.n || fclose(f) || rename(tp, argv[4])) { unlink(tp); die("cannot write %s", argv[4]); }
    fprintf(stderr, "%s: WebAssembly module, %zu bytes (%d of code in %d functions, %d of data), built in %.3f ms\n", argv[4], m.n, st.code, st.nfn, st.data, (now() - t0) * 1e3);
    /* OUT.gz beside it (--gzip), for framework/assets.pure's precompressed variants; without --gzip an old OUT.gz is
     * removed, since assets would keep serving it in place of the new module */
    int gz = 0; for (int i = 5; i < argc; i++) { if (!strcmp(argv[i], "--sizes")) w_sizes(); if (!strcmp(argv[i], "--gzip")) gz = 1; }
    char gp[4200]; snprintf(gp, sizeof gp, "%s.gz", argv[4]);
    if (!gz) unlink(gp);
    else { zl_tables(); u8 *o = xmalloc(zl_bound(m.n) + 18); static const u8 hd[10] = { 0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 2, 3 }; memcpy(o, hd, 10);
        size_t z = 10 + zl_deflate((u8 *)m.p, m.n, 9, o + 10); u32 c = ~0u; for (size_t i = 0; i < m.n; i++) { c ^= (u8)m.p[i]; for (int k = 0; k < 8; k++) c = c >> 1 ^ (0xedb88320u & -(c & 1)); } c = ~c;
        for (int k = 0; k < 4; k++) o[z++] = (u8)(c >> 8 * k); for (int k = 0; k < 4; k++) o[z++] = (u8)((u32)m.n >> 8 * k);
        snprintf(tp, sizeof tp, "%s.%d.tmp", gp, (int)getpid()); f = fopen(tp, "wb");
        if (!f || fwrite(o, 1, z, f) != z || fclose(f) || rename(tp, gp)) { unlink(tp); die("cannot write %s", gp); }
        fprintf(stderr, "%s: %zu bytes\n", gp, z); free(o); }
    free(m.p); return 0;
}
/* pure wasm FILES -o OUT ... --watch: build, then again on every save of FILES, each build in a fresh child (a build
 * takes milliseconds; a save that does not load reports its error and the last good module stays).  With pure serve
 * --reload --files serving OUT's directory and ui.js's hot reload, a saved .pure reaches the open page.  A failed
 * build's messages also go to OUT.err (emptied by the next good build), which ui.js shows over the page. */
static void wasm_watch(char **files, int nf, const char *out) {
    struct stat *seen = xmalloc(nf * sizeof *seen); char ep[4200], tp[4300]; snprintf(ep, sizeof ep, "%s.err", out);
    for (;;) {
        for (int i = 0; i < nf; i++) if (stat(files[i], &seen[i])) memset(&seen[i], 0, sizeof seen[i]);
        fflush(stderr); int fd[2]; if (pipe(fd)) die("pipe"); pid_t p = fork(); if (p < 0) die("fork");
        if (!p) { close(fd[0]); dup2(fd[1], 2); close(fd[1]); return; } /* the child builds, its stderr into the pipe */
        close(fd[1]); Buf e = { 0 }; char b[4096]; ssize_t r; while ((r = read(fd[0], b, sizeof b)) > 0) { bput(&e, b, r); if (write(2, b, r) < 0) {} } close(fd[0]);
        int ws; waitpid(p, &ws, 0);
        int bad = !WIFEXITED(ws) || WEXITSTATUS(ws); if (bad) fprintf(stderr, "pure wasm: not built; waiting for the next save\n");
        /* OUT.err always exists while watching, empty after a good build (a page polling it gets 200, never a 404 in its
         * console); written by rename, as the module: pure serve maps what it serves */
        snprintf(tp, sizeof tp, "%s.%d.tmp", ep, (int)getpid()); FILE *f = fopen(tp, "wb");
        if (f) { if (bad && !e.n) bput(&e, "the build stopped (no message)\n", 31); if (bad) fwrite(e.p, 1, e.n, f); if (fclose(f) || rename(tp, ep)) unlink(tp); }
        free(e.p);
        for (int ch = 0; !ch;) { usleep(30000); struct stat st;
            for (int i = 0; i < nf && !ch; i++) if (stat(files[i], &st) ? seen[i].st_ino != 0 : !os_file_same(&st, &seen[i])) ch = 1; }
        usleep(20000); /* let an editor finish its save */
    }
}
/* pure wasm-check FILES: every test, natively and in Wasm (node), results compared */
static const char w_runner[] =
    "const fs=require('fs');const m=new WebAssembly.Module(fs.readFileSync(process.argv[2]));const x=new WebAssembly.Instance(m,{}).exports;\n"
    "const out=[];for(const k of Object.keys(x)){if(!k.startsWith('t:'))continue;x.pure_reset();let r;try{r=String(x[k]())}catch(e){r='trap'}out.push(k.slice(2)+' '+r)}\n"
    "fs.writeFileSync(process.argv[3],out.join('\\n')+'\\n');\n";
static int wasm_check(void) {
    double tc; compile_all(1, &tc); register_tests();
    int nt = 0, *roots = xmalloc((ntests + 1) * sizeof(int)); const char **names = xmalloc((ntests + 1) * sizeof(char *));
    for (int i = 0; i < ntests; i++) { run_or_restore(i); roots[nt] = tests[i].sym; char *nm = xmalloc(strlen(sym_name[tests[i].sym]) + 3); sprintf(nm, "t:%s", sym_name[tests[i].sym]); names[nt++] = nm; }
    WStat st; double t0 = now(); Buf m = w_module(roots, nt, names, &st, 0, NULL); double tb = now() - t0;
    char dir[] = "/tmp/pure-wasm-XXXXXX"; if (!mkdtemp(dir)) die("mkdtemp");
    char mp[64], jp[64], op[64]; snprintf(mp, sizeof mp, "%s/m.wasm", dir); snprintf(jp, sizeof jp, "%s/run.js", dir); snprintf(op, sizeof op, "%s/out", dir);
    FILE *f = fopen(mp, "wb"); fwrite(m.p, 1, m.n, f); fclose(f); f = fopen(jp, "w"); fputs(w_runner, f); fclose(f);
    char cmd[256]; snprintf(cmd, sizeof cmd, "node %s %s %s", jp, mp, op); double t1 = now();
    if (system(cmd)) die("wasm-check: node failed (is it on PATH?)");
    double tr = now() - t1; size_t n; char *s = read_file(op, &n); int bad = 0, same = 0, trapped = 0;
    for (char *line = s; line && *line;) { char *nl = strchr(line, '\n'); if (nl) *nl = 0; char *sp = strrchr(line, ' ');
        if (sp) { *sp = 0; int sym = intern(line, strlen(line)); int ti = test_of_sym[sym] - 1; char want[32]; snprintf(want, sizeof want, "%lld", (long long)tests[ti].result);
            if (!strcmp(sp + 1, "trap")) { trapped++; printf("TRAP %s (native %s)\n", line, want); }
            else if (strcmp(sp + 1, want)) { bad++; printf("DIFFERS %s: wasm %s, native %s\n", line, sp + 1, want); } else same++; }
        line = nl ? nl + 1 : NULL; }
    printf("%d tests: %d agree, %d differ, %d trap in wasm; module %zu bytes (%d functions, %d bytes of code, %d of data), built in %.3f ms, run in node %.0f ms\n",
           nt, same, bad, trapped, m.n, st.nfn, st.code, st.data, tb * 1e3, tr * 1e3);
    unlink(mp); unlink(jp); unlink(op); rmdir(dir); free(s); free(m.p); return bad != 0;
}
