/* ------------------------------------------------------------ AST */
enum { K_INT, K_LOC, K_CALL, K_PRIM, K_IF, K_LET, K_FOR, K_AND, K_OR };
enum { P_ADD, P_SUB, P_MUL, P_DIV, P_MOD, P_BAND, P_BOR, P_BXOR, P_SHL, P_SHR, P_MIN, P_MAX,
       P_EQ, P_NE, P_LT, P_LE, P_GT, P_GE, P_NEG, P_NOT, NPRIM };
static const char *prim_names[NPRIM] = { "+", "-", "*", "/", "%", "band", "bor", "bxor", "shl", "shr", "min", "max",
                                         "==", "!=", "<", "<=", ">", ">=", "neg", "not" };
static int prim_sym[NPRIM];
static int S_def, S_test, S_prove, S_if, S_let, S_for, S_while, S_and, S_or;
typedef struct Node { u8 k, op; u16 n; int a; i64 v; struct Node **kid; } Node;
static Node *mk(u8 k, int n) { Node *e = xcalloc(1, sizeof *e); e->k = k; e->n = n; if (n) e->kid = xcalloc(n, sizeof(Node *)); return e; }

enum { D_FN, D_TEST, D_PROVE };
typedef struct Def {
    int sym; u8 kind; int np, nloc; Node *body;
    H sh;                 /* shallow hash: body with callees by name */
    H mk; u8 mk_state;    /* Merkle hash: callees by Merkle hash; 0 stale 1 busy 2 ok */
    int *callees; int ncallees;
    void *code[2]; int codelen[2]; /* [0] production, [1] traced */
    int smt_state;        /* solver-side: 0 undefined, 1 defined, -1 outside the fragment */
    struct Def *prev;     /* version this one replaced */
    char *src;
} Def;
static Def *defs[MAXSYM];
static int *rdeps[MAXSYM]; static int nrdeps[MAXSYM], caprdeps[MAXSYM]; /* static callers */

static int env_sym[4096], env_idx[4096], env_n, cur_nloc;
static int *cl_buf; static int cl_n, cl_cap;
static Node *conv(SX *x);
static Node *conv_bind(SX *name, SX *rest, int *idx) {
    if (name->k != 1) die("binder must be a name");
    *idx = cur_nloc++; env_sym[env_n] = name->sym; env_idx[env_n] = *idx; env_n++; (void)rest; return NULL;
}
static Node *conv(SX *x) {
    if (x->k == 0) { Node *e = mk(K_INT, 0); e->v = x->v; return e; }
    if (x->k == 1) {
        for (int i = env_n - 1; i >= 0; i--) if (env_sym[i] == x->sym) { Node *e = mk(K_LOC, 0); e->a = env_idx[i]; return e; }
        if (!strcmp(sym_name[x->sym], "true")) { Node *e = mk(K_INT, 0); e->v = 1; return e; }
        if (!strcmp(sym_name[x->sym], "false")) { Node *e = mk(K_INT, 0); e->v = 0; return e; }
        die("unknown variable %s", sym_name[x->sym]);
    }
    if (!x->n || x->kid[0]->k != 1) die("bad form");
    int h = x->kid[0]->sym;
    if (h == S_if) { if (x->n != 4) die("if takes 3"); Node *e = mk(K_IF, 3); for (int i = 0; i < 3; i++) e->kid[i] = conv(x->kid[i + 1]); return e; }
    if (h == S_and || h == S_or) { if (x->n != 3) die("and/or take 2"); Node *e = mk(h == S_and ? K_AND : K_OR, 2); e->kid[0] = conv(x->kid[1]); e->kid[1] = conv(x->kid[2]); return e; }
    if (h == S_let) {
        if (x->n != 4) die("let takes 3"); Node *e = mk(K_LET, 2); e->kid[0] = conv(x->kid[2]);
        int save = env_n; conv_bind(x->kid[1], 0, &e->a); e->kid[1] = conv(x->kid[3]); env_n = save; return e;
    }
    if (h == S_for || h == S_while) {
        int w = h == S_while; if (x->n != 7 + w) die("for/while arity");
        Node *e = mk(K_FOR, 5);
        e->kid[0] = conv(x->kid[2]); e->kid[1] = conv(x->kid[3]); e->kid[2] = conv(x->kid[5]);
        int save = env_n; conv_bind(x->kid[1], 0, &e->a); int acc; conv_bind(x->kid[4], 0, &acc); e->v = acc;
        e->kid[3] = w ? conv(x->kid[6]) : NULL; e->kid[4] = conv(x->kid[6 + w]); env_n = save; return e;
    }
    for (int p = 0; p < NPRIM; p++) if (prim_sym[p] == h) {
        int ar = (p == P_NEG || p == P_NOT) ? 1 : 2; if (x->n - 1 != ar) die("%s takes %d", prim_names[p], ar);
        Node *e = mk(K_PRIM, ar); e->op = p; for (int i = 0; i < ar; i++) e->kid[i] = conv(x->kid[i + 1]); return e;
    }
    Node *e = mk(K_CALL, x->n - 1); e->a = h;
    for (int i = 1; i < x->n; i++) e->kid[i - 1] = conv(x->kid[i]);
    int seen = 0; for (int i = 0; i < cl_n; i++) if (cl_buf[i] == h) seen = 1;
    if (!seen) { if (cl_n == cl_cap) { cl_cap = cl_cap ? cl_cap * 2 : 16; cl_buf = realloc(cl_buf, cl_cap * sizeof(int)); } cl_buf[cl_n++] = h; }
    return e;
}

/* serialisation for hashing */
static void ser(Buf *b, Node *e, int merkle) {
    u8 hd[4] = { e->k, e->op, (u8)e->n, (u8)(e->n >> 8) }; bput(b, hd, 4);
    if (e->k == K_INT) bput(b, &e->v, 8);
    if (e->k == K_LOC || e->k == K_LET || e->k == K_FOR) bput(b, &e->a, 4);
    if (e->k == K_FOR) bput(b, &e->v, 8);
    if (e->k == K_CALL) {
        if (merkle) { Def *c = defs[e->a]; bput(b, &c->mk, 16); }
        else { int n = strlen(sym_name[e->a]); bput(b, &n, 4); bput(b, sym_name[e->a], n); }
    }
    for (int i = 0; i < e->n; i++) { if (e->kid[i]) ser(b, e->kid[i], merkle); else bput(b, "\xff\xff\xff\xff", 4); }
}
static H def_hash(Def *d, int merkle) {
    Buf b = { 0 }; u8 hd[2] = { d->kind, (u8)d->np }; bput(&b, hd, 2); ser(&b, d->body, merkle);
    H h = hbytes(b.p, b.n); free(b.p); return h;
}
static void merkle(Def *d) {
    if (d->mk_state == 2) return; if (d->mk_state == 1) die("recursion through %s", sym_name[d->sym]);
    d->mk_state = 1; for (int i = 0; i < d->ncallees; i++) merkle(defs[d->callees[i]]);
    d->mk = def_hash(d, 1); d->mk_state = 2;
}
static Def *parse_def(SX *f) {
    if (f->k != 2 || f->n < 3 || f->kid[0]->k != 1) die("top-level form expected");
    int h = f->kid[0]->sym; Def *d = xcalloc(1, sizeof *d);
    if (f->kid[1]->k != 1) die("name expected"); d->sym = f->kid[1]->sym;
    env_n = 0; cur_nloc = 0; cl_n = 0; SX *body;
    if (h == S_def || h == S_prove) {
        if (f->n != 4 || f->kid[2]->k != 2) die("(def name (params) body)");
        d->kind = h == S_def ? D_FN : D_PROVE; d->np = f->kid[2]->n; if (d->np > 6) die("max 6 params");
        for (int i = 0; i < d->np; i++) { int ix; conv_bind(f->kid[2]->kid[i], 0, &ix); }
        body = f->kid[3];
    } else if (h == S_test) { if (f->n != 3) die("(test name expr)"); d->kind = D_TEST; body = f->kid[2]; }
    else die("unknown top-level form %s", sym_name[h]);
    d->body = conv(body); d->nloc = cur_nloc;
    d->ncallees = cl_n; d->callees = xmalloc(cl_n * sizeof(int) + 1); memcpy(d->callees, cl_buf, cl_n * sizeof(int));
    d->sh = def_hash(d, 0);
    d->src = xmalloc(f->srclen + 1); memcpy(d->src, f->src, f->srclen); d->src[f->srclen] = 0;
    return d;
}

