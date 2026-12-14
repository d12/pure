/* ------------------------------------------------------------ AST */
enum { K_INT, K_LOC, K_CALL, K_PRIM, K_IF, K_LET, K_FOR, K_AND, K_OR,
       K_STR, K_LEN, K_GET, K_BGET, K_ARR, K_BYTES, K_NEW, K_FIELD };
/* Types.  Values are 64-bit words: an int, or a pointer to an immutable block
 * [len][elements] in the per-call arena.  (arr T) elements are words, bytes
 * elements are bytes.  Every operation that reads memory names its element
 * width in the syntax (get vs bget), so the machine code of a definition never
 * depends on another definition's types, only the type check does. */
enum { T_INT, T_BYTES, T_DB, T_F64 }; /* db: a persistent ordered map (src/db.c), kind 4; float: an IEEE 754 double in a word, kind 0 like int but its own type */
#define MAXT 4096
static int tkind[MAXT] = { 0, 1, 4, 0 }, telem[MAXT], ntypes = 4; /* kind: 0 int, 1 bytes, 2 arr, 3 record (telem = its symbol), 4 db */
static int arr_of(int el) { for (int t = 2; t < ntypes; t++) if (tkind[t] == 2 && telem[t] == el) return t; if (ntypes == MAXT) die("too many types"); tkind[ntypes] = 2; telem[ntypes] = el; return ntypes++; }
static int rec_of(int sym) { for (int t = 2; t < ntypes; t++) if (tkind[t] == 3 && telem[t] == sym) return t; if (ntypes == MAXT) die("too many types"); tkind[ntypes] = 3; telem[ntypes] = sym; return ntypes++; }
static void ser_ref(Buf *b, int sym, int merkle);
static void ser_type(Buf *b, int t, int merkle) { u8 k = t == T_F64 ? 5 : tkind[t]; bput(b, &k, 1); if (k == 2) ser_type(b, telem[t], merkle); if (k == 3) ser_ref(b, telem[t], merkle); }
static void add_dep(int sym);
static int S_db, S_int, S_bytes, S_arr, S_len, S_get, S_bget, S_rec, S_new, S_dot, S_sum, S_make, S_case, S_contract;
static int parse_type(SX *x) {
    if (x->k == 1 && x->sym == S_int) return T_INT;
    if (x->k == 1 && x->sym == S_bytes) return T_BYTES;
    if (x->k == 1 && x->sym == S_db) return T_DB;
    if (x->k == 1 && !strcmp(sym_name[x->sym], "float")) return T_F64;
    if (x->k == 2 && x->n == 2 && x->kid[0]->k == 1 && x->kid[0]->sym == S_arr) return arr_of(parse_type(x->kid[1]));
    if (x->k == 1) { add_dep(x->sym); return rec_of(x->sym); } /* a record, checked to exist by the type check */
    die("bad type: expected int, float, bytes, (arr T) or a record name"); return 0;
}
enum { P_ADD, P_SUB, P_MUL, P_DIV, P_MOD, P_BAND, P_BOR, P_BXOR, P_SHL, P_SHR, P_MIN, P_MAX,
       P_EQ, P_NE, P_LT, P_LE, P_GT, P_GE, P_NEG, P_NOT, NPRIM };
static const char *prim_names[NPRIM] = { "+", "-", "*", "/", "%", "band", "bor", "bxor", "shl", "shr", "min", "max",
                                         "==", "!=", "<", "<=", ">", ">=", "neg", "not" };
static int prim_sym[NPRIM];
static int S_def, S_test, S_prove, S_if, S_let, S_for, S_while, S_and, S_or;
typedef struct Node { u8 k, op; u16 n; int a; i64 v; struct Node **kid; int ty, ix, aux, line; u8 *str; int *arms; } Node; /* ty, ix (field index): set by the type check */
/* Sum types reuse records' nodes: K_NEW op 1 builds a variant (kid 0 is its tag), K_FIELD op 1 reads
 * the tag, op 2 reads field aux of variant v; K_INT op 1 is the tag of variant ix.  The type check
 * fills in tags and offsets from the sum's definition, which is a dependency like a record's. */
/* nodes are never freed (an edit keeps the old version as prev), so they come from a slab: no malloc per node */
static char *nd_slab; static size_t nd_left;
static void *nd_alloc(size_t n) { n = (n + 7) & ~(size_t)7; if (n > nd_left) { nd_left = n > (1 << 20) ? n : (1 << 20); nd_slab = xcalloc(1, nd_left); } void *r = nd_slab; nd_slab += n; nd_left -= n; return r; }
static Node *mk(u8 k, int n) { Node *e = nd_alloc(sizeof *e); e->k = k; e->n = n; e->line = diag_line; if (n) e->kid = nd_alloc(n * sizeof(Node *)); return e; }

enum { D_FN, D_TEST, D_PROVE, D_REC, D_CONTRACT }; /* a contract's callees are [request record, outcome sum, mold] (docs/effects.md) */
typedef struct Def {
    int sym; u8 kind; int np, nloc, line; Node *body; /* line: where the form starts in its file (diagnostics only, never hashed) */
    int pty[6], rty; int *lty;   /* parameter, result and local types */
    int psym[6];          /* parameter names, for messages (never hashed) */
    u8 unann;             /* params written without a type (so int): a type error on one says so (never hashed) */
    int nf, *fname, *fty;        /* records: field names and types */
    int nv, *vname, *vnf, **vfname, **vfty; /* sums (kind D_REC, nv > 0): variants and their fields */
    H sh;                 /* shallow hash: body with callees by name */
    H mk; u8 mk_state;    /* Merkle hash: callees by Merkle hash; 0 stale 1 busy 2 ok */
    int *callees; int ncallees;
    void *code[2]; int codelen[2]; /* [0] production, [1] traced */
    H ckey[2];            /* code_key the installed code was generated under */
    int esz; H ik; u8 esz_ok, ik_ok; /* inliner memos: expanded size and expansion hash (kept exact by inl_replaced) */
    int smt_state;        /* solver-side: 0 undefined, 1 defined, -1 outside the fragment or too big (then an uninterpreted function) */
    u64 smt_x;            /* the size of the body's encoding with every defined callee expanded (see smt_define) */
    u8 smt_abs;           /* solver-side: the encoding abstracts something (a loop remainder, an opaque callee), so a model may be spurious */
    int sumof;            /* a summary (summary NAME f params r post): 1 + f's symbol; its claim is (let r (f params...) post) */
    u8 sum_state;         /* a summary: 0 not yet proved here, 1 being proved, 2 proved (assumed at f's call sites), 3 not proved */
    u8 native;            /* a primitive with C code and no body (src/db.c): 1 + its index */
    int fix; i64 froot;   /* a fixture (src/dbfile.c): 1 + its stub slot, and its database */
    struct Def *prev;     /* version this one replaced */
    char *src;
    int *lname, *lline;   /* local names and the lines that bind them, kept only for the language server (lsp_locals) */
} Def;
static Def *defs[MAXSYM];
/* summaries by the function they describe; smt_epoch changes whenever that relation does, since it decides which calls the solver sees through */
static int *sums_of[MAXSYM], nsums_of[MAXSYM], smt_epoch;
/* database hooks (src/db.c, included after smt.c) */
static void db_rlog_reset(void); static void blob_reset(void); static void db_print(FILE *f, i64 d); static void db_reads_save(int ti); static void db_reads_widen(int ti); static int db_reads_empty(int ti); struct SX; static void db_fixture_parse(struct Def *d, struct SX *f);
static void db_smt_sort(Buf *b); static void db_smt_dflt(Buf *b); static int db_smt_call(Buf *b, Node *e); static int db_smt_canon(Buf *decl, Buf *val, const char *path);
static Node *fx_lv[4096]; static int fx_lg[4096], fx_gen, fx_gens; /* let-bound values of the frame smt.c is encoding, for the foreign laws (db.c) */
static int *rdeps[MAXSYM]; static int nrdeps[MAXSYM], caprdeps[MAXSYM]; /* static callers */

static int env_sym[4096], env_idx[4096], env_ty[4096], env_n, cur_nloc, cb_ty = -1; /* env_ty: the local's type when this form's text tells it (sx_ty), else -1 */
static int *cl_buf; static int cl_n, cl_cap;
static Node *conv(SX *x); static Node *zero_node(int t, int depth);
static int lsp_locals, lsp_lname[4096], lsp_lline[4096]; /* src/lsp.c: hover shows a local's type */
static Node *conv_bind(SX *name, SX *rest, int *idx) {
    if (name->k != 1) die("binder must be a name");
    if (lsp_locals && cur_nloc < 4096) { lsp_lname[cur_nloc] = name->sym; lsp_lline[cur_nloc] = name->line; }
    *idx = cur_nloc++; env_sym[env_n] = name->sym; env_idx[env_n] = *idx; env_ty[env_n] = cb_ty; cb_ty = -1; env_n++; (void)rest; return NULL;
}
/* A loop that owns its accumulator updates it in place.  (set a i v) and (bset s i v) are functional (a copy with
 * one element changed), so a fold that writes one element a step is O(n) a step.  When a for/while accumulator is
 * an array or bytes, its body ends (through if/let/case arms) in set calls on it, and the accumulator appears
 * nowhere else except as the block of len/get/bget, no other value can hold the block: the body's reads finish
 * before the write, nothing keeps it past the step, and the next step sees only the result.  Then the sets become
 * in-place primitives users cannot name and the initial value is copied once on entry (unless it is a fresh
 * arr/bytes), which is the only reference.  Both primitives mean the same in proofs, so nothing else changes. */
static int own_acc, own_byte, own_sets, S_set, S_bset, S_dput, S_ddel, own_R, own_f, own_pos; /* own_R: the accumulator is a record R whose field own_f (position own_pos) is owned */
static int own_isacc(Node *e) { return e->k == K_LOC && e->a == own_acc; }
static int own_al[8], own_nal; /* production code: locals bound by a let to the owned block itself (an inlined callee's parameter) */
static int own_isal(Node *e) { if (e->k != K_LOC) return 0; for (int i = 0; i < own_nal; i++) if (own_al[i] == e->a) return 1; return 0; }
static int own_gone; /* past (let L SPINE body): the block is L alone, the accumulator's own name for it is stale */
static int own_orig(Node *e) { return own_R ? e->k == K_FIELD && !e->op && e->a == own_R && (int)e->v == own_f && own_isacc(e->kid[0]) : own_isacc(e); }
static int own_base(Node *e) { return (!own_gone && own_orig(e)) || own_isal(e); } /* the owned block */
static int own_other(Node *e) { return own_R && e->k == K_FIELD && own_isacc(e->kid[0]) && !own_orig(e) && !own_isal(e); } /* another field of the record: never written */
static int own_free(Node *e) { if (!e || own_other(e)) return 1; if (own_isacc(e) || own_base(e)) return 0; for (int i = 0; i < e->n; i++) if (!own_free(e->kid[i])) return 0; return 1; }
/* a db accumulator (own_byte 2) is read by the db queries that take it first: they return keys and values, which
 * the in-place updates never change (src/db.c dn_mine: only child and value pointers and counts move) */
static int own_dbread(Node *e) {
    static int q[8]; if (!q[0]) { const char *n[8] = { "db-has", "db-get", "db-count", "db-rank", "db-nth", "db-next", "db-prev", "db-seek" };
        for (int i = 0; i < 8; i++) q[i] = intern(n[i], strlen(n[i])); }
    if (e->k != K_CALL || e->n < 1) return 0; for (int i = 0; i < 8; i++) if (e->a == q[i]) return 1; return 0;
}
static const char *own_copy[5] = { "copy arr", "copy bytes", "copy db", "copy bytes room", "copy arr room" }, *own_inpl[3] = { "set in place", "bset in place", "db-put in place" };
static int own_post, own_app; /* own_post: production code after inlining (codegen.c inl_expand); own_app: the bytes are appended to */
static int own_copyk(Node *c) { if (c->k != K_CALL || c->n != 1) return -1; for (int i = 0; i < 5; i++) if (c->a == intern(own_copy[i], strlen(own_copy[i]))) { if (i >= 3) own_app = 1; return i == 3 ? 1 : i == 4 ? 0 : i; } return -1; }
static int own_lenof(Node *e, Node *x) { return e->k == K_LEN && e->kid[0]->k == K_LOC && e->kid[0]->a == x->a; }
static int own_zero(Node *e) { return e->k == K_INT && !e->op && !e->v; }
static int own_dflt(Node *e) { return e->k == K_INT || e->k == K_STR || (e->k == K_LOC && !own_isacc(e)); } /* a default never read: no effects, not the block */
/* (bytes (+ (len A) (len B)) i (if (< i (len A)) (bget A i 0) (bget B (- i (len A)) 0))) with locals A and B: their
 * concatenation (bytes.concat's body as the inliner leaves it, its arguments locals or let-bound); the same with arr
 * and get (list.concat), whose defaults are never read since both indices are in range */
static int own_concat(Node *e, Node **A, Node **B) {
    if (e->k != K_BYTES && e->k != K_ARR) return 0; Node *n = e->kid[0], *b = e->kid[1]; int I = e->a, G = e->k == K_BYTES ? K_BGET : K_GET;
    if (n->k != K_PRIM || n->op != P_ADD || n->n != 2 || n->kid[0]->k != K_LEN || n->kid[1]->k != K_LEN) return 0;
    Node *a = n->kid[0]->kid[0], *c = n->kid[1]->kid[0]; if (a->k != K_LOC || c->k != K_LOC || b->k != K_IF) return 0;
    Node *t = b->kid[0], *x = b->kid[1], *y = b->kid[2], *j;
    if (t->k != K_PRIM || t->op != P_LT || t->n != 2 || t->kid[0]->k != K_LOC || t->kid[0]->a != I || !own_lenof(t->kid[1], a)) return 0;
    if (x->k != G || x->kid[0]->k != K_LOC || x->kid[0]->a != a->a || x->kid[1]->k != K_LOC || x->kid[1]->a != I || !(G == K_BGET ? own_zero(x->kid[2]) : own_dflt(x->kid[2]))) return 0;
    if (y->k != G || y->kid[0]->k != K_LOC || y->kid[0]->a != c->a || !(G == K_BGET ? own_zero(y->kid[2]) : own_dflt(y->kid[2]))) return 0;
    j = y->kid[1]; if (j->k != K_PRIM || j->op != P_SUB || j->n != 2 || j->kid[0]->k != K_LOC || j->kid[0]->a != I || !own_lenof(j->kid[1], a)) return 0;
    *A = a; *B = c; return 1;
}
/* (arr (+ (len A) 1) i (get A i X)): A with X after its last element (list.push), X a constant or a local */
static int own_push(Node *e, Node **A, Node **X) {
    if (e->k != K_ARR) return 0; Node *n = e->kid[0], *b = e->kid[1];
    if (n->k != K_PRIM || n->op != P_ADD || n->n != 2 || n->kid[0]->k != K_LEN || n->kid[1]->k != K_INT || n->kid[1]->op || n->kid[1]->v != 1) return 0;
    Node *a = n->kid[0]->kid[0]; if (a->k != K_LOC || b->k != K_GET || b->kid[0]->k != K_LOC || b->kid[0]->a != a->a || b->kid[1]->k != K_LOC || b->kid[1]->a != e->a) return 0;
    Node *x = b->kid[2]; if (x->k != K_INT && x->k != K_STR && x->k != K_LOC) return 0;
    *A = a; *X = x; return 1;
}
static int own_reads(Node *e) {
    if (!e || own_other(e)) return 1; if (own_isacc(e) || own_base(e)) return 0;
    int from = (e->k == K_LEN || e->k == K_GET || e->k == K_BGET || own_dbread(e)) && own_base(e->kid[0]);
    for (int i = from; i < e->n; i++) if (!own_reads(e->kid[i])) return 0; return 1;
}
/* (let L block body): L is the block too, under the same rules (only production code, where the inliner binds a
 * callee's parameter that way; conversion keeps its own rules) */
static int own_alias(Node *e) { if (!own_post || !own_base(e->kid[0])) return 0; if (!own_isal(e) && own_nal < 8) { Node l = { .k = K_LOC, .a = e->a }; if (!own_isal(&l)) own_al[own_nal++] = e->a; } return 1; }
static int own_spine(Node *e, int fix);
/* (let L SPINE body) in production code: a write bound to L (an inlined callee's argument, as in
 * (bytes.concat (bytes.concat acc x) y)); the body then reaches the block only through L, never through a name it
 * had before the write (the accumulator or an earlier alias: own_gone, and an alias list of L alone).  Tried first
 * on a copy of the analysis state, so a let that fails this way is still taken as a read (the write a copy) */
static int own_lspine(Node *e, int fix) {
    int g = own_gone, nal = own_nal, al[8], b = own_byte, ns = own_sets, ap = own_app; memcpy(al, own_al, sizeof al);
    int ok = own_spine(e->kid[0], 0); if (ok) { own_gone = 1; own_nal = 1; own_al[0] = e->a; ok = own_spine(e->kid[1], 0); }
    own_gone = g; own_nal = nal; memcpy(own_al, al, sizeof al);
    if (!ok || fix) { own_byte = b; own_sets = ns; own_app = ap; } if (!ok) return 0; if (!fix) return 1;
    own_spine(e->kid[0], 1); own_gone = 1; own_nal = 1; own_al[0] = e->a; own_spine(e->kid[1], 1);
    own_gone = g; own_nal = nal; memcpy(own_al, al, sizeof al); return 1;
}
static int own_spine(Node *e, int fix) { /* the owned block's spine; fix: rewrite the sets on a spine already checked */
    if (own_base(e)) return 1;
    switch (e->k) {
    case K_IF: return (fix || own_reads(e->kid[0])) && own_spine(e->kid[1], fix) && own_spine(e->kid[2], fix);
    case K_LET: if (own_alias(e)) return own_spine(e->kid[1], fix);
        if (own_post && own_lspine(e, fix)) return 1;
        return (fix || own_reads(e->kid[0])) && own_spine(e->kid[1], fix);
    case K_CALL: { int kind = e->n == 3 && e->a == S_set ? 0 : e->n == 3 && e->a == S_bset ? 1 : (e->n == 3 && e->a == S_dput) || (e->n == 2 && e->a == S_ddel) ? 2 : -1;
        if (kind < 0) return 0;
        if (fix) { const char *nm = e->a == S_ddel ? "db-del in place" : own_inpl[kind]; e->a = intern(nm, strlen(nm)); if (!own_post) add_dep(e->a); return own_spine(e->kid[0], 1); }
        if (own_byte >= 0 && own_byte != kind) return 0; own_byte = kind; own_sets++;
        Node *x = e->kid[0]; int bare = own_base(x); /* evaluated after an inner write: may not read it */
        for (int i = 1; i < e->n; i++) if (!(bare ? own_reads(e->kid[i]) : own_free(e->kid[i]))) return 0;
        return bare || own_spine(x, 0); }
    case K_BYTES: case K_ARR: { Node *A, *B; int kind = e->k == K_BYTES, push = 0; /* an append, in production code: the concatenation of the accumulator and a local, or a push */
        if (!own_post) return 0;
        if (!own_concat(e, &A, &B)) { if (kind || !own_push(e, &A, &B)) return 0; push = 1; }
        if (!own_base(A)) return 0;
        if (fix) { const char *nm = push ? "push in place" : kind ? "append in place" : "arr append in place";
            e->k = K_CALL; e->op = 0; e->v = 0; e->a = intern(nm, strlen(nm)); e->kid[0] = A; e->kid[1] = B; return 1; }
        if (own_byte >= 0 && own_byte != kind) return 0; own_byte = kind; own_sets++; own_app = 1; return own_reads(B); }
    case K_FOR: { /* an inner loop that owns its accumulator, started from this one: hand the block over, no copy */
        Node *c = e->kid[2]; int kind = own_copyk(c);
        if (kind < 0) return 0;
        if (fix) { e->kid[2] = c->kid[0]; return own_spine(c->kid[0], 1); }
        if (own_byte >= 0 && own_byte != kind) return 0; own_byte = kind;
        own_sets++; int bare = own_base(c->kid[0]); /* the bounds may run after a write in the start value: then they may not read it */
        return (bare ? own_reads(e->kid[0]) && own_reads(e->kid[1]) : own_free(e->kid[0]) && own_free(e->kid[1])) && own_free(e->kid[3]) && own_free(e->kid[4]) && own_spine(c->kid[0], 0); }
    default: return 0;
    }
}
/* A record accumulator (an array plus a count, say): every step ends, through if/let/case, in the accumulator itself
 * or (new R ...) whose own_pos field is a spine of the owned field and whose other fields do not read that field
 * (they may run after its writes).  The record is rebuilt each step, but the block in that field is handed on. */
static int own_rspine(Node *e, int fix) {
    if (own_isacc(e)) return 1;
    switch (e->k) {
    case K_IF: return (fix || own_reads(e->kid[0])) && own_rspine(e->kid[1], fix) && own_rspine(e->kid[2], fix);
    case K_LET: if (own_alias(e)) return own_rspine(e->kid[1], fix); return (fix || own_reads(e->kid[0])) && own_rspine(e->kid[1], fix);
    case K_NEW: if (e->op || e->a != own_R || e->n <= own_pos) return 0;
        if (fix) { e->aux = 1 + own_pos; e->v = own_f; return own_spine(e->kid[own_pos], 1); } /* the type check confirms the field is still at own_pos */
        for (int i = 0; i < e->n; i++) if (i != own_pos && !own_free(e->kid[i])) return 0;
        return own_spine(e->kid[own_pos], 0);
    default: return 0;
    }
}
static int own_find(Node *e) { /* in a record spine, a set or an owning inner loop whose base is (. R f acc): picks R and f */
    if (!e) return 0;
    int lp = e->k == K_FOR && (own_copyk(e->kid[2]) == 0 || own_copyk(e->kid[2]) == 1);
    if (lp || (e->k == K_CALL && e->n == 3 && (e->a == S_set || e->a == S_bset))) { Node *x = lp ? e->kid[2]->kid[0] : e->kid[0];
        while (x->k == K_CALL && x->n == 3 && (x->a == S_set || x->a == S_bset)) x = x->kid[0];
        if (x->k == K_FIELD && !x->op && own_isacc(x->kid[0])) { own_R = x->a; own_f = (int)x->v; return 1; } }
    for (int i = 0; i < e->n; i++) if (own_find(e->kid[i])) return 1; return 0;
}
static Node *(*own_mkfn)(int k, int n); /* in production code, nodes come from the inliner's allocator */
static Node *own_mk(int k, int n) { return own_mkfn(k, n); }
static void own_loop(Node *f);
static void own_walk(Node *e) { for (int i = 0; i < e->n; i++) if (e->kid[i]) own_walk(e->kid[i]); if (e->k == K_FOR) own_loop(e); }
/* Production code: the record accumulator itself, rewritten in place.  When the accumulator appears only as the base
 * of field reads, and every step ends (through if/let) in it or in (new R ...), nothing but the accumulator holds the
 * record: no value made by a step can contain it, so the next step sees only the result.  Then a step's (new R ...)
 * stores its changed fields into the accumulator's block (K_NEW op 9: kid 0 the block, then the values of the
 * positions in the mask v, all evaluated before any store), and the start value, a fresh (new R ...), is the block.
 * A step that rebuilds a parser's state record so allocates nothing for it. */
static int own_rwhole(Node *e, int R) {
    if (own_isacc(e)) return 0; if (e->k == K_FIELD && !e->op && e->a == R && own_isacc(e->kid[0])) return 1;
    for (int i = 0; i < e->n; i++) if (e->kid[i] && !own_rwhole(e->kid[i], R)) return 0; return 1;
}
static int own_rtail(Node *e, Def *r, int fix) {
    if (own_isacc(e)) return 1;
    switch (e->k) {
    case K_IF: return (fix || own_rwhole(e->kid[0], r->sym)) && own_rtail(e->kid[1], r, fix) && own_rtail(e->kid[2], r, fix);
    case K_LET: return (fix || own_rwhole(e->kid[0], r->sym)) && own_rtail(e->kid[1], r, fix);
    case K_NEW: { if (e->op || e->a != r->sym || e->n != r->nf || e->n > 63) return 0;
        if (!fix) { for (int i = 0; i < e->n; i++) if (!own_rwhole(e->kid[i], r->sym)) return 0; return 1; }
        u64 m = 0; int k = 0; for (int i = 0; i < e->n; i++) { Node *x = e->kid[i]; if (!(x->k == K_FIELD && !x->op && x->a == r->sym && (int)x->v == r->fname[i] && own_isacc(x->kid[0]))) { m |= 1ULL << i; k++; } }
        Node *c = own_mk(K_NEW, k + 1), *a = own_mk(K_LOC, 0); a->a = own_acc; a->ty = e->ty; c->kid[0] = a; c->a = e->a; c->op = 9; c->v = (i64)m; c->ty = e->ty; c->line = e->line;
        for (int i = 0, j = 1; i < e->n; i++) if (m >> i & 1) c->kid[j++] = e->kid[i];
        *e = *c; return 1; }
    default: return 0;
    }
}
static void own_loop(Node *f) {
    if (!S_set) { S_set = intern("set", 3); S_bset = intern("bset", 4); S_dput = intern("db-put", 6); S_ddel = intern("db-del", 6); }
    own_acc = (int)f->v; own_byte = -1; own_sets = 0; own_R = 0; own_app = 0; own_nal = 0; own_gone = 0;
    if (!own_free(f->kid[0]) || !own_free(f->kid[1]) || !own_free(f->kid[2])) return;
    if (own_reads(f->kid[3]) && own_spine(f->kid[4], 0) && own_sets) {
        own_spine(f->kid[4], 1);
        if (own_byte < 2 && !own_app && f->kid[2]->k == (own_byte ? K_BYTES : K_ARR)) return; /* a db always gets "copy db": it starts the epoch; appends need the room */
        const char *cn = own_copy[own_app ? 4 - own_byte : own_byte]; Node *c = own_post ? own_mk(K_CALL, 1) : mk(K_CALL, 1); c->a = intern(cn, strlen(cn)); if (!own_post) add_dep(c->a); c->kid[0] = f->kid[2]; f->kid[2] = c; return; }
    if (own_post) { /* a record accumulator in production code: each field of the start (new R ...) in turn */
        Node *in = f->kid[2]; Def *r = in->k == K_NEW && !in->op && in->a < MAXSYM ? defs[in->a] : NULL;
        if (!r || r->kind != D_REC || r->nv) return;
        for (int i = 0; i < r->nf && i < in->n; i++) {
            own_R = in->a; own_f = r->fname[i]; own_pos = i; own_byte = -1; own_sets = 0; own_app = 0; own_nal = 0;
            if (!own_rspine(f->kid[4], 0) || !own_sets || own_byte > 1 || !own_reads(f->kid[3])) continue;
            if (!own_app && in->kid[i]->k != (own_byte ? K_BYTES : K_ARR)) continue; /* sets alone need a fresh block, as in conversion */
            own_rspine(f->kid[4], 1);
            if (own_app) { const char *cn = own_copy[4 - own_byte]; Node *c = own_mk(K_CALL, 1); c->a = intern(cn, strlen(cn)); c->kid[0] = in->kid[i]; in->kid[i] = c; }
            } /* every field that passes is owned: each one's analysis forbids the other fields from reading it */
        own_R = 0; own_nal = 0;
        if (in->n == r->nf && own_rwhole(f->kid[0], r->sym) && own_rwhole(f->kid[1], r->sym) && (!f->kid[3] || own_rwhole(f->kid[3], r->sym)) && own_rtail(f->kid[4], r, 0)) own_rtail(f->kid[4], r, 1);
        return; }
    /* a record accumulator: R must be known here (its field order), its start value a (new R ...) with a fresh block in the owned field */
    own_byte = -1; own_sets = 0; if (!own_find(f->kid[4])) { own_R = 0; return; }
    Def *r = own_R < MAXSYM ? defs[own_R] : NULL; Node *in = f->kid[2]; own_pos = -1;
    if (r && r->kind == D_REC && !r->nv) for (int i = 0; i < r->nf; i++) if (r->fname[i] == own_f) own_pos = i;
    if (own_pos < 0 || in->k != K_NEW || in->op || in->a != own_R || in->n <= own_pos || !own_rspine(f->kid[4], 0) || !own_sets
        || own_byte > 1 || in->kid[own_pos]->k != (own_byte ? K_BYTES : K_ARR) || !own_reads(f->kid[3])) { own_R = 0; return; }
    own_rspine(f->kid[4], 1); in->aux = 1 + own_pos; in->v = own_f; own_R = 0;
}
/* a float literal: -?D+.D+([eE][+-]?D+)? or -?D+[eE][+-]?D+ (a point or an exponent, digits on both sides of the point),
 * read with strtod, which rounds correctly, so every platform gets the same double */
static int float_lit(const char *s, double *out) {
    const char *p = s; if (*p == '-') p++; const char *d0 = p; while (*p >= '0' && *p <= '9') p++; if (p == d0) return 0; int pt = 0, ex = 0;
    if (*p == '.') { pt = 1; p++; const char *f0 = p; while (*p >= '0' && *p <= '9') p++; if (p == f0) return 0; }
    if (*p == 'e' || *p == 'E') { ex = 1; p++; if (*p == '+' || *p == '-') p++; const char *e0 = p; while (*p >= '0' && *p <= '9') p++; if (p == e0) return 0; }
    if (*p || (!pt && !ex)) return 0; *out = strtod(s, 0); return 1;
}
/* The type of an expression as far as this form's own text and the definitions read before it tell, or -1.  Used only
 * to resolve (. field e) to (. R field e): the node conv makes names R, so the definition's hash, code key and proofs are
 * those of the explicit form, and the type check still confirms e is an R.  A later edit that changes what e is (a
 * callee's result type) is refused by that check, exactly as with R written out. */
static int sx_rec_ty(int R) { Def *r = R < MAXSYM ? defs[R] : NULL; return r && r->kind == D_REC ? rec_of(R) : -1; }
static int sx_ty(SX *x) {
    if (x->k == 0) return T_INT; if (x->k == 3) return T_BYTES;
    if (x->k == 1) { for (int i = env_n - 1; i >= 0; i--) if (env_sym[i] == x->sym) return env_ty[i]; double d; return float_lit(sym_name[x->sym], &d) ? T_F64 : -1; }
    x = sugar(x); if (x->k != 2) return sx_ty(x); if (!x->n || x->kid[0]->k != 1) return -1;
    int h = x->kid[0]->sym; const char *hn = sym_name[h];
    if ((h == S_new || h == S_make || !strcmp(hn, "with")) && x->n >= 2 && x->kid[1]->k == 1) return sx_rec_ty(x->kid[1]->sym);
    if (!strcmp(hn, "zero") && x->n == 2) { SX *t = x->kid[1]; if (t->k == 1) { if (t->sym == S_int) return T_INT; if (t->sym == S_bytes) return T_BYTES; if (t->sym == S_db) return T_DB; return sx_rec_ty(t->sym); } return -1; }
    if (h == S_dot && (x->n == 3 || x->n == 4)) { int R = -1, f = x->kid[x->n - 2]->k == 1 ? x->kid[x->n - 2]->sym : -1;
        if (x->n == 4) R = x->kid[1]->k == 1 ? x->kid[1]->sym : -1; else { int t = sx_ty(x->kid[2]); R = t >= 0 && tkind[t] == 3 ? telem[t] : -1; }
        Def *r = R >= 0 && R < MAXSYM ? defs[R] : NULL; if (!r || r->kind != D_REC || r->nv) return -1;
        for (int i = 0; i < r->nf; i++) if (r->fname[i] == f) return r->fty[i]; return -1; }
    if (h == S_get && x->n == 4) { int t = sx_ty(x->kid[1]); return t >= 0 && tkind[t] == 2 ? telem[t] : sx_ty(x->kid[3]); }
    if (h == S_if && x->n == 4) { int t = sx_ty(x->kid[2]); return t >= 0 ? t : sx_ty(x->kid[3]); }
    if (h == S_len || h == S_bget) return T_INT;
    if (!strcmp(hn, "flat") || h == S_bytes) return T_BYTES;
    for (int p = 0; p < NPRIM; p++) if (prim_sym[p] == h) return T_INT;
    Def *c = h < MAXSYM ? defs[h] : NULL; if (c && c->kind == D_FN) return c->rty; /* a callee read before this form: its declared result */
    return -1;
}
static void unknown_var(SX *x) { /* an unbound name: say what was probably meant */
    const char *s = sym_name[x->sym], *w = word_hint(s); char near[200] = ""; int m = 0;
    for (int i = env_n - 1; i >= 0 && m < 150; i--) { const char *c = sym_name[env_sym[i]]; if (c[0] != '%' && c[0] != '$' && near_name(s, c) && !strstr(near, c)) m += snprintf(near + m, sizeof near - m, "%s%s", m ? ", " : "", c); }
    Def *d = defs[x->sym];
    if (strpbrk(s, "[]{}")) die("unknown variable %s: only ( and ) group in Pure; [ ] and { } are not syntax", s);
    if (d && d->kind == D_FN) die("%s is a function, not a value: call it as (%s ...); there are no function values", s, s);
    if (d && d->kind == D_REC) die("%s is a type, not a value: build one with (%s %s ...)", s, d->nv ? "make" : "new", s);
    if (w) die("unknown variable %s: %s", s, w);
    if (m) die("unknown variable %s (did you mean %s?)", s, near);
    die("unknown variable %s (locals are bound by the parameters, let, lets, chain, for, while, arr, bytes, flat and case arms)", s);
}
static Node *conv(SX *x) {
    if (x->line) diag_line = x->line;
    if (x->k == 2) { x = sugar(x); if (x->k != 2) return conv(x); }
    if (x->k == 0) { Node *e = mk(K_INT, 0); e->v = x->v; return e; }
    if (x->k == 3) { Node *e = mk(K_STR, 0); e->v = x->v; e->str = x->str; return e; }
    if (x->k == 1) {
        for (int i = env_n - 1; i >= 0; i--) if (env_sym[i] == x->sym) { Node *e = mk(K_LOC, 0); e->a = env_idx[i]; return e; }
        if (!strcmp(sym_name[x->sym], "true")) { Node *e = mk(K_INT, 0); e->v = 1; return e; }
        if (!strcmp(sym_name[x->sym], "false")) { Node *e = mk(K_INT, 0); e->v = 0; return e; }
        { const char *t = sym_name[x->sym]; double d; if (float_lit(t, &d)) { Node *e = mk(K_INT, 0); e->op = 2; memcpy(&e->v, &d, 8); return e; } } /* 1.5, -2.0e-3: a float */
        unknown_var(x);
    }
    if (!x->n) die("() is not an expression: every form is (name parts...)");
    if (x->kid[0]->k != 1) die("a form starts with a name, as in (f x) or (if c a b); here it starts with %s (there are no function values, and a value is never called)", x->kid[0]->k == 2 ? "another form" : x->kid[0]->k == 3 ? "a string" : "a number");
    int h = x->kid[0]->sym;
    if (h == S_if) { if (x->n != 4) { int el = 0; for (int i = 1; i < x->n; i++) el |= x->kid[i]->k == 1 && !strcmp(sym_name[x->kid[i]->sym], "else");
            die("(if cond then else): if takes 3, given %d%s", x->n - 1, el ? "; there is no else keyword: the third part is the else" : x->n < 4 ? "; every if has an else (an expression always has a value)" : "; for several tests, (cond t1 v1 t2 v2 default)"); } Node *e = mk(K_IF, 3); for (int i = 0; i < 3; i++) e->kid[i] = conv(x->kid[i + 1]); return e; }
    if (h == S_and || h == S_or) { if (x->n != 3) die("(%s a b) takes 2, given %d", sym_name[h], x->n - 1); Node *e = mk(h == S_and ? K_AND : K_OR, 2); e->kid[0] = conv(x->kid[1]); e->kid[1] = conv(x->kid[2]); return e; }
    if (h == S_let) {
        if (x->n > 1 && x->kid[1]->k == 2) die("(let x value body): let binds one bare name, not a list; for several, (lets a 1 b 2 body)");
        if (x->n != 4) die("(let x value body): let takes 3, given %d%s", x->n - 1, x->n > 4 && (x->n - 2) % 2 == 0 ? "; for several bindings, (lets a 1 b 2 body)" : "");
        Node *e = mk(K_LET, 2); int t = sx_ty(x->kid[2]); e->kid[0] = conv(x->kid[2]);
        int save = env_n; cb_ty = t; conv_bind(x->kid[1], 0, &e->a); e->kid[1] = conv(x->kid[3]); env_n = save; return e;
    }
    if (h == S_len) { if (x->n != 2) die("(len a): len takes 1, given %d", x->n - 1); Node *e = mk(K_LEN, 1); e->kid[0] = conv(x->kid[1]); return e; }
    if (!strcmp(sym_name[h], "zero")) { if (x->n != 2) die("(zero T): the zero value of type T"); return zero_node(parse_type(x->kid[1]), 0); }
    if (h == S_get || h == S_bget) { if (x->n != 4) die("(%s a i default): %s takes 3, given %d (the default is what an index out of range reads)", sym_name[h], sym_name[h], x->n - 1); Node *e = mk(h == S_get ? K_GET : K_BGET, 3); for (int i = 0; i < 3; i++) e->kid[i] = conv(x->kid[i + 1]); return e; }
    if (h == S_arr || h == S_bytes) { /* (arr n i body): element i is body, for i in [0, max(n,0)) */
        if (x->n != 4) die("(%s n i body): %s takes 3, given %d%s", sym_name[h], sym_name[h], x->n - 1, h == S_arr ? "; a literal array is (arr-of a b c)" : "");
        Node *e = mk(h == S_arr ? K_ARR : K_BYTES, 2); e->kid[0] = conv(x->kid[1]);
        int save = env_n; cb_ty = T_INT; conv_bind(x->kid[2], 0, &e->a); e->kid[1] = conv(x->kid[3]); env_n = save; return e; }
    if (h == S_for || h == S_while) {
        int w = h == S_while; if (x->n != 7 + w) die(w ? "(while i lo hi acc init cond body): while takes 7, given %d" : "(for i lo hi acc init body): for takes 6, given %d", x->n - 1);
        Node *e = mk(K_FOR, 5); int at = sx_ty(x->kid[5]);
        e->kid[0] = conv(x->kid[2]); e->kid[1] = conv(x->kid[3]); e->kid[2] = conv(x->kid[5]);
        int save = env_n; cb_ty = T_INT; conv_bind(x->kid[1], 0, &e->a); int acc; cb_ty = at; conv_bind(x->kid[4], 0, &acc); e->v = acc;
        e->kid[3] = w ? conv(x->kid[6]) : NULL; e->kid[4] = conv(x->kid[6 + w]); env_n = save; own_loop(e); return e;
    }
    static int S_chain, S_lets; if (!S_chain) { S_chain = intern("chain", 5); S_lets = intern("lets", 4); }
    if (h == S_chain || h == S_lets) { /* flat lets: nesting depth was where missing parens hid (docs/design.md).
        * (lets a e1 b e2 ... body) is (let a e1 (let b e2 ... body)); (chain x e0 e1 ... en) is (let x e0 (let x e1 ... en)):
        * each step sees the previous value as x (a db threaded through handler calls, a builder) */
        int c = h == S_chain; if (c ? x->n < 4 : x->n < 4 || (x->n - 2) % 2) die(c ? "(chain x e0 e1 ... en): at least two expressions" : "(lets name value ... body): names and values in pairs, then the body");
        Node *top = 0, **slot = &top; int save = env_n, nb = c ? x->n - 3 : (x->n - 2) / 2;
        for (int i = 0; i < nb; i++) { SX *nm = c ? x->kid[1] : x->kid[1 + 2 * i], *ex = c ? x->kid[2 + i] : x->kid[2 + 2 * i];
            Node *e = mk(K_LET, 2); int t = sx_ty(ex); e->kid[0] = conv(ex); cb_ty = t; conv_bind(nm, 0, &e->a); *slot = e; slot = &e->kid[1]; }
        *slot = conv(x->kid[x->n - 1]); env_n = save; return top; }
    static int S_dbfold; if (!S_dbfold) S_dbfold = intern("db-fold", 7);
    if (h == S_dbfold) { /* (db-fold d lo hi k v acc init body): body over the keys in [lo, hi) in order ("" hi: to the end),
        * as a counted loop over ranks, so it is an ordinary for (tests, proofs, ownership) and its reads are one rank interval */
        if (x->n != 9) die("(db-fold d lo hi k v acc init body): db-fold takes 8, given %d", x->n - 1);
        for (int i = 4; i <= 6; i++) if (x->kid[i]->k != 1) die("db-fold: k, v and acc are names");
        static int nf; int u = nf++; Buf t = { 0 }; SX **k = x->kid;
#define SRC(i) (int)k[i]->srclen, k[i]->src
        bprintf(&t, "(let %%dfd%d %.*s (let %%dfh%d %.*s (for %%dfi%d (db-rank %%dfd%d %.*s) (if (== (len %%dfh%d) 0) (db-count %%dfd%d) (db-rank %%dfd%d %%dfh%d)) %.*s %.*s "
            "(let %.*s (db-nth %%dfd%d %%dfi%d \"\") (let %.*s (db-get %%dfd%d %.*s \"\") %.*s))))))",
            u, SRC(1), u, SRC(3), u, u, SRC(2), u, u, u, u, SRC(6), SRC(7), SRC(4), u, u, SRC(5), u, SRC(4), SRC(8));
#undef SRC
        const char *srp = rp, *srend = rend; rp = t.p; rend = t.p + t.n; SX *y = readx_go(); rp = srp; rend = srend;
        if (!y) die("db-fold: cannot read its parts"); y->line = x->line; Node *e = conv(y); free(t.p); return e; }
    static int S_flat; if (!S_flat) S_flat = intern("flat", 4);
    if (h == S_flat) { /* (flat n i piece): pieces concatenated in one pass; a fold over primitives users cannot name (db.c) */
        if (x->n != 4) die("(flat n i piece): flat takes 3, given %d; to join a few pieces, (str a b c)", x->n - 1);
        int Sn = intern("flat nil", 8), Sl = intern("flat link", 9), Sj = intern("flat join", 9);
        Node *f = mk(K_FOR, 5); f->kid[0] = mk(K_INT, 0); f->kid[1] = conv(x->kid[1]);
        f->kid[2] = mk(K_CALL, 0); f->kid[2]->a = Sn; add_dep(Sn);
        int save = env_n, a; cb_ty = T_INT; conv_bind(x->kid[2], 0, &f->a); SX acc = { .k = 1, .sym = intern("flat acc", 8) }; conv_bind(&acc, 0, &a); f->v = a;
        Node *ln = mk(K_CALL, 2); ln->a = Sl; add_dep(Sl); ln->kid[0] = mk(K_LOC, 0); ln->kid[0]->a = a; ln->kid[1] = conv(x->kid[3]); f->kid[4] = ln; env_n = save;
        Node *j = mk(K_CALL, 1); j->a = Sj; add_dep(Sj); j->kid[0] = f; return j; }
    for (int p = 0; p < NPRIM; p++) if (prim_sym[p] == h) {
        int ar = (p == P_NEG || p == P_NOT) ? 1 : 2; if (x->n - 1 != ar) die("(%s ...) takes %d, given %d%s%s", prim_names[p], ar, x->n - 1, word_hint(prim_names[p]) ? ": " : "", word_hint(prim_names[p]) ? word_hint(prim_names[p]) : "");
        Node *e = mk(K_PRIM, ar); e->op = p; for (int i = 0; i < ar; i++) e->kid[i] = conv(x->kid[i + 1]); return e;
    }
    if (h == S_new) { /* (new R field-values...) */
        if (x->n < 2 || x->kid[1]->k != 1) die("(new R values...)"); Node *e = mk(K_NEW, x->n - 2); e->a = x->kid[1]->sym; add_dep(e->a);
        for (int i = 2; i < x->n; i++) e->kid[i - 2] = conv(x->kid[i]); return e; }
    static int S_with; if (!S_with) S_with = intern("with", 4);
    if (h == S_with) { /* (with R e (field v)...): R as e with the fields named replaced; desugars to (let t e (new R ...)),
                          so like (zero R) it reads R's field list here and an edit that changes it re-checks this body */
        if (x->n < 4 || x->kid[1]->k != 1) die("(with R record (field value)...)");
        int R = x->kid[1]->sym; Def *r = defs[R];
        if (!r || r->kind != D_REC || r->nv) die("(with %s ...): %s must be a record defined before this form", sym_name[R], sym_name[R]);
        int nu = x->n - 3; SX **val = xcalloc(r->nf, sizeof *val);
        for (int k = 0; k < nu; k++) { SX *u = x->kid[3 + k]; int i;
            if (u->k != 2 || u->n != 2 || u->kid[0]->k != 1) die("(with %s ...): each update is (field value)", sym_name[R]);
            for (i = 0; i < r->nf && r->fname[i] != u->kid[0]->sym; i++);
            if (i == r->nf) die("(with %s ...): %s has no field %s", sym_name[R], sym_name[R], sym_name[u->kid[0]->sym]);
            if (val[i]) die("(with %s ...): field %s given twice", sym_name[R], sym_name[u->kid[0]->sym]);
            val[i] = u->kid[1]; }
        add_dep(R); Node *let = mk(K_LET, 2); let->kid[0] = conv(x->kid[2]);
        Node *e = mk(K_NEW, r->nf); e->a = R;
        for (int i = 0; i < r->nf; i++) if (val[i]) e->kid[i] = conv(val[i]); /* values see the scope outside the form */
        int save = env_n; SX tmpname = { .k = 1, .sym = intern("$with", 5) }; cb_ty = rec_of(R); conv_bind(&tmpname, 0, &let->a); env_n = save;
        for (int i = 0; i < r->nf; i++) if (!val[i]) { Node *f = mk(K_FIELD, 1); f->a = R; f->v = r->fname[i]; f->kid[0] = mk(K_LOC, 0); f->kid[0]->a = let->a; e->kid[i] = f; }
        let->kid[1] = e; free(val); return let; }
    if (h == S_make) { /* (make S variant field-values...) */
        if (x->n < 3 || x->kid[1]->k != 1 || x->kid[2]->k != 1) die("(make S variant values...)");
        Node *e = mk(K_NEW, x->n - 2); e->op = 1; e->a = x->kid[1]->sym; add_dep(e->a);
        Node *t = mk(K_INT, 0); t->op = 1; t->a = e->a; t->ix = x->kid[2]->sym; e->kid[0] = t;
        for (int i = 3; i < x->n; i++) e->kid[i - 2] = conv(x->kid[i]); return e; }
    if (h == S_case) { /* (case S e (variant (binders...) body) ...): exhaustive; desugars to a tag test chain */
        if (x->n < 4 || x->kid[1]->k != 1) die("(case S e (variant (x...) body)...)"); int S = x->kid[1]->sym; add_dep(S);
        Node *scr = conv(x->kid[2]); int save = env_n; SX tmpname = { .k = 1, .sym = intern("$case", 5) }; int tv; conv_bind(&tmpname, 0, &tv);
        Node *let = mk(K_LET, 2); let->a = tv; let->kid[0] = scr; Node **hole = &let->kid[1];
        int narms = x->n - 3; let->arms = xmalloc(narms * sizeof(int)); let->aux = narms;
        for (int k = 0; k < narms; k++) { SX *arm = x->kid[3 + k];
            if (arm->k != 2 || arm->n != 3 || arm->kid[0]->k != 1 || arm->kid[1]->k != 2) die("(case %s e ...): each arm is (variant (x ...) body), with () for a variant without fields", sym_name[S]);
            int vsym = arm->kid[0]->sym, s2 = env_n; Node *body = NULL, **bh = &body;
            Def *sd = S < MAXSYM ? defs[S] : NULL; int vi = -1; if (sd && sd->kind == D_REC) for (int v = 0; v < sd->nv; v++) if (sd->vname[v] == vsym) vi = v;
            for (int i = 0; i < arm->kid[1]->n; i++) { /* (let x (field i of variant) ...) */
                Node *f = mk(K_FIELD, 1); f->op = 2; f->a = S; f->v = vsym; f->aux = i; f->kid[0] = mk(K_LOC, 0); f->kid[0]->a = tv;
                Node *l = mk(K_LET, 2); l->kid[0] = f; if (vi >= 0 && i < sd->vnf[vi]) cb_ty = sd->vfty[vi][i]; conv_bind(arm->kid[1]->kid[i], 0, &l->a); *bh = l; bh = &l->kid[1]; }
            *bh = conv(arm->kid[2]); env_n = s2; let->arms[k] = vsym;
            if (k == narms - 1) { *hole = body; break; } /* exhaustive (the type check insists), so the last arm needs no test */
            Node *c = mk(K_IF, 3), *eq = mk(K_PRIM, 2); eq->op = P_EQ; c->kid[0] = eq;
            Node *tg = mk(K_FIELD, 1); tg->op = 1; tg->a = S; tg->kid[0] = mk(K_LOC, 0); tg->kid[0]->a = tv; eq->kid[0] = tg;
            Node *tc0 = mk(K_INT, 0); tc0->op = 1; tc0->a = S; tc0->ix = vsym; eq->kid[1] = tc0;
            c->kid[1] = body; *hole = c; hole = &c->kid[2]; }
        env_n = save; return let; } /* a K_LET with aux arms: the type check verifies exhaustiveness */
    if (h == S_dot) { /* (. R field e): naming R keeps the field offset a function of this body and R alone */
        if (x->n == 3 && x->kid[1]->k == 1) { /* (. field e): R from what this form says e is (sx_ty); the node is the explicit form's */
            int t = sx_ty(x->kid[2]);
            if (t < 0 || tkind[t] != 3) die("(. %s e): cannot tell which record e is from this definition (%s); write (. R %s e)", sym_name[x->kid[1]->sym], t < 0 ? "it is known from a typed parameter, a let of new, with, a field, get or a call to a function loaded before this one, a loop's start value or a case binder" : "it is not a record", sym_name[x->kid[1]->sym]);
            Node *e = mk(K_FIELD, 1); e->a = telem[t]; e->v = x->kid[1]->sym; add_dep(e->a); e->kid[0] = conv(x->kid[2]); return e; }
        if (x->n != 4 || x->kid[1]->k != 1 || x->kid[2]->k != 1) die("(. R field e), or (. field e) when e's record type is known here"); Node *e = mk(K_FIELD, 1); e->a = x->kid[1]->sym; e->v = x->kid[2]->sym;
        add_dep(e->a); e->kid[0] = conv(x->kid[3]); return e; }
    if (x->n - 1 > 6) { /* a call of a def with more than 6 parameters: the rest go in its NAME%args record (table.c, wide_def) */
        char nb[512]; snprintf(nb, sizeof nb, "%s%%args", sym_name[h]); int R = intern(nb, strlen(nb));
        Node *e = mk(K_CALL, 6); e->a = h; add_dep(h); for (int i = 0; i < 5; i++) e->kid[i] = conv(x->kid[i + 1]);
        Node *r = mk(K_NEW, x->n - 6); r->a = R; add_dep(R); for (int i = 6; i < x->n; i++) r->kid[i - 6] = conv(x->kid[i]); e->kid[5] = r; return e; }
    Node *e = mk(K_CALL, x->n - 1); e->a = h;
    for (int i = 1; i < x->n; i++) e->kid[i - 1] = conv(x->kid[i]);
    add_dep(h); return e;
}

static void add_dep(int h) { /* callees and records this definition depends on */
    for (int i = 0; i < cl_n; i++) if (cl_buf[i] == h) return;
    if (cl_n == cl_cap) { cl_cap = cl_cap ? cl_cap * 2 : 16; cl_buf = realloc(cl_buf, cl_cap * sizeof(int)); } cl_buf[cl_n++] = h;
}
static void ser_ref(Buf *b, int sym, int merkle) { /* another definition: by name (shallow) or by Merkle hash */
    if (merkle) { Def *c = defs[sym]; bput(b, &c->mk, 16); }
    else { int n = strlen(sym_name[sym]); bput(b, &n, 4); bput(b, sym_name[sym], n); }
}
/* serialisation for hashing */
static void ser(Buf *b, Node *e, int merkle) {
    u8 hd[4] = { e->k, e->op, (u8)e->n, (u8)(e->n >> 8) }; bput(b, hd, 4);
    if ((e->k == K_INT && e->op != 1) || e->k == K_STR) bput(b, &e->v, 8);
    if (e->k == K_INT && e->op == 1) { ser_ref(b, e->a, merkle); ser_ref(b, e->ix, 0); }
    if (e->k == K_FIELD && e->op == 2) bput(b, &e->aux, 4);
    if (e->k == K_STR) bput(b, e->str, e->v);
    if (e->k == K_LOC || e->k == K_LET || e->k == K_FOR || e->k == K_ARR || e->k == K_BYTES) bput(b, &e->a, 4);
    if (e->k == K_FOR) bput(b, &e->v, 8);
    if (e->k == K_CALL || e->k == K_NEW || e->k == K_FIELD) ser_ref(b, e->a, merkle);
    if (e->k == K_FIELD && e->op != 1) ser_ref(b, (int)e->v, 0);
    for (int i = 0; i < e->n; i++) { if (e->kid[i]) ser(b, e->kid[i], merkle); else bput(b, "\xff\xff\xff\xff", 4); }
}
static H def_hash(Def *d, int merkle) {
    static Buf b; b.n = 0; u8 hd[2] = { d->kind, (u8)d->np }; bput(&b, hd, 2); if (d->sumof) bput(&b, "S", 1); /* a summary also hides f from other proofs */ /* reused: merkle() recurses before, never during, a def_hash */
    if (d->kind == D_REC && d->nv) { bput(&b, &d->nv, 4); for (int v = 0; v < d->nv; v++) { ser_ref(&b, d->vname[v], 0); bput(&b, &d->vnf[v], 4);
            for (int i = 0; i < d->vnf[v]; i++) { ser_ref(&b, d->vfname[v][i], 0); ser_type(&b, d->vfty[v][i], merkle); } } }
    else if (d->kind == D_CONTRACT) { for (int i = 0; i < 3; i++) ser_ref(&b, d->callees[i], merkle); }
    else if (d->kind == D_REC) { bput(&b, &d->nf, 4); for (int i = 0; i < d->nf; i++) { ser_ref(&b, d->fname[i], 0); ser_type(&b, d->fty[i], merkle); } }
    else { for (int i = 0; i < d->np; i++) ser_type(&b, d->pty[i], merkle); ser_type(&b, d->rty, merkle); ser(&b, d->body, merkle); }
    return hbytes(b.p, b.n);
}
static void merkle(Def *d) {
    if (d->fix) { d->mk = d->sh; d->mk_state = 2; return; } /* a fixture is named by its content */
    if (d->mk_state == 2) return; if (d->mk_state == 1) die("recursion through %s", sym_name[d->sym]);
    d->mk_state = 1; for (int i = 0; i < d->ncallees; i++) merkle(defs[d->callees[i]]);
    d->mk = def_hash(d, 1); d->mk_state = 2;
}
static char **test_src; /* a test's body as source text, for explaining a failure (src/drivers.c, test_why); never hashed */
static Def *parse_def(SX *f) {
    if (f->line) diag_line = f->line;
    if (f->k != 2 || f->n < 3 || f->kid[0]->k != 1) die("top-level form expected: (def ...), (rec ...), (sum ...), (test ...), (prove ...), ...");
    int h = f->kid[0]->sym; Def *d = xcalloc(1, sizeof *d); d->line = f->line;
    if (f->kid[1]->k != 1) die("name expected"); d->sym = f->kid[1]->sym;
    env_n = 0; cur_nloc = 0; cl_n = 0; SX *body;
    if (!strcmp(sym_name[h], "summary")) { /* (summary NAME f params r post) = the claim (prove NAME params (let r (f params...) post)) */
        if (f->n != 6 || f->kid[2]->k != 1 || f->kid[3]->k != 2 || f->kid[4]->k != 1) die("(summary name f (params) r post)");
        SX *call = xcalloc(1, sizeof *call), *let = xcalloc(1, sizeof *let); int np = f->kid[3]->n;
        call->k = 2; call->n = 1 + np; call->kid = xcalloc(1 + np, sizeof(SX *)); call->kid[0] = f->kid[2];
        for (int i = 0; i < np; i++) { SX *p = f->kid[3]->kid[i]; call->kid[1 + i] = p->k == 2 && p->n == 2 ? p->kid[0] : p; }
        let->k = 2; let->n = 4; let->kid = xcalloc(4, sizeof(SX *)); let->kid[0] = xcalloc(1, sizeof(SX)); let->kid[0]->k = 1; let->kid[0]->sym = S_let;
        let->kid[1] = f->kid[4]; let->kid[2] = call; let->kid[3] = f->kid[5];
        d->kind = D_PROVE; d->sumof = 1 + f->kid[2]->sym; d->np = np; if (np > 6) die("max 6 params");
        for (int i = 0; i < np; i++) { SX *p = f->kid[3]->kid[i]; int ix;
            if (p->k == 2) { if (p->n != 2) die("param: x or (x T)"); d->pty[i] = parse_type(p->kid[1]); p = p->kid[0]; }
            cb_ty = d->pty[i]; conv_bind(p, 0, &ix); }
        d->rty = T_INT; body = let;
    } else if (h == S_def || h == S_prove) { /* params: x (an int) or (x T); (def f params T body) gives a result type, default int */
        if ((f->n != 4 && !(h == S_def && f->n == 5)) || f->kid[2]->k != 2) die("(def name (params) [type] body)");
        d->kind = h == S_def ? D_FN : D_PROVE; d->np = f->kid[2]->n; if (d->np > 6) die("more than 6 parameters: restart to change this definition (it loads as a record of the rest; edits and reloads take 6 at most)");
        for (int i = 0; i < d->np; i++) { SX *p = f->kid[2]->kid[i]; int ix;
            if (p->k == 2) { if (p->n != 2) die("param: x or (x T), as in (def f (n (s bytes)) ...)"); d->pty[i] = parse_type(p->kid[1]); p = p->kid[0]; } else d->unann |= 1u << i;
            if (p->k == 1) d->psym[i] = p->sym; cb_ty = d->pty[i]; conv_bind(p, 0, &ix); }
        d->rty = f->n == 5 ? parse_type(f->kid[3]) : T_INT;
        body = f->kid[f->n - 1];
    } else if (h == S_rec) { /* (rec R (field T) ...): a fixed-layout immutable block [nfields][fields] */
        d->kind = D_REC; d->nf = f->n - 2; d->fname = xmalloc(d->nf * sizeof(int) + 1); d->fty = xmalloc(d->nf * sizeof(int) + 1);
        for (int i = 0; i < d->nf; i++) { SX *p = f->kid[2 + i]; if (p->k != 2 || p->n != 2 || p->kid[0]->k != 1) die("(rec R (field T) ...)");
            d->fname[i] = p->kid[0]->sym; for (int j = 0; j < i; j++) if (d->fname[j] == d->fname[i]) die("duplicate field"); d->fty[i] = parse_type(p->kid[1]); }
        body = NULL;
    } else if (h == S_sum) { /* (sum S (variant (field T) ...) ...): a tagged block [n][tag][fields] */
        d->kind = D_REC; d->nv = f->n - 2; d->vname = xmalloc(d->nv * sizeof(int)); d->vnf = xmalloc(d->nv * sizeof(int));
        d->vfname = xmalloc(d->nv * sizeof(int *)); d->vfty = xmalloc(d->nv * sizeof(int *));
        for (int v = 0; v < d->nv; v++) { SX *p = f->kid[2 + v]; if (p->k != 2 || p->n < 1 || p->kid[0]->k != 1) die("(sum S (variant (field T)...)...)");
            d->vname[v] = p->kid[0]->sym; for (int j = 0; j < v; j++) if (d->vname[j] == d->vname[v]) die("duplicate variant");
            d->vnf[v] = p->n - 1; d->vfname[v] = xmalloc(d->vnf[v] * sizeof(int) + 1); d->vfty[v] = xmalloc(d->vnf[v] * sizeof(int) + 1);
            for (int i = 0; i < d->vnf[v]; i++) { SX *q = p->kid[1 + i]; if (q->k != 2 || q->n != 2 || q->kid[0]->k != 1) die("variant field: (name T)");
                d->vfname[v][i] = q->kid[0]->sym; d->vfty[v][i] = parse_type(q->kid[1]); } }
        body = NULL;
    } else if (h == S_contract) { /* (contract C REQ OUT MOLD): the only way a program reaches another service */
        if (f->n != 5) die("(contract name request-record outcome-sum mold)"); d->kind = D_CONTRACT;
        for (int i = 2; i < 5; i++) { if (f->kid[i]->k != 1) die("contract: names expected"); int before = cl_n; add_dep(f->kid[i]->sym); if (cl_n == before) die("contract: request, outcome and mold must differ"); }
        body = NULL;
    } else if (h == S_test) { if (f->n != 3) die("(test name expr)"); d->kind = D_TEST; body = f->kid[2];
        if (!test_src) test_src = xcalloc(MAXSYM, sizeof(char *)); free(test_src[d->sym]); test_src[d->sym] = strndup(body->src, body->srclen); }
    else if (!strcmp(sym_name[h], "fixture")) { if (f->kid[1]->k != 1) die("(fixture name \"path\")"); db_fixture_parse(d, f);
        d->src = xmalloc(f->srclen + 1); memcpy(d->src, f->src, f->srclen); d->src[f->srclen] = 0; return d; }
    else die("unknown top-level form %s", sym_name[h]);
    d->body = body ? conv(body) : NULL; d->nloc = cur_nloc;
    if (lsp_locals && cur_nloc) { int n = cur_nloc < 4096 ? cur_nloc : 4096; d->lname = xmalloc(n * sizeof(int)); d->lline = xmalloc(n * sizeof(int)); memcpy(d->lname, lsp_lname, n * sizeof(int)); memcpy(d->lline, lsp_lline, n * sizeof(int)); }
    d->ncallees = cl_n; d->callees = xmalloc(cl_n * sizeof(int) + 1); if (cl_n) memcpy(d->callees, cl_buf, cl_n * sizeof(int));
    d->sh = def_hash(d, 0);
    d->src = xmalloc(f->srclen + 1); memcpy(d->src, f->src, f->srclen); d->src[f->srclen] = 0;
    return d;
}

