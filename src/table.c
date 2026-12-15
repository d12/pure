/* ------------------------------------------------------------ typed tables and migrations (docs/tables.md)
 * (table T "P" (field int|bytes)... (key f...) (unique IX f...)... (index IX f...)...) and
 * (migration M (from A) (to B) (via F)) expand at load into ordinary definitions: a record T, its codec,
 * get/save/del that keep every index in step in one db value, index lookups and rank-based pages, a
 * consistency check, and claims.  Nothing below the reader changes: the generated forms are type checked,
 * compiled, traced, selected and proved exactly like hand-written ones, so a table costs no new
 * guarantee.  The expansion is a pure function of the form's text (its layout hash too), so the
 * definitions' hashes are as stable as the source.
 * Keys (lib/table.pure encodings, all inside [P\0, P\3) so tables never overlap):
 *   P \0 pk                          -> row value (non-key fields: 8-byte ints and lengths, then contents)
 *   P \1 x vals                      -> pk   (unique index number x, one byte from 1)
 *   P \1 x vals pk                   -> ""   (index; has-many is the range of one vals)
 *   P \2 "l" -> 16-byte layout hash  P \2 "s" -> highest pk saved (ids are never reused) */
#define TB_MAXF 96
#define TB_MAXI 32
#define TB_MAXC 32
enum { CK_LEN, CK_RANGE, CK_PRESENT, CK_CHARS, CK_FN, CK_FNDB, CK_REF };
enum { HAS_CASCADE, HAS_NULLIFY, HAS_RESTRICT };
typedef struct { int sym; char pre[64]; int nf, fsym[TB_MAXF], fty[TB_MAXF]; int npk, pk[6]; int ni, iuniq[TB_MAXI], isrch[TB_MAXI], irol[TB_MAXI], ispec[TB_MAXI], rns[TB_MAXI], rsum[TB_MAXI][8], rord[TB_MAXI], rdis[TB_MAXI], isym[TB_MAXI], inf[TB_MAXI], ifl[TB_MAXI][6]; H layout; int retired;
    int nc, csym[TB_MAXC], ckind[TB_MAXC], cf[TB_MAXC], cfn[TB_MAXC]; i64 clo[TB_MAXC], chi[TB_MAXC]; u8 cset[TB_MAXC][32];
    int fenc[TB_MAXF], fopt[TB_MAXF], nek; char ekey[4][64]; int nh, hch[8], hnm[8], hmode[8]; } Table; /* fenc: 0, or 1 + the index in ekey of the key an encrypted field is under */
typedef struct { int sym, from, to, via, vnp; long batch; } Migr;
static Table tbls[256]; static int ntbls; static Migr migrs[256]; static int nmigrs;
static int tb_editing, tb_pending = -1; /* pure session: a (table ...) edit expands into a scratch slot, kept by tb_commit only if the edit is accepted */
static Table *table_named(int sym) { for (int i = 0; i < ntbls; i++) if (tbls[i].sym == sym) return &tbls[i]; return NULL; }
static void tb_lit(Buf *b, const char *s, int n) { /* a Pure string literal for any bytes */
    bput(b, "\"", 1); for (int i = 0; i < n; i++) { u8 c = s[i]; if (c >= 32 && c < 127 && c != '"' && c != '\\') bput(b, &c, 1); else bprintf(b, "\\x%02x", c); } bput(b, "\"", 1);
}
static void tb_pre(Buf *b, Table *t, int tag, const char *rest, int nrest) { char k[160]; int n = strlen(t->pre); memcpy(k, t->pre, n); k[n++] = tag; memcpy(k + n, rest, nrest); tb_lit(b, k, n + nrest); }
/* an index is named in its keys by its position, one byte: keys of different indexes differ at a fixed offset,
 * which the solver sees at once (names there made a two-unique-index save-finds claim time out) */
static void tb_ixp(Buf *b, Table *t, int x) { char k[1] = { (char)(x + 1) }; tb_pre(b, t, 1, k, 1); }
enum { TB_OI = -2, TB_OB = -3 }; /* optional fields while parsing (fty); fopt after: 1 option<int>, 2 option<bytes> */
static int tb_field(Table *t, int sym) { for (int i = 0; i < t->nf; i++) if (t->fsym[i] == sym) return i; return -1; }
static int tb_ispk(Table *t, int f) { for (int i = 0; i < t->npk; i++) if (t->pk[i] == f) return i; return -1; }
static const char *tn(Table *t) { return sym_name[t->sym]; }
/* (table.cat (table.cat a b) c)... over n parts emitted by part(i) */
static void tb_enc_val(Buf *b, Table *t, int f, const char *x) { /* order-preserving key encoding of field f's value x */
    /* an optional value: none is \0, a value is \1 and its key: none sorts first, and the first byte tells how the rest reads */
    if (t->fopt[f]) bprintf(b, "(case %s %s (none () \"\\x00\") (some (v) (table.cat \"\\x01\" (table.key-%s v))))", t->fopt[f] == 1 ? "option<int>" : "option<bytes>", x, t->fopt[f] == 1 ? "int" : "bytes");
    else bprintf(b, t->fty[f] == T_INT ? "(table.key-int %s)" : "(table.key-bytes %s)", x);
}
static void bputs_(Buf *b, const char *s) { bput(b, s, strlen(s)); }
static void tb_cats(Buf *b, int n) { for (int i = 1; i < n; i++) bprintf(b, "(table.cat "); }
/* (check NAME RULE): a validation, enforced by every save (docs/tables.md, Validations).  RULE is (len f lo hi) on a
 * bytes field, (range f lo hi) on an int field, (present f) (a byte that is not ASCII whitespace), (chars f "a-z0-9_")
 * (every byte in the set; x-y is a range), (fn F) with F ((r T)) int, or (fn-db F) with F ((d db) (r T)) int. */
static void tb_check(Table *t, SX *c) {
    if (t->nc == TB_MAXC) die("table %s: at most %d checks", tn(t), TB_MAXC);
    if (c->n != 3 || c->kid[1]->k != 1 || c->kid[2]->k != 2 || c->kid[2]->n < 2 || c->kid[2]->kid[0]->k != 1) die("table %s: (check name (len f lo hi)|(range f lo hi)|(present f)|(chars f \"set\")|(fn F)|(fn-db F))", tn(t));
    int x = t->nc, ns = c->kid[1]->sym; SX *r = c->kid[2]; const char *k = sym_name[r->kid[0]->sym];
    for (int i = 0; i < x; i++) if (t->csym[i] == ns) die("table %s: check %s repeated", tn(t), sym_name[ns]);
    if (strlen(sym_name[ns]) > 48) die("table %s: check name too long", tn(t));
    t->csym[x] = ns; t->cf[x] = -1;
    if (!strcmp(k, "fn") || !strcmp(k, "fn-db")) { if (r->n != 2 || r->kid[1]->k != 1) die("table %s: check %s: (%s F)", tn(t), sym_name[ns], k); t->ckind[x] = k[2] ? CK_FNDB : CK_FN; t->cfn[x] = r->kid[1]->sym; t->nc++; return; }
    int f = r->kid[1]->k == 1 ? tb_field(t, r->kid[1]->sym) : -1; if (f < 0) die("table %s: check %s names an unknown field", tn(t), sym_name[ns]); t->cf[x] = f;
    if (!strcmp(k, "len") || !strcmp(k, "range")) { int L = k[0] == 'l';
        if (r->n != 4 || r->kid[2]->k != 0 || r->kid[3]->k != 0) die("table %s: check %s: (%s f lo hi) with integer bounds", tn(t), sym_name[ns], k);
        if (t->fty[f] != (L ? T_BYTES : T_INT)) die("table %s: check %s: %s applies to %s fields", tn(t), sym_name[ns], k, L ? "bytes" : "int");
        t->ckind[x] = L ? CK_LEN : CK_RANGE; t->clo[x] = r->kid[2]->v; t->chi[x] = r->kid[3]->v; }
    else if (!strcmp(k, "present")) { if (r->n != 2 || t->fty[f] != T_BYTES) die("table %s: check %s: (present f) on a bytes field", tn(t), sym_name[ns]); t->ckind[x] = CK_PRESENT; }
    else if (!strcmp(k, "chars")) { if (r->n != 3 || r->kid[2]->k != 3 || t->fty[f] != T_BYTES) die("table %s: check %s: (chars f \"set\") on a bytes field", tn(t), sym_name[ns]);
        t->ckind[x] = CK_CHARS; const u8 *q = r->kid[2]->str; int n = r->kid[2]->v;
        for (int i = 0; i < n; i++) { int a = q[i], b = a; if (i + 2 < n && q[i + 1] == '-') { b = q[i + 2]; i += 2; } if (b < a) die("table %s: check %s: range %c-%c is empty", tn(t), sym_name[ns], a, b); for (int ch = a; ch <= b; ch++) t->cset[x][ch >> 3] |= 1 << (ch & 7); } }
    else die("table %s: check %s: unknown rule %s (len, range, present, chars, fn, fn-db)", tn(t), sym_name[ns], k);
    t->nc++;
}
static void tb_rollup(Table *t, SX *c);
/* (references NAME f T [optional]): int field f holds the key of a row of table T (single int key).  It is a check named
 * NAME (save answers invalid NAME unless T has the row; with optional, 0 means none) and an index named NAME on f (C.NAME.count,
 * nth, before, after: the rows naming one parent), plus what T's (has C NAME ...) clauses call on delete. */
static void tb_ref(Table *t, SX *c) {
    if (c->n < 4 || c->n > 5 || c->kid[1]->k != 1 || c->kid[2]->k != 1 || c->kid[3]->k != 1 || (c->n == 5 && (c->kid[4]->k != 1 || strcmp(sym_name[c->kid[4]->sym], "optional"))))
        die("table %s: (references name f T) or (references name f T optional)", tn(t));
    int ns = c->kid[1]->sym; const char *N = sym_name[ns];
    if (strlen(N) > 48) die("table %s: reference name too long", tn(t));
    int f = tb_field(t, c->kid[2]->sym); if (f < 0 || t->fty[f] != T_INT) die("table %s: references %s: f is an int field declared before it", tn(t), N);
    if (t->nc == TB_MAXC) die("table %s: at most %d checks", tn(t), TB_MAXC); if (t->ni == TB_MAXI) die("table %s: at most %d indexes", tn(t), TB_MAXI);
    for (int i = 0; i < t->nc; i++) if (t->csym[i] == ns) die("table %s: check %s repeated", tn(t), N);
    for (int i = 0; i < t->ni; i++) if (t->isym[i] == ns) die("table %s: index %s repeated", tn(t), N);
    int x = t->nc++; t->csym[x] = ns; t->ckind[x] = CK_REF; t->cf[x] = f; t->cfn[x] = c->kid[3]->sym; t->clo[x] = c->n == 5;
    int i = t->ni++; t->isym[i] = ns; t->inf[i] = 1; t->ifl[i][0] = f;
}
static void tb_parse(SX *f, Table *t) {
    memset(t, 0, sizeof *t);
    if (f->n < 4 || f->kid[1]->k != 1 || f->kid[2]->k != 3) die("(table name \"prefix\" (field int|bytes)... (key f...) (unique ix f...)... (index ix f...)...)");
    t->sym = f->kid[1]->sym; SX *p = f->kid[2];
    if (p->v < 1 || p->v > 32) die("table %s: prefix of 1 to 32 bytes", tn(t));
    for (int i = 0; i < p->v; i++) if (p->str[i] < 32 || p->str[i] > 126) die("table %s: prefix bytes are printable ASCII", tn(t));
    memcpy(t->pre, p->str, p->v);
    if (!tb_editing) for (int i = 0; i < ntbls; i++) if (tbls[i].sym == t->sym) die("table %s is already declared", tn(t));
    for (int i = 3; i < f->n; i++) { SX *c = f->kid[i]; if (c->k != 2 || c->n < 2 || c->kid[0]->k != 1) die("table %s: clause (field T), (key f...), (unique ix f...) or (index ix f...)", tn(t));
        const char *h = sym_name[c->kid[0]->sym];
        if (!strcmp(h, "key")) { if (t->npk) die("table %s: one key clause", tn(t)); if (c->n - 1 > 5) die("table %s: at most 5 key fields", tn(t));
            for (int j = 1; j < c->n; j++) { int fi = c->kid[j]->k == 1 ? tb_field(t, c->kid[j]->sym) : -1; if (fi < 0 || t->fty[fi] != T_INT) die("table %s: key fields are int fields declared before the key clause", tn(t));
                if (tb_ispk(t, fi) >= 0) die("table %s: key field repeated", tn(t)); t->pk[t->npk++] = fi; } }
        else if (!strcmp(h, "check")) tb_check(t, c);
        else if (!strcmp(h, "encrypted")) { /* (encrypted "KEY" f...): bytes fields stored encrypted under the runtime's key KEY (docs/encryption.md) */
            if (c->n < 3 || c->kid[1]->k != 3 || c->kid[1]->v < 1 || c->kid[1]->v > 63) die("table %s: (encrypted \"key-name\" f...)", tn(t));
            int e = -1; for (int j = 0; j < t->nek; j++) if ((int)strlen(t->ekey[j]) == c->kid[1]->v && !memcmp(t->ekey[j], c->kid[1]->str, c->kid[1]->v)) e = j;
            if (e < 0) { if (t->nek == 4) die("table %s: at most 4 encryption keys", tn(t)); e = t->nek++; memcpy(t->ekey[e], c->kid[1]->str, c->kid[1]->v); }
            for (int j = 2; j < c->n; j++) { int fi = c->kid[j]->k == 1 ? tb_field(t, c->kid[j]->sym) : -1;
                if (fi < 0 || t->fty[fi] != T_BYTES || tb_ispk(t, fi) >= 0) die("table %s: encrypted fields are bytes fields declared before the clause", tn(t));
                if (t->fenc[fi]) die("table %s: field %s encrypted twice", tn(t), sym_name[t->fsym[fi]]); t->fenc[fi] = 1 + e; } }
        else if (!strcmp(h, "rollup")) tb_rollup(t, c);
        else if (!strcmp(h, "references")) tb_ref(t, c);
        else if (!strcmp(h, "has")) { /* (has C NAME cascade|nullify|restrict): what deleting a row does to C's rows whose reference NAME names it */
            if (t->nh == 8) die("table %s: at most 8 has clauses", tn(t));
            if (c->n != 4 || c->kid[1]->k != 1 || c->kid[2]->k != 1 || c->kid[3]->k != 1) die("table %s: (has C name cascade|nullify|restrict)", tn(t));
            const char *m = sym_name[c->kid[3]->sym]; int h = !strcmp(m, "cascade") ? HAS_CASCADE : !strcmp(m, "nullify") ? HAS_NULLIFY : !strcmp(m, "restrict") ? HAS_RESTRICT : -1;
            if (h < 0) die("table %s: has %s: cascade, nullify or restrict, not %s", tn(t), sym_name[c->kid[2]->sym], m);
            /* T.del would call C.NAME.drop-all, which calls T.del: no recursion, so a tree of rows is deleted level by level by the app */
            if (h == HAS_CASCADE && c->kid[1]->sym == t->sym) die("table %s: has %s: a table cannot cascade into itself (Pure has no recursion); use nullify or restrict", tn(t), sym_name[c->kid[2]->sym]);
            t->hch[t->nh] = c->kid[1]->sym; t->hnm[t->nh] = c->kid[2]->sym; t->hmode[t->nh++] = h; }
        else if (!strcmp(h, "unique") || !strcmp(h, "index") || !strcmp(h, "search")) { if (t->ni == TB_MAXI) die("table %s: at most %d indexes", tn(t), TB_MAXI); int x = t->ni++;
            t->iuniq[x] = h[0] == 'u'; t->isrch[x] = t->ispec[x] = h[0] == 's'; if (c->n < 3 || c->kid[1]->k != 1) die("table %s: (%s ix f...)", tn(t), h); t->isym[x] = c->kid[1]->sym;
            if (strlen(sym_name[t->isym[x]]) > 48) die("table %s: index name too long", tn(t));
            for (int j = 0; j < x; j++) if (t->isym[j] == t->isym[x]) die("table %s: index %s repeated", tn(t), sym_name[t->isym[x]]);
            t->inf[x] = c->n - 2; if (t->inf[x] > 4) die("table %s: at most 4 fields per index", tn(t));
            for (int j = 2; j < c->n; j++) { int fi = c->kid[j]->k == 1 ? tb_field(t, c->kid[j]->sym) : -1; if (fi < 0) die("table %s: index %s names an unknown field", tn(t), sym_name[t->isym[x]]);
                if (t->fty[fi] < 0 && t->isrch[x]) die("table %s: search %s names optional field %s (search an int or bytes field)", tn(t), sym_name[t->isym[x]], sym_name[t->fsym[fi]]); t->ifl[x][j - 2] = fi; } }
        else { if (c->n != 2 || c->kid[1]->k != 1) die("table %s: field (name int) or (name bytes)", tn(t));
            if (t->npk || t->ni || t->nc || t->nek) die("table %s: fields come before the key, index and check clauses", tn(t));
            /* option<int> / option<bytes> (lib/list.pure): a value or none, no sentinel.  Parsed as TB_OI/TB_OB so that every clause
             * that wants an int or bytes field refuses it; table_expand stores it as a bytes field (docs/tables.md, Optional fields) */
            const char *tyn = sym_name[c->kid[1]->sym]; int oi = !strcmp(tyn, "option<int>"), ob = !strcmp(tyn, "option<bytes>");
            if ((oi || ob) && !defs[c->kid[1]->sym]) die("table %s: field %s: %s needs lib/list.pure loaded before the table", tn(t), h, tyn);
            int ty = oi ? TB_OI : ob ? TB_OB : parse_type(c->kid[1]); if (ty != T_INT && ty != T_BYTES && ty != TB_OI && ty != TB_OB) die("table %s: field %s: only int, bytes, option<int> and option<bytes> fields", tn(t), h);
            if (tb_field(t, c->kid[0]->sym) >= 0) die("table %s: duplicate field %s", tn(t), h); if (t->nf == TB_MAXF) die("table %s: at most %d fields", tn(t), TB_MAXF);
            t->fsym[t->nf] = c->kid[0]->sym; t->fty[t->nf++] = ty; } }
    if (!t->npk) die("table %s: needs (key f...)", tn(t));
    /* (search IX s... f...): int fields first scope the search (rows are found within one value of each), then the
     * bytes fields whose text is searched (docs/search.md) */
    for (int x = 0; x < t->ni; x++) if (t->isrch[x]) { int j = 0, ns = 0; const char *I = sym_name[t->isym[x]];
        if (t->npk != 1) die("table %s: search %s: a search index needs a single int key", tn(t), I);
        while (j < t->inf[x] && t->fty[t->ifl[x][j]] == T_INT) j++, ns++;
        if (j == t->inf[x]) die("table %s: search %s: name at least one bytes field to search", tn(t), I);
        for (; j < t->inf[x]; j++) if (t->fty[t->ifl[x][j]] != T_BYTES) die("table %s: search %s: int fields (the scope) come before the bytes fields", tn(t), I);
        if (ns > 3) die("table %s: search %s: at most 3 scope fields", tn(t), I); }
    /* an index entry's key holds its values in the clear, so an encrypted field cannot be indexed, searched or summed */
    for (int x = 0; x < t->ni; x++) { for (int j = 0; j < t->inf[x]; j++) if (t->fenc[t->ifl[x][j]]) die("table %s: index %s names encrypted field %s: its keys would hold the plaintext", tn(t), sym_name[t->isym[x]], sym_name[t->fsym[t->ifl[x][j]]]);
        if (t->irol[x]) for (int j = 0; j < t->rns[x]; j++) if (t->fenc[t->rsum[x][j]]) die("table %s: rollup %s sums an encrypted field", tn(t), sym_name[t->isym[x]]); }
    for (int x = 0; x < t->ni; x++) if (t->inf[x] + (t->iuniq[x] ? 0 : t->npk) > 6) die("table %s: index %s: its fields plus (for a non-unique index) the key fields exceed 6", tn(t), sym_name[t->isym[x]]);
    /* the layout: everything that decides which bytes a row and its index entries occupy */
    Buf l = { 0 }; bprintf(&l, "pure-table-2 %s", t->pre); bput(&l, "", 1);
    for (int i = 0; i < t->nf; i++) bprintf(&l, "f %s %d;", sym_name[t->fsym[i]], t->fty[i]);
    for (int i = 0; i < t->npk; i++) bprintf(&l, "k %d;", t->pk[i]);
    for (int x = 0; x < t->ni; x++) { bprintf(&l, "%c %s", t->irol[x] ? 'r' : t->isrch[x] ? 's' : t->iuniq[x] ? 'u' : 'i', sym_name[t->isym[x]]); for (int j = 0; j < t->inf[x]; j++) bprintf(&l, " %d", t->ifl[x][j]);
        if (t->irol[x]) { bprintf(&l, " s"); for (int j = 0; j < t->rns[x]; j++) bprintf(&l, " %d", t->rsum[x][j]); bprintf(&l, " o %d", t->rord[x]); if (t->rdis[x]) bprintf(&l, " d %d", t->rdis[x] - 1); } bput(&l, ";", 1); }
    for (int i = 0; i < t->nf; i++) if (t->fenc[i]) bprintf(&l, "e %d %s;", i, t->ekey[t->fenc[i] - 1]); /* only when present: earlier layouts keep their hashes */
    t->layout = hbytes(l.p, l.n); free(l.p);
}
/* parameter lists and argument lists naming the key fields / an index's fields */
static void tb_names(Buf *b, Table *t, const int *fl, int n, const char *pfx) { for (int i = 0; i < n; i++) bprintf(b, " %s%s", pfx, sym_name[t->fsym[fl[i]]]); }
static void tb_params(Buf *b, Table *t, const int *fl, int n) { for (int i = 0; i < n; i++) bprintf(b, t->fopt[fl[i]] ? " (%s %s)" : t->fty[fl[i]] == T_INT ? " %s" : " (%s bytes)", sym_name[t->fsym[fl[i]]], t->fopt[fl[i]] == 1 ? "option<int>" : "option<bytes>"); }
static int tb_hasopt(Table *t, const int *fl, int n) { for (int i = 0; i < n; i++) if (t->fopt[fl[i]]) return 1; return 0; }
static void tb_anynone(Buf *b, Table *t, const int *fl, int n) { /* some optional field of r among fl is none */
    int k = 0; for (int i = 0; i < n; i++) if (t->fopt[fl[i]]) k++; for (int i = 1; i < k; i++) bprintf(b, "(or ");
    k = 0; for (int i = 0; i < n; i++) if (t->fopt[fl[i]]) { bprintf(b, "(not (option.is-some<%s> (. %s %s r)))", t->fopt[fl[i]] == 1 ? "int" : "bytes", tn(t), sym_name[t->fsym[fl[i]]]); if (k++) bput(b, ")", 1); }
}
static void tb_fields_of(Buf *b, Table *t, const int *fl, int n, const char *r) { for (int i = 0; i < n; i++) bprintf(b, " (. %s %s %s)", tn(t), sym_name[t->fsym[fl[i]]], r); }
/* encoding of values named by args (each a printf %s of the field name): cat of key encodings */
static void tb_encs_raw(Buf *b, Table *t, const int *fl, int n, const char *r, int rawlast) { /* rawlast: a bytes value that ends the key needs no length */
    if (!n) { bput(b, "\"\"", 2); return; }
    tb_cats(b, n); for (int i = 0; i < n; i++) { char x[512]; if (r) snprintf(x, sizeof x, "(. %s %s %s)", tn(t), sym_name[t->fsym[fl[i]]], r); else snprintf(x, sizeof x, "%s", sym_name[t->fsym[fl[i]]]);
        if (rawlast && i == n - 1 && t->fopt[fl[i]] == 2) bprintf(b, "(case option<bytes> %s (none () \"\\x00\") (some (v) (table.cat \"\\x01\" v)))", x);
        else if (rawlast && i == n - 1 && t->fty[fl[i]] == T_BYTES && !t->fopt[fl[i]]) bputs_(b, x); else tb_enc_val(b, t, fl[i], x); if (i) bput(b, ")", 1); }
}
static void tb_encs(Buf *b, Table *t, const int *fl, int n, const char *r) { tb_encs_raw(b, t, fl, n, r, 0); }
/* validations: T.rule (one variant per check, in declaration order), T.ok.NAME per check, T.ok all of them */
static void tb_checks(Buf *o, Table *t) {
    const char *T = tn(t); bprintf(o, "(sum %s.rule", T); for (int x = 0; x < t->nc; x++) bprintf(o, " (%s)", sym_name[t->csym[x]]); bprintf(o, ")\n");
    bprintf(o, "(def %s.rule-name ((w %s.rule)) bytes (case %s.rule w", T, T, T); for (int x = 0; x < t->nc; x++) bprintf(o, " (%s () \"%s\")", sym_name[t->csym[x]], sym_name[t->csym[x]]); bprintf(o, "))\n");
    bprintf(o, "(def %s.rule-index ((w %s.rule)) (case %s.rule w", T, T, T); for (int x = 0; x < t->nc; x++) bprintf(o, " (%s () %d)", sym_name[t->csym[x]], x + 1); bprintf(o, "))\n");
    for (int x = 0; x < t->nc; x++) { char fx[160] = ""; if (t->cf[x] >= 0) snprintf(fx, sizeof fx, "(. %s %s r)", T, sym_name[t->fsym[t->cf[x]]]);
        bprintf(o, "(def %s.ok.%s ((d db) (r %s)) ", T, sym_name[t->csym[x]], T);
        switch (t->ckind[x]) {
        case CK_LEN: bprintf(o, "(let n (len %s) (and (>= n %lld) (<= n %lld)))", fx, (long long)t->clo[x], (long long)t->chi[x]); break;
        case CK_RANGE: bprintf(o, "(let v %s (and (>= v %lld) (<= v %lld)))", fx, (long long)t->clo[x], (long long)t->chi[x]); break;
        case CK_PRESENT: bprintf(o, "(table.present %s)", fx); break;
        case CK_CHARS: bprintf(o, "(table.all-in %s ", fx); tb_lit(o, (char *)t->cset[x], 32); bprintf(o, ")"); break;
        case CK_FN: bprintf(o, "(!= (%s r) 0)", sym_name[t->cfn[x]]); break;
        case CK_FNDB: bprintf(o, "(!= (%s d r) 0)", sym_name[t->cfn[x]]); break;
        case CK_REF: bprintf(o, t->clo[x] ? "(let v %s (or (== v 0) (%s.has d v)))" : "(%s.has d %s)", t->clo[x] ? fx : sym_name[t->cfn[x]], t->clo[x] ? sym_name[t->cfn[x]] : fx); break; }
        bprintf(o, ")\n"); }
    bprintf(o, "(def %s.ok ((d db) (r %s)) ", T, T); for (int x = 1; x < t->nc; x++) bprintf(o, "(and "); for (int x = 0; x < t->nc; x++) { bprintf(o, "(%s.ok.%s d r)", T, sym_name[t->csym[x]]); if (x) bput(o, ")", 1); } bprintf(o, ")\n");
}
/* (search IX s... f...): the index's keys are P \1 x \0 pk -> be64(#trigrams) doc (the fields folded, lib/search.pure) and
 * P \1 x \1 s... g pk -> "" for each trigram g of the doc.  The doc entry lets a query check a candidate with one read
 * and lets an update or delete find the trigrams to remove without the old row's text. */
static void tb_search(Buf *o, Table *t, int x) {
    const char *T = tn(t), *I = sym_name[t->isym[x]]; int n = t->inf[x], ns = 0; const int *fl = t->ifl[x];
    while (ns < n && t->fty[fl[ns]] == T_INT) ns++;
    char k0[2] = { (char)(x + 1), 0 }, k1[2] = { (char)(x + 1), 1 }, k2[1] = { (char)(x + 2) };
    bprintf(o, "(def %s.%s.dpre () bytes ", T, I); tb_pre(o, t, 1, k0, 2); bprintf(o, ")\n");
    bprintf(o, "(def %s.%s.gpre (", T, I); tb_params(o, t, fl, ns); bprintf(o, ") bytes (table.cat "); tb_pre(o, t, 1, k1, 2); bput(o, " ", 1); tb_encs(o, t, fl, ns, NULL); bprintf(o, "))\n");
    bprintf(o, "(def %s.%s.gpre-of ((r %s)) bytes (%s.%s.gpre", T, I, T, T, I); tb_fields_of(o, t, fl, ns, "r"); bprintf(o, "))\n");
    bprintf(o, "(def %s.%s.doc ((r %s)) bytes (search.doc (arr %d i ", T, I, T, n - ns);
    for (int j = ns; j < n; j++) { if (j + 1 < n) bprintf(o, "(if (== i %d) ", j - ns); bprintf(o, "(. %s %s r)", T, sym_name[t->fsym[fl[j]]]); if (j + 1 < n) bput(o, " ", 1); }
    for (int j = ns + 1; j < n; j++) bput(o, ")", 1); bprintf(o, ")))\n");
    bprintf(o, "(def %s.%s.drop ((d db) (r %s)) db (search.drop d (%s.%s.gpre-of r) (%s.%s.dpre) (%s.pk-of r)))\n", T, I, T, T, I, T, I, T);
    /* an update that keeps the text and the scope keeps every entry: only a changed doc rewrites them */
    bprintf(o, "(def %s.%s.reindex ((d db) had (o %s) (r %s)) db (let doc (%s.%s.doc r) (let pk (%s.pk-of r)\n  (if (and had ", T, I, T, T, T, I, T);
    for (int j = 0; j < ns; j++) { const char *f = sym_name[t->fsym[fl[j]]]; bprintf(o, "(and (== (. %s %s o) (. %s %s r)) ", T, f, T, f); }
    bprintf(o, "(bytes-same (search.doc-of (db-get d (table.cat (%s.%s.dpre) pk) \"\")) doc)", T, I); for (int j = 0; j < ns; j++) bput(o, ")", 1);
    bprintf(o, ") d\n    (search.add (if had (search.drop d (%s.%s.gpre-of o) (%s.%s.dpre) pk) d) (%s.%s.gpre-of r) (%s.%s.dpre) pk doc)))))\n", T, I, T, I, T, I, T, I);
    bprintf(o, "(def %s.%s.row-ok ((d db) (r %s)) (search.row-ok d (%s.%s.gpre-of r) (%s.%s.dpre) (%s.pk-of r) (%s.%s.doc r)))\n", T, I, T, T, I, T, I, T, T, I);
    bprintf(o, "(def %s.%s.counts ((d db) n) (and (== n (table.span d (%s.%s.dpre) 8)) (== (search.entries d (%s.%s.dpre) n) (- (db-rank d ", T, I, T, I, T, I);
    tb_pre(o, t, 1, k2, 1); bprintf(o, ") (db-rank d "); tb_pre(o, t, 1, k1, 2); bprintf(o, ")))))\n");
    /* queries */
    bprintf(o, "(def %s.%s.hits ((d db)", T, I); tb_params(o, t, fl, ns); bprintf(o, " (q bytes)) (arr search.hit) (search.hits d (%s.%s.gpre", T, I); tb_names(o, t, fl, ns, ""); bprintf(o, ") (%s.%s.dpre) q))\n", T, I);
    bprintf(o, "(def %s.%s.words ((d db)", T, I); tb_params(o, t, fl, ns); bprintf(o, " (q bytes)) (arr search.hit) (search.hits-words d (%s.%s.gpre", T, I); tb_names(o, t, fl, ns, ""); bprintf(o, ") (%s.%s.dpre) q))\n", T, I);
    bprintf(o, "(def %s.%s.count ((d db)", T, I); tb_params(o, t, fl, ns); bprintf(o, " (q bytes)) (len (%s.%s.hits d", T, I); tb_names(o, t, fl, ns, ""); bprintf(o, " q)))\n");
    bprintf(o, "(def %s.%s.find ((d db)", T, I); tb_params(o, t, fl, ns); bprintf(o, " (q bytes) limit) (arr %s) (let h (%s.%s.hits d", T, T, I); tb_names(o, t, fl, ns, "");
    bprintf(o, " q) (arr (min (max 0 limit) (len h)) i (%s.get d (. search.hit id (get h i (new search.hit 0 0)))))))\n", T);
    bprintf(o, "(def %s.%s.similar ((d db)", T, I); tb_params(o, t, fl, ns); bprintf(o, " (q bytes) least limit) (arr search.hit) (search.similar d (%s.%s.gpre", T, I); tb_names(o, t, fl, ns, ""); bprintf(o, ") (%s.%s.dpre) q least limit))\n", T, I);
}
/* (rollup NAME (by f...) (sum g...) (order count|g)): a row count and int sums per group of rows sharing the by fields,
 * kept in step by save and del (docs/tables.md, Rollups).  With order, the groups sharing all but the last by field are
 * also kept sorted by that aggregate, largest first, ties by the last by field: a leaderboard. */
static void tb_rollup(Table *t, SX *c) {
    if (t->ni == TB_MAXI) die("table %s: at most %d indexes", tn(t), TB_MAXI);
    if (c->n < 3 || c->kid[1]->k != 1) die("table %s: (rollup name (by f...) (sum g...) (order count|g))", tn(t));
    int x = t->ni++; t->isym[x] = c->kid[1]->sym; t->irol[x] = t->ispec[x] = 1; t->rord[x] = -1; const char *R = sym_name[t->isym[x]];
    if (strlen(R) > 48) die("table %s: rollup name too long", tn(t));
    for (int j = 0; j < x; j++) if (t->isym[j] == t->isym[x]) die("table %s: index %s repeated", tn(t), R);
    SX *ord = NULL;
    for (int i = 2; i < c->n; i++) { SX *k = c->kid[i]; if (k->k != 2 || k->n < 2 || k->kid[0]->k != 1) die("table %s: rollup %s: (by f...), (sum g...) or (order count|g)", tn(t), R);
        const char *h = sym_name[k->kid[0]->sym];
        if (!strcmp(h, "order")) { if (k->n != 2 || k->kid[1]->k != 1) die("table %s: rollup %s: (order count) or (order g)", tn(t), R); ord = k->kid[1]; continue; }
        if (!strcmp(h, "distinct")) { int fi = k->n == 2 && k->kid[1]->k == 1 ? tb_field(t, k->kid[1]->sym) : -1; /* COUNT(DISTINCT g) per group */
            if (fi < 0 || t->fty[fi] != T_INT || t->rdis[x]) die("table %s: rollup %s: one (distinct g) with g an int field", tn(t), R); t->rdis[x] = fi + 1; continue; }
        int by = !strcmp(h, "by"); if (!by && strcmp(h, "sum")) die("table %s: rollup %s: unknown clause %s", tn(t), R, h);
        for (int j = 1; j < k->n; j++) { int fi = k->kid[j]->k == 1 ? tb_field(t, k->kid[j]->sym) : -1;
            if (fi < 0 || t->fty[fi] != T_INT) die("table %s: rollup %s: %s names int fields", tn(t), R, h);
            const char *fn = sym_name[t->fsym[fi]]; if (!by && (!strcmp(fn, "key") || !strcmp(fn, "count") || !strcmp(fn, "distinct"))) die("table %s: rollup %s: a summed field cannot be named key, count or distinct", tn(t), R);
            if (by) { if (t->inf[x] == 4) die("table %s: rollup %s: at most 4 by fields", tn(t), R); t->ifl[x][t->inf[x]++] = fi; }
            else { if (t->rns[x] == 8) die("table %s: rollup %s: at most 8 sums", tn(t), R); t->rsum[x][t->rns[x]++] = fi; } } }
    if (!t->inf[x]) die("table %s: rollup %s: needs (by f...)", tn(t), R);
    if (ord) { const char *o = sym_name[ord->sym]; if (!strcmp(o, "count")) t->rord[x] = 0; else if (!strcmp(o, "distinct") && t->rdis[x]) t->rord[x] = t->rns[x] + 1;
        else { for (int j = 0; j < t->rns[x]; j++) if (!strcmp(o, sym_name[t->fsym[t->rsum[x][j]]])) t->rord[x] = j + 1;
            if (t->rord[x] < 0) die("table %s: rollup %s: order by count, distinct or one of its sums", tn(t), R); } }
}
/* Keys, inside the index range P \1 x:  P \1 x \0 by... -> be64 count, be64 sum...  (a group with no rows has no key)
 * and with order:  P \1 x \1 by-but-last desc(value) last -> ""  (desc(v) = key-int(~v): larger values sort first),
 * and with (distinct g):  P \1 x \2 by... g -> be64 rows of the group with that g. */
#define RS(j) ((j) < ns ? sym_name[t->fsym[t->rsum[x][j]]] : "distinct") /* the group's j-th value after count: a sum, or the distinct count */
static void tb_rollup_gen(Buf *o, Table *t, int x) {
    const char *T = tn(t), *R = sym_name[t->isym[x]]; int n = t->inf[x], np = n - 1, ns = t->rns[x], dis = t->rdis[x] - 1, NS = ns + (dis >= 0); const int *fl = t->ifl[x]; const char *L = sym_name[t->fsym[fl[n - 1]]];
    char k0[2] = { (char)(x + 1), 0 }, k1[2] = { (char)(x + 1), 1 }, k2[1] = { (char)(x + 2) };
    bprintf(o, "(rec %s.%s (key int) (count int)", T, R); for (int j = 0; j < NS; j++) bprintf(o, " (%s int)", RS(j)); bprintf(o, ")\n");
    bprintf(o, "(def %s.%s.gpre (", T, R); tb_params(o, t, fl, np); bprintf(o, ") bytes (table.cat "); tb_pre(o, t, 1, k0, 2); bput(o, " ", 1); tb_encs(o, t, fl, np, NULL); bprintf(o, "))\n");
    bprintf(o, "(def %s.%s.opre (", T, R); tb_params(o, t, fl, np); bprintf(o, ") bytes (table.cat "); tb_pre(o, t, 1, k1, 2); bput(o, " ", 1); tb_encs(o, t, fl, np, NULL); bprintf(o, "))\n");
    bprintf(o, "(def %s.%s.key (", T, R); tb_params(o, t, fl, n); bprintf(o, ") bytes (table.cat (%s.%s.gpre", T, R); tb_names(o, t, fl, np, ""); bprintf(o, ") (table.key-int %s)))\n", L);
    /* a row's contribution: 1, then each summed field */
    if (dis < 0) { bprintf(o, "(def %s.%s.vals ((r %s) sign) (arr int) (arr %d i (* sign ", T, R, T, ns + 1);
        for (int j = 0; j < ns; j++) bprintf(o, "(if (== i %d) (. %s %s r) ", j + 1, T, sym_name[t->fsym[t->rsum[x][j]]]); bprintf(o, "1"); for (int j = 0; j < ns; j++) bput(o, ")", 1); bprintf(o, ")))\n");
        bprintf(o, "(def %s.%s.apply ((d db) (r %s) sign) db (table.roll d (%s.%s.key", T, R, T, T, R); tb_fields_of(o, t, fl, n, "r");
        bprintf(o, ") (%s.%s.opre", T, R); tb_fields_of(o, t, fl, np, "r"); bprintf(o, ") (table.key-int (. %s %s r)) (%s.%s.vals r sign) %d))\n", T, L, T, R, t->rord[x]); }
    else { /* distinct: P \1 x \2 by... g -> be64 rows with that g in the group; the distinct count moves when one appears or goes */
        char k2d[2] = { (char)(x + 1), 2 }; const char *D = sym_name[t->fsym[dis]];
        bprintf(o, "(def %s.%s.pair (", T, R); tb_params(o, t, fl, n); bprintf(o, " (%s%s int)) bytes (table.cat (table.cat ", "g%", D); tb_pre(o, t, 1, k2d, 2); bput(o, " ", 1); tb_encs(o, t, fl, n, NULL); bprintf(o, ") (table.key-int g%%%s)))\n", D);
        bprintf(o, "(def %s.%s.vals ((r %s) sign dd) (arr int) (arr %d i (if (== i %d) dd (* sign ", T, R, T, ns + 2, ns + 1);
        for (int j = 0; j < ns; j++) bprintf(o, "(if (== i %d) (. %s %s r) ", j + 1, T, sym_name[t->fsym[t->rsum[x][j]]]); bprintf(o, "1"); for (int j = 0; j < ns; j++) bput(o, ")", 1); bprintf(o, "))))\n");
        bprintf(o, "(def %s.%s.apply ((d db) (r %s) sign) db (let pk (%s.%s.pair", T, R, T, T, R); tb_fields_of(o, t, fl, n, "r"); bprintf(o, " (. %s %s r)) (let was (table.at64 (db-get d pk \"\") 0) (let now (+ was sign)\n", T, D);
        bprintf(o, "  (table.roll (if (<= now 0) (db-del d pk) (db-put d pk (table.be64 now))) (%s.%s.key", T, R); tb_fields_of(o, t, fl, n, "r");
        bprintf(o, ") (%s.%s.opre", T, R); tb_fields_of(o, t, fl, np, "r"); bprintf(o, ") (table.key-int (. %s %s r)) (%s.%s.vals r sign (if (and (<= was 0) (> now 0)) 1 (if (and (> was 0) (<= now 0)) -1 0))) %d)))))\n", T, L, T, R, t->rord[x]); }
    bprintf(o, "(def %s.%s.reindex ((d db) had (o %s) (r %s)) db (%s.%s.apply (if had (%s.%s.apply d o -1) d) r 1))\n", T, R, T, T, T, R, T, R);
    bprintf(o, "(def %s.%s.drop ((d db) (o %s)) db (%s.%s.apply d o -1))\n", T, R, T, T, R);
    /* T.valid: the groups are exactly what the rows give, rebuilt from scratch and compared key by key */
    bprintf(o, "(def %s.%s.counts ((d db) n) (let lo (db-rank d (%s.rows)) (let e (for i 0 n acc (db-empty) (%s.%s.apply acc (%s.at d (db-nth d (+ lo i) \"\")) 1))\n  (table.same-range d e ", T, R, T, T, R, T);
    tb_pre(o, t, 1, k0, 1); bput(o, " ", 1); tb_pre(o, t, 1, k2, 1); bprintf(o, "))))\n");
    bprintf(o, "(def %s.%s.dec ((k bytes) (v bytes) at) %s.%s (new %s.%s (table.at-key-int k at) (table.at64 v 0)", T, R, T, R, T, R); for (int j = 0; j < NS; j++) bprintf(o, " (table.at64 v %d)", 8 * (j + 1)); bprintf(o, "))\n");
    bprintf(o, "(def %s.%s.get ((d db)", T, R); tb_params(o, t, fl, n); bprintf(o, ") %s.%s (let k (%s.%s.key", T, R, T, R); tb_names(o, t, fl, n, ""); bprintf(o, ") (%s.%s.dec k (db-get d k \"\") (- (len k) 8))))\n", T, R);
    /* the groups whose last by field is in [lo, hi), in order (days of a window), and their totals */
    bprintf(o, "(def %s.%s.range ((d db)", T, R); tb_params(o, t, fl, np); bprintf(o, " lo hi) (arr %s.%s) (let p (%s.%s.gpre", T, R, T, R); tb_names(o, t, fl, np, "");
    bprintf(o, ") (let a (db-rank d (table.cat p (table.key-int lo))) (let b (db-rank d (table.cat p (table.key-int (max lo hi))))\n  (arr (- b a) i (let k (db-nth d (+ a i) \"\") (%s.%s.dec k (db-get d k \"\") (len p))))))))\n", T, R);
    bprintf(o, "(def %s.%s.total ((d db)", T, R); tb_params(o, t, fl, np); bprintf(o, " lo hi) %s.%s (let g (%s.%s.range d", T, R, T, R); tb_names(o, t, fl, np, ""); bprintf(o, " lo hi) (new %s.%s (len g)", T, R);
    bprintf(o, " (for i 0 (len g) s 0 (+ s (. %s.%s count (get g i (new %s.%s 0 0", T, R, T, R); for (int j = 0; j < NS; j++) bprintf(o, " 0"); bprintf(o, ")))))");
    for (int j = 0; j < NS; j++) { const char *G = RS(j); bprintf(o, " (for i 0 (len g) s 0 (+ s (. %s.%s %s (get g i (new %s.%s 0 0", T, R, G, T, R); for (int q = 0; q < NS; q++) bprintf(o, " 0"); bprintf(o, ")))))"); }
    bprintf(o, ")))\n");
    bprintf(o, "(def %s.%s.groups ((d db)", T, R); tb_params(o, t, fl, np); bprintf(o, ") (table.span d (%s.%s.gpre", T, R); tb_names(o, t, fl, np, ""); bprintf(o, ") 8))\n");
    if (t->rord[x] >= 0) { const char *V = t->rord[x] ? RS(t->rord[x] - 1) : "count";
        /* the leaderboard: the top limit groups, and one group's place (1 = first; 0 if it has no rows) */
        bprintf(o, "(def %s.%s.top ((d db)", T, R); tb_params(o, t, fl, np); bprintf(o, " limit) (arr %s.%s) (let p (%s.%s.opre", T, R, T, R); tb_names(o, t, fl, np, "");
        bprintf(o, ") (let a (db-rank d p) (arr (min (max 0 limit) (table.span d p 16)) i (%s.%s.get d", T, R); tb_names(o, t, fl, np, ""); bprintf(o, " (table.at-key-int (db-nth d (+ a i) \"\") (+ (len p) 8)))))))\n");
        bprintf(o, "(def %s.%s.place ((d db)", T, R); tb_params(o, t, fl, n); bprintf(o, ") (let g (%s.%s.get d", T, R); tb_names(o, t, fl, n, ""); bprintf(o, ") (let p (%s.%s.opre", T, R); tb_names(o, t, fl, np, "");
        bprintf(o, ") (if (== (. %s.%s count g) 0) 0 (+ 1 (- (db-rank d (table.cat (table.cat p (table.desc (. %s.%s %s g))) (table.key-int %s))) (db-rank d p)))))))\n", T, R, T, R, V, L); }
}
static int tb_dec_lets(Buf *o, Table *t, const int *vf, int nv, int hdr) { /* n<i>, a<i>: each bytes field's length and start in a row value v */
    int nb = 0; char at[32]; snprintf(at, sizeof at, "%d", hdr);
    for (int i = 0; i < nv; i++) if (t->fty[vf[i]] == T_BYTES) { bprintf(o, "(let n%d (table.at64 v %d) (let a%d %s ", i, 8 * i, i, at); snprintf(at, sizeof at, "(+ a%d n%d)", i, i); nb++; }
    return nb;
}
static void table_expand(SX *f, Buf *o) {
    if (ntbls == 256) die("too many tables"); Table *t = &tbls[ntbls]; tb_parse(f, t); if (tb_editing) tb_pending = ntbls; else ntbls++;
    for (int i = 0; i < t->nf; i++) { t->fopt[i] = t->fty[i] == TB_OI ? 1 : t->fty[i] == TB_OB ? 2 : 0; if (t->fopt[i]) t->fty[i] = T_BYTES; } /* stored as bytes: "" none, else int: 8 bytes, bytes: 1 then the value */
    const char *T = tn(t); int npk = t->npk, kb = 8 * npk, onepk = npk == 1;
    int nv = 0, vf[TB_MAXF]; for (int i = 0; i < t->nf; i++) if (tb_ispk(t, i) < 0) vf[nv++] = i; /* value fields, in record order */
    int hdr = 8 * nv; char pkn[64]; snprintf(pkn, sizeof pkn, "%s", sym_name[t->fsym[t->pk[0]]]);
    /* the record */
    bprintf(o, "(rec %s", T); for (int i = 0; i < t->nf; i++) bprintf(o, " (%s %s)", sym_name[t->fsym[i]], t->fopt[i] ? (t->fopt[i] == 1 ? "option<int>" : "option<bytes>") : t->fty[i] == T_INT ? "int" : "bytes"); bprintf(o, ")\n");
    bprintf(o, t->nc ? "(sum %s.saved (ok (d db)) (taken (index int)) (invalid (rule %s.rule)))\n" : "(sum %s.saved (ok (d db)) (taken (index int)))\n", T, T);
    if (t->nc) tb_checks(o, t);
    bprintf(o, "(def %s.layout () bytes ", T); { u8 h[16]; memcpy(h, &t->layout.a, 8); memcpy(h + 8, &t->layout.b, 8); tb_lit(o, (char *)h, 16); } bprintf(o, ")\n");
    bprintf(o, "(def %s.rows () bytes ", T); tb_pre(o, t, 0, "", 0); bprintf(o, ")\n");
    bprintf(o, "(def %s.layout-key () bytes ", T); tb_pre(o, t, 2, "l", 1); bprintf(o, ")\n");
    bprintf(o, "(def %s.seq-key () bytes ", T); tb_pre(o, t, 2, "s", 1); bprintf(o, ")\n");
    /* keys */
    bprintf(o, "(def %s.key (", T); tb_params(o, t, t->pk, npk); bprintf(o, ") bytes (table.cat (%s.rows) ", T); tb_encs(o, t, t->pk, npk, NULL); bprintf(o, "))\n");
    bprintf(o, "(def %s.pk-of ((r %s)) bytes ", T, T); tb_encs(o, t, t->pk, npk, "r"); bprintf(o, ")\n");
    bprintf(o, "(def %s.key-of ((r %s)) bytes (table.cat (%s.rows) (%s.pk-of r)))\n", T, T, T, T);
    /* the codec: header of 8-byte ints and lengths, then the bytes fields' contents */
    /* encrypted fields: ctx (the associated data) is prefix 0 field 0 pk, so a value opens only in its own table, field and row */
    for (int i = 0; i < t->nf; i++) if (t->fenc[i]) { const char *fn = sym_name[t->fsym[i]], *K = t->ekey[t->fenc[i] - 1]; char cx[160]; int cn = snprintf(cx, sizeof cx, "%s%c%s%c", t->pre, 0, fn, 0);
        bprintf(o, "(def %s.seal.%s ((r %s)) bytes (encrypt ", T, fn, T); tb_lit(o, K, strlen(K)); bprintf(o, " (table.cat "); tb_lit(o, cx, cn); bprintf(o, " (%s.pk-of r)) (. %s %s r)))\n", T, T, fn);
        for (int a = 0; a < 2; a++) { /* open: the plaintext ("" if it does not open); age: 0 does not open, 1 current key, 2 an older one */
            bprintf(o, "(def %s.%s.%s (", T, a ? "age" : "open", fn); tb_params(o, t, t->pk, npk); bprintf(o, a ? " (c bytes)) (bget (decrypt " : " (c bytes)) bytes (let p (decrypt ");
            tb_lit(o, K, strlen(K)); bprintf(o, " (table.cat "); tb_lit(o, cx, cn); bput(o, " ", 1); tb_encs(o, t, t->pk, npk, NULL); bprintf(o, a ? ") c) 0 0))\n" : ") c) (table.slice p 1 (len p))))\n"); } }
    /* the codec: header of 8-byte ints and lengths, then the bytes fields' contents */
    bprintf(o, "(def %s.enc ((r %s)) bytes ", T, T);
    { int parts = nv, ne = 0; for (int i = 0; i < nv; i++) parts += t->fty[vf[i]] == T_BYTES;
      for (int i = 0; i < nv; i++) if (t->fenc[vf[i]]) { bprintf(o, "(let e%d (%s.seal.%s r) ", i, T, sym_name[t->fsym[vf[i]]]); ne++; }
          else if (t->fopt[vf[i]]) { const char *fn = sym_name[t->fsym[vf[i]]]; ne++;
              if (t->fopt[vf[i]] == 1) bprintf(o, "(let e%d (case option<int> (. %s %s r) (none () \"\") (some (x) (table.be64 x))) ", i, T, fn);
              else bprintf(o, "(let e%d (case option<bytes> (. %s %s r) (none () \"\") (some (x) (table.cat \"\\x01\" x))) ", i, T, fn); }
      if (!parts) bput(o, "\"\"", 2);
      tb_cats(o, parts); int k = 0;
      for (int i = 0; i < nv; i++) { const char *fn = sym_name[t->fsym[vf[i]]]; if (t->fty[vf[i]] == T_INT) bprintf(o, "(table.be64 (. %s %s r))", T, fn); else if (t->fenc[vf[i]] || t->fopt[vf[i]]) bprintf(o, "(table.be64 (len e%d))", i); else bprintf(o, "(table.be64 (len (. %s %s r)))", T, fn); if (k++) bput(o, ")", 1); }
      for (int i = 0; i < nv; i++) if (t->fty[vf[i]] == T_BYTES) { if (t->fenc[vf[i]] || t->fopt[vf[i]]) bprintf(o, "e%d", i); else bprintf(o, "(. %s %s r)", T, sym_name[t->fsym[vf[i]]]); if (k++) bput(o, ")", 1); }
      for (int i = 0; i < ne; i++) bput(o, ")", 1); }
    bprintf(o, ")\n");
    /* decode: lets for each bytes field's length and start, then the record */
    bprintf(o, "(def %s.dec (", T); tb_params(o, t, t->pk, npk); bprintf(o, " (v bytes)) %s ", T);
    { int nb = tb_dec_lets(o, t, vf, nv, hdr);
      bprintf(o, "(new %s", T);
      for (int i = 0; i < t->nf; i++) { int k = tb_ispk(t, i); if (k >= 0) { bprintf(o, " %s", sym_name[t->fsym[i]]); continue; }
          int j = 0; while (vf[j] != i) j++;
          if (t->fty[i] == T_INT) bprintf(o, " (table.at64 v %d)", 8 * j);
          else if (t->fenc[i]) { bprintf(o, " (%s.open.%s", T, sym_name[t->fsym[i]]); tb_names(o, t, t->pk, npk, ""); bprintf(o, " (table.field v a%d n%d))", j, j); }
          else if (t->fopt[i] == 1) bprintf(o, " (let o%d (table.field v a%d n%d) (if (== (len o%d) 8) (make option<int> some (table.at64 o%d 0)) (make option<int> none)))", j, j, j, j, j);
          else if (t->fopt[i] == 2) bprintf(o, " (let o%d (table.field v a%d n%d) (if (> (len o%d) 0) (make option<bytes> some (table.slice o%d 1 (len o%d))) (make option<bytes> none)))", j, j, j, j, j, j);
          else bprintf(o, " (table.field v a%d n%d)", j, j); }
      bprintf(o, ")"); for (int i = 0; i < 2 * nb; i++) bput(o, ")", 1); }
    bprintf(o, ")\n");
    if (t->nek) { /* the row's key age: 0 if a field does not open, else 2 if one opened under an older key, else 1 */
        bprintf(o, "(def %s.key-age (", T); tb_params(o, t, t->pk, npk); bprintf(o, " (v bytes)) "); int nb = tb_dec_lets(o, t, vf, nv, hdr), ne = 0;
        for (int i = 0; i < nv; i++) if (t->fenc[vf[i]]) ne++;
        for (int i = 1; i < ne; i++) bprintf(o, "(table.age-join ");
        for (int i = 0, m = 0; i < nv; i++) if (t->fenc[vf[i]]) { bprintf(o, "%s(%s.age.%s", m ? " " : "", T, sym_name[t->fsym[vf[i]]]); tb_names(o, t, t->pk, npk, ""); bprintf(o, " (table.field v a%d n%d))", i, i); if (m++) bput(o, ")", 1); }
        for (int i = 0; i < 2 * nb; i++) bput(o, ")", 1); bprintf(o, ")\n"); }
    /* a value decodes exactly: lengths in [0, 2^32) summing, with the header, to the value's length */
    bprintf(o, "(def %s.value-ok ((v bytes)) ", T);
    { int nb = 0; for (int i = 0; i < nv; i++) nb += t->fty[vf[i]] == T_BYTES;
      for (int i = 0; i < nb; i++) bprintf(o, "(and ");
      bprintf(o, "(== (len v) "); for (int i = 0; i < nb; i++) bprintf(o, "(+ "); bprintf(o, "%d", hdr);
      for (int i = 0; i < nv; i++) if (t->fty[vf[i]] == T_BYTES) bprintf(o, " (table.at64 v %d))", 8 * i); bprintf(o, ")");
      for (int i = 0; i < nv; i++) if (t->fty[vf[i]] == T_BYTES) bprintf(o, " (and (>= (table.at64 v %d) 0) (<= (table.at64 v %d) 4294967296)))", 8 * i, 8 * i); }
    bprintf(o, ")\n");
    /* reads */
    bprintf(o, "(def %s.has ((d db)", T); tb_params(o, t, t->pk, npk); bprintf(o, ") (db-has d (%s.key", T); tb_names(o, t, t->pk, npk, ""); bprintf(o, ")))\n");
    bprintf(o, "(def %s.get ((d db)", T); tb_params(o, t, t->pk, npk); bprintf(o, ") %s (%s.dec", T, T); tb_names(o, t, t->pk, npk, ""); bprintf(o, " (db-get d (%s.key", T); tb_names(o, t, t->pk, npk, ""); bprintf(o, ") \"\")))\n");
    int rl = strlen(t->pre) + 1;
    bprintf(o, "(def %s.at ((d db) (k bytes)) %s (%s.dec", T, T, T); /* the row at row key k ("": the zero row) */
    for (int i = 0; i < npk; i++) bprintf(o, " (table.at-key-int k %d)", rl + 8 * i); bprintf(o, " (db-get d k \"\")))\n");
    if (t->nek) {
        bprintf(o, "(def %s.age-at ((d db) (k bytes)) (%s.key-age", T, T); for (int i = 0; i < npk; i++) bprintf(o, " (table.at-key-int k %d)", rl + 8 * i); bprintf(o, " (db-get d k \"\")))\n");
        bprintf(o, "(def %s.stale ((d db)", T); tb_params(o, t, t->pk, npk); bprintf(o, ") (== (%s.age-at d (%s.key", T, T); tb_names(o, t, t->pk, npk, ""); bprintf(o, ")) 2))\n");
        /* key rotation: the row encrypted again under the current key (indexes hold no encrypted field, so only the row changes) */
        bprintf(o, "(def %s.reencrypt ((d db)", T); tb_params(o, t, t->pk, npk); bprintf(o, ") db (let k (%s.key", T); tb_names(o, t, t->pk, npk, ""); bprintf(o, ") (if (db-has d k) (db-put d k (%s.enc (%s.at d k))) d)))\n", T, T); }
    bprintf(o, "(def %s.count ((d db)) (table.span d (%s.rows) %d))\n", T, T, kb);
    bprintf(o, "(def %s.nth ((d db) i) %s (%s.at d (if (and (>= i 0) (< i (%s.count d))) (db-nth d (+ (db-rank d (%s.rows)) i) \"\") \"\")))\n", T, T, T, T, T);
    if (onepk) {
        bprintf(o, "(def %s.next-id ((d db)) (+ 1 (table.at64 (db-get d (%s.seq-key) \"\") 0)))\n", T, T);
        /* pages by key: up to limit rows with key < before (newest first), or > after (oldest first) */
        bprintf(o, "(def %s.before ((d db) before limit) (arr %s) (let lo (db-rank d (%s.rows)) (let hi (db-rank d (%s.key before))\n"
                   "  (arr (min (max 0 limit) (- hi lo)) i (%s.at d (db-nth d (- (- hi 1) i) \"\"))))))\n", T, T, T, T, T);
        bprintf(o, "(def %s.after ((d db) after limit) (arr %s) (let lo (db-rank d (table.cat (%s.key after) \"\\x00\")) (let hi (+ (db-rank d (%s.rows)) (%s.count d))\n"
                   "  (arr (min (max 0 limit) (- hi lo)) i (%s.at d (db-nth d (+ lo i) \"\"))))))\n", T, T, T, T, T, T);
    }
    /* a composite key's leading field groups rows (has-many without an index): count, nth, and pages by the second */
    if (npk >= 2) { const char *F = sym_name[t->fsym[t->pk[0]]]; int rest = 8 * (npk - 1);
        bprintf(o, "(def %s.%s.count ((d db) v) (table.span d (table.cat (%s.rows) (table.key-int v)) %d))\n", T, F, T, rest);
        bprintf(o, "(def %s.%s.nth ((d db) v i) %s (let p (table.cat (%s.rows) (table.key-int v)) (%s.at d (if (and (>= i 0) (< i (table.span d p %d))) (db-nth d (+ (db-rank d p) i) \"\") \"\"))))\n", T, F, T, T, T, rest);
        if (npk == 2) {
            bprintf(o, "(def %s.%s.before ((d db) v before limit) (arr %s) (let p (table.cat (%s.rows) (table.key-int v)) (let lo (db-rank d p) (let hi (db-rank d (table.cat p (table.key-int before)))\n"
                       "  (arr (min (max 0 limit) (- hi lo)) i (%s.at d (db-nth d (- (- hi 1) i) \"\")))))))\n", T, F, T, T, T);
            bprintf(o, "(def %s.%s.after ((d db) v after limit) (arr %s) (let p (table.cat (%s.rows) (table.key-int v)) (let lo (db-rank d (table.cat (table.cat p (table.key-int after)) \"\\x00\")) (let hi (+ (db-rank d p) (table.span d p 8))\n"
                       "  (arr (min (max 0 limit) (- hi lo)) i (%s.at d (db-nth d (+ lo i) \"\")))))))\n", T, F, T, T, T); } }
    /* indexes */
    for (int x = 0; x < t->ni; x++) { const char *I = sym_name[t->isym[x]]; int n = t->inf[x]; const int *fl = t->ifl[x];
        if (t->isrch[x]) { tb_search(o, t, x); continue; }
        if (t->irol[x]) { tb_rollup_gen(o, t, x); continue; }
        /* a unique entry's key ends with its values, so a bytes value last needs no length (shorter keys, easier proofs) */
        bprintf(o, "(def %s.%s.prefix (", T, I); tb_params(o, t, fl, n); bprintf(o, ") bytes (table.cat "); tb_ixp(o, t, x); bput(o, " ", 1); tb_encs_raw(o, t, fl, n, NULL, t->iuniq[x]); bprintf(o, "))\n");
        if (t->iuniq[x]) {
            /* as in SQL, a none never clashes: a row with a none among the index's fields gets an entry of its own (its key
             * follows), and looking up a none finds nothing */
            if (tb_hasopt(t, fl, n)) { bprintf(o, "(def %s.%s.of ((r %s)) bytes (let p (%s.%s.prefix", T, I, T, T, I); tb_fields_of(o, t, fl, n, "r"); bprintf(o, ") (if "); tb_anynone(o, t, fl, n); bprintf(o, " (table.cat p (%s.pk-of r)) p)))\n", T); }
            else { bprintf(o, "(def %s.%s.of ((r %s)) bytes (%s.%s.prefix", T, I, T, T, I); tb_fields_of(o, t, fl, n, "r"); bprintf(o, "))\n"); }
            bprintf(o, "(def %s.has-%s ((d db)", T, I); tb_params(o, t, fl, n); bprintf(o, ") (db-has d (%s.%s.prefix", T, I); tb_names(o, t, fl, n, ""); bprintf(o, ")))\n");
            bprintf(o, "(def %s.%s ((d db)", T, I); tb_params(o, t, fl, n); bprintf(o, ") %s (%s.at d (let v (db-get d (%s.%s.prefix", T, T, T, I); tb_names(o, t, fl, n, ""); bprintf(o, ") \"\") (if (== (len v) %d) (table.cat (%s.rows) v) \"\"))))\n", kb, T);
            /* r's value of this index is held by another key (checking that its row exists too made save-finds time out) */
            bprintf(o, "(def %s.%s.clash ((d db) (r %s)) (let v (db-get d (%s.%s.of r) \"\") (and (== (len v) %d) (not ", T, I, T, T, I, kb);
            for (int i = 1; i < npk; i++) bprintf(o, "(and "); for (int i = 0; i < npk; i++) { bprintf(o, "(== (table.at-key-int v %d) (. %s %s r))", 8 * i, T, sym_name[t->fsym[t->pk[i]]]); if (i) bput(o, ")", 1); }
            bprintf(o, "))))\n");
        } else {
            bprintf(o, "(def %s.%s.of ((r %s)) bytes (table.cat (%s.%s.prefix", T, I, T, T, I); tb_fields_of(o, t, fl, n, "r"); bprintf(o, ") (%s.pk-of r)))\n", T);
            bprintf(o, "(def %s.%s.count ((d db)", T, I); tb_params(o, t, fl, n); bprintf(o, ") (table.span d (%s.%s.prefix", T, I); tb_names(o, t, fl, n, ""); bprintf(o, ") %d))\n", kb);
            if (n + 2 <= 6) { /* the i-th row (in key order) among those with these values */
                bprintf(o, "(def %s.%s.nth ((d db)", T, I); tb_params(o, t, fl, n); bprintf(o, " i) %s (let p (%s.%s.prefix", T, T, I); tb_names(o, t, fl, n, "");
                bprintf(o, ") (let k (if (and (>= i 0) (< i (table.span d p %d))) (db-nth d (+ (db-rank d p) i) \"\") \"\") (%s.at d (if (== (len k) 0) \"\" (table.cat (%s.rows) (table.slice k (- (len k) %d) (len k))))))))\n", kb, T, T, kb); }
            if (onepk && n + 3 <= 6) {
                bprintf(o, "(def %s.%s.before ((d db)", T, I); tb_params(o, t, fl, n); bprintf(o, " before limit) (arr %s) (let p (%s.%s.prefix", T, T, I); tb_names(o, t, fl, n, "");
                bprintf(o, ") (let lo (db-rank d p) (let hi (db-rank d (table.cat p (table.key-int before)))\n  (arr (min (max 0 limit) (- hi lo)) i (let k (db-nth d (- (- hi 1) i) \"\") (%s.at d (table.cat (%s.rows) (table.slice k (- (len k) 8) (len k))))))))))\n", T, T);
                bprintf(o, "(def %s.%s.after ((d db)", T, I); tb_params(o, t, fl, n); bprintf(o, " after limit) (arr %s) (let p (%s.%s.prefix", T, T, I); tb_names(o, t, fl, n, "");
                bprintf(o, ") (let lo (db-rank d (table.cat (table.cat p (table.key-int after)) \"\\x00\")) (let hi (+ (db-rank d p) (table.span d p 8))\n  (arr (min (max 0 limit) (- hi lo)) i (let k (db-nth d (+ lo i) \"\") (%s.at d (table.cat (%s.rows) (table.slice k (- (len k) 8) (len k))))))))))\n", T, T); }
        } }
    /* writes: unlink drops a row's index entries; save checks unique indexes, then replaces row and entries */
    bprintf(o, "(def %s.unlink ((d db) (r %s)) db ", T, T); for (int x = 0; x < t->ni; x++) if (!t->ispec[x]) bprintf(o, "(db-del "); bprintf(o, "d"); for (int x = 0; x < t->ni; x++) if (!t->ispec[x]) bprintf(o, " (%s.%s.of r))", T, sym_name[t->isym[x]]); bprintf(o, ")\n");
    bprintf(o, "(def %s.link ((d db) (r %s)) db ", T, T); for (int x = 0; x < t->ni; x++) if (!t->ispec[x]) bprintf(o, "(db-put "); bprintf(o, "d");
    for (int x = 0; x < t->ni; x++) if (!t->ispec[x]) bprintf(o, t->iuniq[x] ? " (%s.%s.of r) (%s.pk-of r))" : " (%s.%s.of r) \"\")", T, sym_name[t->isym[x]], T); bprintf(o, ")\n");
    int nsr = 0, nsp = 0; for (int x = 0; x < t->ni; x++) nsr += t->isrch[x], nsp += t->ispec[x];
    if (!nsp) { bprintf(o, "(def %s.write ((d db) (r %s)) db (let k (%s.key-of r) (let d1 (if (db-has d k) (%s.unlink d (%s.at d k)) d) (%s.link (db-put ", T, T, T, T, T, T);
    if (onepk) bprintf(o, "(let s (table.at64 (db-get d1 (%s.seq-key) \"\") 0) (if (> (. %s %s r) s) (db-put d1 (%s.seq-key) (table.be64 (. %s %s r))) d1))", T, T, pkn, T, T, pkn); else bprintf(o, "d1");
    bprintf(o, " k (%s.enc r)) r))))\n", T); }
    else { /* search indexes rewrite their entries in loops; they go first, so the row, its unique entries and the id
            * sequence are plain puts after them (what save-has and save-finds read back) */
        bprintf(o, "(def %s.write ((d db) (r %s)) db (let k (%s.key-of r) (let had (db-has d k) (let o (%s.at d k) (let d1 (if had (%s.unlink d o) d) (let d2 ", T, T, T, T, T);
        for (int x = 0; x < t->ni; x++) if (t->ispec[x]) bprintf(o, "(%s.%s.reindex ", T, sym_name[t->isym[x]]); bprintf(o, "d1");
        for (int x = 0; x < t->ni; x++) if (t->ispec[x]) bprintf(o, " had o r)");
        bprintf(o, " (db-put (%s.link (let s (table.at64 (db-get d2 (%s.seq-key) \"\") 0) (if (> (. %s %s r) s) (db-put d2 (%s.seq-key) (table.be64 (. %s %s r))) d2)) r) k (%s.enc r))))))))\n", T, T, T, pkn, T, T, pkn, T); }
    bprintf(o, "(def %s.save ((d db) (r %s)) %s.saved ", T, T, T); int nu = 0;
    for (int x = 0; x < t->nc; x++) { bprintf(o, "(if (not (%s.ok.%s d r)) (make %s.saved invalid (make %s.rule %s)) ", T, sym_name[t->csym[x]], T, T, sym_name[t->csym[x]]); nu++; }
    for (int x = 0; x < t->ni; x++) if (t->iuniq[x]) { bprintf(o, "(if (%s.%s.clash d r) (make %s.saved taken %d) ", T, sym_name[t->isym[x]], T, x + 1); nu++; }
    bprintf(o, "(make %s.saved ok (%s.write d r))", T, T); for (int i = 0; i < nu; i++) bput(o, ")", 1); bprintf(o, ")\n");
    /* references: C.NAME.drop-all deletes, C.NAME.unset-all sets f to 0 on, every row naming parent v (the first entry each
     * step: each step removes it from v's range, so n steps empty it) */
    for (int x = 0; x < t->nc; x++) if (t->ckind[x] == CK_REF) { const char *N = sym_name[t->csym[x]], *P = sym_name[t->cfn[x]], *F = sym_name[t->fsym[t->cf[x]]];
        bprintf(o, "(def %s.%s.parent ((d db) (r %s)) %s (%s.get d (. %s %s r)))\n", T, N, T, P, P, T, F);
        bprintf(o, "(def %s.%s.drop-all ((d db) v) db (for i 0 (%s.%s.count d v) acc d (let r (%s.%s.nth acc v 0) (%s.del acc", T, N, T, N, T, N, T); tb_fields_of(o, t, t->pk, npk, "r"); bprintf(o, "))))\n");
        int inu = 0; for (int i = 0; i < t->ni; i++) if (t->iuniq[i]) for (int j = 0; j < t->inf[i]; j++) inu |= t->ifl[i][j] == t->cf[x];
        if (t->clo[x] && !inu) { /* not with f in a unique index: two rows set to 0 could clash, and write keeps no unique check */
            bprintf(o, "(def %s.%s.unset-all ((d db) v) db (for i 0 (%s.%s.count d v) acc d (let r (%s.%s.nth acc v 0) (%s.write acc (new %s", T, N, T, N, T, N, T, T);
            for (int i = 0; i < t->nf; i++) if (i == t->cf[x]) bprintf(o, " 0"); else bprintf(o, " (. %s %s r)", T, sym_name[t->fsym[i]]); bprintf(o, ")))))\n"); } }
    int nrs = 0, nact = 0; for (int h = 0; h < t->nh; h++) { if (t->hmode[h] == HAS_RESTRICT) nrs++; else nact++; }
    if (t->nh && !onepk) die("table %s: has clauses need a single int key (references name it)", T);
    if (nrs) { /* T.blocked d id: 0, or the 1-based has clause whose rows keep id from being deleted */
        bprintf(o, "(def %s.blocked ((d db) id) ", T); for (int h = 0; h < t->nh; h++) if (t->hmode[h] == HAS_RESTRICT) bprintf(o, "(if (> (%s.%s.count d id) 0) %d ", sym_name[t->hch[h]], sym_name[t->hnm[h]], h + 1);
        bprintf(o, "0"); for (int i = 0; i < nrs; i++) bput(o, ")", 1); bprintf(o, ")\n"); }
    /* the dependent rows go first and the row's own delete is last, so del-removes still holds whatever they do */
    const char *dv = nact ? "d0" : "d";
    bprintf(o, "(def %s.del ((d db)", T); tb_params(o, t, t->pk, npk); bprintf(o, ") db (let k (%s.key", T); tb_names(o, t, t->pk, npk, ""); bprintf(o, ") (if (db-has d k) ", T);
    if (nrs) bprintf(o, "(if (!= (%s.blocked d %s) 0) d ", T, pkn);
    if (nact) { bprintf(o, "(let d0 "); for (int h = t->nh - 1; h >= 0; h--) if (t->hmode[h] != HAS_RESTRICT) bprintf(o, "(%s.%s.%s ", sym_name[t->hch[h]], sym_name[t->hnm[h]], t->hmode[h] == HAS_CASCADE ? "drop-all" : "unset-all");
        bprintf(o, "d"); for (int h = 0; h < t->nh; h++) if (t->hmode[h] != HAS_RESTRICT) bprintf(o, " %s)", pkn); bprintf(o, " "); }
    bprintf(o, "(let o (%s.at %s k) (db-del ", T, dv);
    for (int x = 0; x < t->ni; x++) if (t->ispec[x]) bprintf(o, "(%s.%s.drop ", T, sym_name[t->isym[x]]); bprintf(o, "(%s.unlink %s o)", T, dv);
    for (int x = 0; x < t->ni; x++) if (t->ispec[x]) bprintf(o, " o)"); bprintf(o, " k))%s%s d)))\n", nact ? ")" : "", nrs ? ")" : "");
    /* layout stamp and the consistency check the migrator runs before it commits */
    bprintf(o, "(def %s.stamp ((d db)) db (db-put d (%s.layout-key) (%s.layout)))\n", T, T, T);
    bprintf(o, "(def %s.stamped ((d db)) (let v (db-get d (%s.layout-key) \"\") (let l (%s.layout) (and (== (len v) 16) (and (== (table.at64 v 0) (table.at64 l 0)) (== (table.at64 v 8) (table.at64 l 8)))))))\n", T, T, T);
    bprintf(o, "(def %s.empty ((d db)) (== (db-rank d ", T); tb_pre(o, t, 0, "", 0); bprintf(o, ") (db-rank d "); tb_pre(o, t, 3, "", 0); bprintf(o, ")))\n");
    bprintf(o, "(def %s.row-ok ((d db) (k bytes)) (let r (%s.at d k) ", T, T); for (int x = 0; x < t->ni; x++) if (!t->irol[x]) bprintf(o, "(and ");
    if (t->nc) bprintf(o, "(and (%s.ok d r) ", T);
    if (t->nek) bprintf(o, "(and ");
    bprintf(o, "(and (== (len k) %d) (%s.value-ok (db-get d k \"\")))", rl + kb, T);
    if (t->nek) bprintf(o, " (!= (%s.age-at d k) 0))", T); /* every encrypted field opens under a key held for it */
    if (t->nc) bput(o, ")", 1);
    for (int x = 0; x < t->ni; x++) if (t->irol[x]) continue; else if (t->isrch[x]) bprintf(o, " (%s.%s.row-ok d r))", T, sym_name[t->isym[x]]); else bprintf(o, t->iuniq[x] ? " (and (not (%s.%s.clash d r)) (db-has d (%s.%s.of r))))" : " (db-has d (%s.%s.of r)))", T, sym_name[t->isym[x]], T, sym_name[t->isym[x]]);
    bprintf(o, "))\n");
    /* every key in [P\0, P\1) is a well-formed row with all its index entries, and each index holds exactly as many keys
     * as there are rows: so the index entries are exactly the rows' (non-unique entries name their pk, unique ones are checked) */
    bprintf(o, "(def %s.valid ((d db)) (let lo (db-rank d (%s.rows)) (let n (- (db-rank d ", T, T); tb_pre(o, t, 1, "", 0); bprintf(o, ") lo)\n  ");
    for (int x = 0; x < t->ni; x++) { if (t->ispec[x]) { bprintf(o, "(and (%s.%s.counts d n) ", T, sym_name[t->isym[x]]); continue; } bprintf(o, "(and (== n (- (db-rank d "); { char k[1] = { (char)(x + 2) }; tb_pre(o, t, 1, k, 1); } bprintf(o, ") (db-rank d "); tb_ixp(o, t, x); bprintf(o, "))) "); }
    if (onepk) bprintf(o, "(and (or (== n 0) (<= (table.at-key-int (db-nth d (+ lo (- n 1)) \"\") %d) (table.at64 (db-get d (%s.seq-key) \"\") 0))) ", rl, T); /* ids are never reused */
    bprintf(o, "(for i 0 n ok 1 (and ok (%s.row-ok d (db-nth d (+ lo i) \"\"))))", T); if (onepk) bput(o, ")", 1); for (int x = 0; x < t->ni; x++) bput(o, ")", 1); bprintf(o, ")))\n");
    /* T.valid's invariant at one point, as hypotheses a claim can take (T.valid quantifies over every row, which no
     * solver query can assume; each of these is an instance of it).  T.IX.sound d v: if index IX holds v, its entry
     * names a stored row whose fields are v.  T.fresh d: no row has the id the next insert takes. */
    for (int x = 0; x < t->ni; x++) if (t->iuniq[x]) { const char *I = sym_name[t->isym[x]]; int n = t->inf[x]; const int *fl = t->ifl[x];
        bprintf(o, "(def %s.%s.sound ((d db)", T, I); tb_params(o, t, fl, n); bprintf(o, ") (let p (%s.%s.prefix", T, I); tb_names(o, t, fl, n, "");
        bprintf(o, ") (let e (db-get d p \"\") (or (not (db-has d p)) (and (== (len e) %d) (let k (table.cat (%s.rows) e) (and (db-has d k) (let r (%s.at d k) ", kb, T, T);
        /* the row's own key and entry are stated as well as its fields: each follows from the others (an 8-byte round trip,
         * a concatenation of equal values), but as equalities given outright they cost the solver no extensionality */
        bprintf(o, "(and (and (bytes-same (%s.key", T); tb_fields_of(o, t, t->pk, npk, "r"); bprintf(o, ") k) 1) ", T);
        /* and the entry's key as del rebuilds it (the row found through the index, read back by its key) is p: a del
         * after a lookup (logout) then removes p itself, without extensionality over two concatenations (9 s to 0.1 s) */
        if (onepk) { bprintf(o, "(and (and (bytes-same (let o (%s.at d (%s.key (. %s %s (%s.%s d", T, T, T, sym_name[t->fsym[t->pk[0]]], T, I); tb_names(o, t, fl, n, "");
            bprintf(o, ")))) (%s.%s.prefix", T, I); tb_fields_of(o, t, fl, n, "o"); bprintf(o, ")) p) 1) "); }
        for (int i = 1; i < n; i++) bprintf(o, "(and ");
        for (int i = 0; i < n; i++) { const char *fn = sym_name[t->fsym[fl[i]]]; char x[256]; snprintf(x, sizeof x, "(. %s %s r)", T, fn);
            if (t->fopt[fl[i]]) { bprintf(o, "(bytes-same "); tb_enc_val(o, t, fl[i], x); bput(o, " ", 1); tb_enc_val(o, t, fl[i], fn); bput(o, ")", 1); } /* options are equal when their keys are */
            else bprintf(o, t->fty[fl[i]] == T_INT ? "(== (. %s %s r) %s)" : "(bytes-same (. %s %s r) %s)", T, fn, fn); if (i) bput(o, ")", 1); }
        bprintf(o, onepk ? "))))))))))\n" : ")))))))))\n"); }
    if (onepk) bprintf(o, "(def %s.fresh ((d db)) (not (%s.has d (%s.next-id d))))\n", T, T, T);
    /* claims, for every database (no invariant assumed): a save that succeeds stores the row and its unique entries, a
     * delete removes the row, neither touches a key outside the table's prefix, and the codec gives back every field */
    char hyp[2048]; { int n = 0, pl = strlen(t->pre); for (int i = 0; i < pl; i++) n += snprintf(hyp + n, sizeof hyp - n, i + 1 < pl ? "(and (== (bget k %d 0) %d) " : "(== (bget k %d 0) %d)", i, (u8)t->pre[i]);
      for (int i = 1; i < pl; i++) n += snprintf(hyp + n, sizeof hyp - n, ")"); }
    const char *same = "(let a (db-get d2 k \"?\") (let b (db-get d k \"?\") (and (== (len a) (len b)) (== (bget a i 0) (bget b i 0)))))";
    bprintf(o, "(prove %s.save-has ((d db) (r %s)) (case %s.saved (%s.save d r) (ok (d2) (%s.has d2", T, T, T, T, T); tb_fields_of(o, t, t->pk, npk, "r"); bprintf(o, ")) (taken (x) 1)%s))\n", t->nc ? " (invalid (w) 1)" : "");
    /* a loop in a check (present, chars, a function's) is abstracted per occurrence, so the save's test and the claim's
     * get unrelated oracles: then the claim is proved for every field up to 8 bytes (bounded-) */
    int loopy = 0; for (int x = 0; x < t->nc; x++) loopy |= t->ckind[x] >= CK_PRESENT && t->ckind[x] != CK_REF;
    if (t->nc) bprintf(o, "(prove %s%s.save-checks", loopy ? "bounded-" : "", T);
    if (t->nc) bprintf(o, " ((d db) (r %s)) (case %s.saved (%s.save d r) (ok (d2) (%s.ok d r)) (taken (x) 1) (invalid (w) 1)))\n", T, T, T, T);
    /* reading one unique entry back through the puts of later ones needs their keys told apart; with bytes values on
     * both sides the solver often gives up past length 8, so those claims (not the last unique index's) are bounded- */
    int lastu = -1; for (int x = 0; x < t->ni; x++) if (t->iuniq[x]) lastu = x;
    for (int x = 0; x < t->ni; x++) if (t->iuniq[x]) { const char *I = sym_name[t->isym[x]];
        int ho = tb_hasopt(t, t->ifl[x], t->inf[x]);
        bprintf(o, "(prove %s%s.save-finds-%s ((d db) (r %s)) (case %s.saved (%s.save d r) (ok (d2) %s(let f (%s.%s d2", x == lastu ? "" : "bounded-", T, I, T, T, T, ho ? "(or " : "", T, I); tb_fields_of(o, t, t->ifl[x], t->inf[x], "r"); bprintf(o, ") ");
        for (int i = 1; i < npk; i++) bprintf(o, "(and "); for (int i = 0; i < npk; i++) { const char *kf = sym_name[t->fsym[t->pk[i]]]; bprintf(o, "(== (. %s %s f) (. %s %s r))", T, kf, T, kf); if (i) bput(o, ")", 1); }
        bprintf(o, ")"); if (ho) { bput(o, " ", 1); tb_anynone(o, t, t->ifl[x], t->inf[x]); bput(o, ")", 1); } bprintf(o, ") (taken (x) 1)%s))\n", t->nc ? " (invalid (w) 1)" : ""); }
    bprintf(o, "(prove %s.del-removes ((d db)", T); tb_params(o, t, t->pk, npk); bprintf(o, ") ");
    if (nrs) bprintf(o, "(or (!= (%s.blocked d %s) 0) ", T, pkn);
    bprintf(o, "(not (%s.has (%s.del d", T, T); tb_names(o, t, t->pk, npk, ""); bprintf(o, ")"); tb_names(o, t, t->pk, npk, ""); bprintf(o, "))%s)\n", nrs ? ")" : "");
    /* a saved row's parent exists (the reference's check, read back through the save's puts, which stay in this table's prefix) */
    if (!nsp) for (int x = 0; x < t->nc; x++) if (t->ckind[x] == CK_REF) { const char *N = sym_name[t->csym[x]], *F = sym_name[t->fsym[t->cf[x]]];
        bprintf(o, "(prove %s.%s.save-parent ((d db) (r %s)) (case %s.saved (%s.save d r) (ok (d2) (let v (. %s %s r) (or (== v 0) (%s.has d2 v)))) (taken (x) 1) (invalid (w) 1)))\n", T, N, T, T, T, T, F, sym_name[t->cfn[x]]); }
    /* with a search index or a rollup, save and del rewrite their entries through calls the prover sees only as opaque
     * (summaries with post 1 in lib/search.pure and lib/table.pure), so "nothing outside the prefix changes" cannot be claimed; the entries' keys are built from the prefix,
     * and T.valid counts every key under it */
    if (!nsp) bprintf(o, "(prove %s.save-stays-inside ((d db) (r %s) (k bytes) i) (or %s (case %s.saved (%s.save d r) (ok (d2) %s) (taken (x) 1)%s)))\n", T, T, hyp, T, T, same, t->nc ? " (invalid (w) 1)" : "");
    if (npk < 4 && !nsp && !nact) { bprintf(o, "(prove %s.del-stays-inside ((d db)", T); tb_params(o, t, t->pk, npk); bprintf(o, " (k bytes) i) (or %s (let d2 (%s.del d", hyp, T); tb_names(o, t, t->pk, npk, ""); bprintf(o, ") %s)))\n", same); }
    /* a bytes field after the first sits at an offset decoded from the header: Z3 proves those in 5-10 s, near its
     * timeout, so they are claimed bounded- (every row whose fields are at most 8 bytes; full with function summaries) */
    /* an encrypted field's round trip is decrypt after encrypt, which the solver sees as two unrelated functions: tests carry it */
    for (int i = 0, nb = 0; i < t->nf; i++) { if (tb_ispk(t, i) >= 0) continue; if (t->fenc[i]) { nb++; continue; } const char *fn = sym_name[t->fsym[i]];
        bprintf(o, "(prove %s%s.codec-%s ((r %s) i) (let s (%s.dec", t->fty[i] == T_BYTES && nb++ ? "bounded-" : "", T, fn, T, T); tb_fields_of(o, t, t->pk, npk, "r"); bprintf(o, " (%s.enc r)) ", T);
        if (t->fopt[i] == 1) bprintf(o, "(case option<int> (. %s %s r) (none () (not (option.is-some<int> (. %s %s s)))) (some (x) (and (option.is-some<int> (. %s %s s)) (== (option.get<int> (. %s %s s) 0) x))))))\n", T, fn, T, fn, T, fn, T, fn);
        else if (t->fopt[i] == 2) bprintf(o, "(case option<bytes> (. %s %s r) (none () (not (option.is-some<bytes> (. %s %s s)))) (some (x) (let y (option.get<bytes> (. %s %s s) \"\") (and (option.is-some<bytes> (. %s %s s)) (and (== (len y) (len x)) (== (bget y i 0) (bget x i 0)))))))))\n", T, fn, T, fn, T, fn, T, fn);
        else if (t->fty[i] == T_INT) bprintf(o, "(== (. %s %s s) (. %s %s r))))\n", T, fn, T, fn);
        else bprintf(o, "(and (== (len (. %s %s s)) (len (. %s %s r))) (== (bget (. %s %s s) i 0) (bget (. %s %s r) i 0)))))\n", T, fn, T, fn, T, fn, T, fn); }
}
/* (migration M (from A) (to B) (via F)): F is (def F ((r A)) B ...) or (def F ((d db) (r A)) B ...), d the database
 * before the migration.  M : db -> M.result rewrites every row of A as a row of B (A's keys, indexes and stamp removed
 * first, so A and B may share a prefix), stops at the first unique clash, and stamps B's layout. */
static void migration_expand(SX *f, Buf *o) {
    if ((f->n != 5 && f->n != 6) || f->kid[1]->k != 1) die("(migration name (from table) (to table) (via fn) [(batch N)])");
    Migr *m = &migrs[nmigrs]; memset(m, 0, sizeof *m); m->sym = f->kid[1]->sym; m->vnp = -1;
    if (f->n == 6) { SX *c = f->kid[5]; if (c->k != 2 || c->n != 2 || c->kid[0]->k != 1 || strcmp(sym_name[c->kid[0]->sym], "batch") || c->kid[1]->k != 0 || c->kid[1]->v < 1)
            die("migration %s: (batch N) with N >= 1 rows per transaction", sym_name[m->sym]); m->batch = c->kid[1]->v; }
    for (int i = 2; i < 5; i++) { SX *c = f->kid[i]; if (c->k != 2 || c->n != 2 || c->kid[0]->k != 1 || c->kid[1]->k != 1) die("migration %s: (from table) (to table) (via fn)", sym_name[m->sym]);
        const char *h = sym_name[c->kid[0]->sym]; int s = c->kid[1]->sym;
        if (!strcmp(h, "from")) m->from = s; else if (!strcmp(h, "to")) m->to = s; else if (!strcmp(h, "via")) m->via = s; else die("migration %s: unknown clause %s", sym_name[m->sym], h); }
    Table *A = table_named(m->from), *B = table_named(m->to);
    if (!A || !B) die("migration %s: from and to name tables declared before it", sym_name[m->sym]);
    if (A == B) die("migration %s: from and to are the same table", sym_name[m->sym]);
    Def *F = defs[m->via]; if (!F || F->kind != D_FN) die("migration %s: via %s: define the row function before the migration", sym_name[m->sym], sym_name[m->via]);
    if (!(F->np == 1 && F->pty[0] == rec_of(A->sym)) && !(F->np == 2 && F->pty[0] == T_DB && F->pty[1] == rec_of(A->sym)) || F->rty != rec_of(B->sym))
        die("migration %s: via %s must be ((r %s)) %s or ((d db) (r %s)) %s", sym_name[m->sym], sym_name[m->via], tn(A), tn(B), tn(A), tn(B));
    m->vnp = F->np; nmigrs++; A->retired = 1;
    /* batched: A stays whole while B fills (so the old program can still read it), which needs B's keys apart from A's */
    if (m->batch && !strcmp(A->pre, B->pre)) die("migration %s: (batch N) needs %s and %s under different prefixes (the old rows stay until the switch)", sym_name[m->sym], tn(A), tn(B));
    const char *M = sym_name[m->sym], *a = tn(A), *b = tn(B);
    int vc = B->nc > 0; /* B has checks: a row F maps to an invalid one refuses the migration too (bad < 0: minus the check's number) */
    bprintf(o, "(rec %s.st (d db) (bad int) (at int))\n(sum %s.result (ok (d db)) (taken (index int) (row int))%s)\n", M, M, vc ? " (invalid (check int) (row int))" : "");
    bprintf(o, "(def %s.clear ((d db)) db (let lo (db-rank d ", M); tb_pre(o, A, 0, "", 0); bprintf(o, ") (let hi (db-rank d "); tb_pre(o, A, 3, "", 0); bprintf(o, ") (for i lo hi acc d (db-del acc (db-nth d i \"\"))))))\n");
    bprintf(o, "(def %s.step ((d0 db) (s %s.st) i) %s.st (if (%s (. %s.st bad s) 0) s\n  (case %s.saved (%s.save (. %s.st d s) (%s %s(%s.nth d0 i)))\n    (ok (d) (new %s.st d 0 0)) (taken (x) (new %s.st (. %s.st d s) x i))",
            M, M, M, vc ? "!=" : ">", M, b, b, M, sym_name[m->via], m->vnp == 2 ? "d0 " : "", a, M, M, M);
    if (vc) bprintf(o, " (invalid (w) (new %s.st (. %s.st d s) (- 0 (%s.rule-index w)) i))", M, M, b);
    bprintf(o, ")))\n");
    bprintf(o, "(def %s.finish ((d0 db) (d db)) db (%s.stamp ", M, b);
    if (A->npk == 1 && B->npk == 1) bprintf(o, "(let s (max (table.at64 (db-get d0 (%s.seq-key) \"\") 0) (table.at64 (db-get d (%s.seq-key) \"\") 0)) (if (> s 0) (db-put d (%s.seq-key) (table.be64 s)) d))", a, b, b); else bprintf(o, "d");
    bprintf(o, "))\n");
    bprintf(o, "(def %s ((d db)) %s.result (let s (for i 0 (%s.count d) s (new %s.st (%s.clear d) 0 0) (%s.step d s i))\n  (if (> (. %s.st bad s) 0) (make %s.result taken (. %s.st bad s) (. %s.st at s)) ", M, M, a, M, M, M, M, M, M, M);
    if (vc) bprintf(o, "(if (< (. %s.st bad s) 0) (make %s.result invalid (- 0 (. %s.st bad s)) (. %s.st at s)) ", M, M, M, M);
    bprintf(o, "(make %s.result ok (%s.finish d (. %s.st d s))))))%s\n", M, M, M, vc ? ")" : "");
    if (!m->batch) return;
    /* batched (pure migrate commits after each call; docs/tables.md, Batched migrations): M.next copies rows [c, c+n) of A
     * into B, c the cursor kept under A's prefix; A is untouched until M.switch stamps B and unstamps A in one small
     * transaction; M.sweep-from / M.sweep-to delete up to n keys of A's or B's range (A's leftovers after the switch,
     * B's partial copy after a refusal) */
    bprintf(o, "(def %s.cursor-key () bytes ", M); tb_pre(o, A, 2, "m", 1); bprintf(o, ")\n");
    bprintf(o, "(def %s.cursor ((d db)) (table.at64 (db-get d (%s.cursor-key) \"\") 0))\n", M, M);
    bprintf(o, "(def %s.left ((d db)) (- (%s.count d) (%s.cursor d)))\n", M, a, M);
    bprintf(o, "(def %s.next ((d db) n) %s.result (let lo (%s.cursor d) (let hi (min (%s.count d) (+ lo (max 1 n))) (let s (for i lo hi s (new %s.st d 0 0) (%s.step d s i))\n", M, M, M, a, M, M);
    bprintf(o, "  (if (> (. %s.st bad s) 0) (make %s.result taken (. %s.st bad s) (. %s.st at s)) ", M, M, M, M);
    if (vc) bprintf(o, "(if (< (. %s.st bad s) 0) (make %s.result invalid (- 0 (. %s.st bad s)) (. %s.st at s)) ", M, M, M, M);
    bprintf(o, "(make %s.result ok (db-put (. %s.st d s) (%s.cursor-key) (table.be64 hi))))))))%s\n", M, M, M, vc ? ")" : "");
    bprintf(o, "(def %s.forget ((d db)) db (db-del d (%s.cursor-key)))\n", M, M);
    bprintf(o, "(def %s.switch ((d db)) db (%s.finish d (db-del (db-del d (%s.cursor-key)) (%s.layout-key))))\n", M, M, M, a);
    for (int w = 0; w < 2; w++) { Table *X = w ? B : A;
        bprintf(o, "(def %s.sweep-%s ((d db) n) db (let a (db-rank d ", M, w ? "to" : "from"); tb_pre(o, X, 0, "", 0); bprintf(o, ") (let b (min (db-rank d "); tb_pre(o, X, 3, "", 0);
        bprintf(o, ") (+ a (max 1 n))) (for i a b acc d (db-del acc (db-nth d i \"\"))))))\n"); }
    bprintf(o, "(def %s.swept ((d db)) (== (db-rank d ", M); tb_pre(o, A, 0, "", 0); bprintf(o, ") (db-rank d "); tb_pre(o, A, 3, "", 0); bprintf(o, ")))\n");
}
/* (codec S): a stable, versioned encoding of a sum whose variant fields are int or bytes (docs/tables.md, Codecs), for
 * values that outlive the program that wrote them: queued jobs (lib/jobs.pure), a sum kept in a bytes column.
 *   (S.kind v)       the variant's id: 48 bits of BLAKE3 over the sum's name, the variant's name and its fields' names
 *                    and types.  Not its position, so reordering variants changes nothing stored, and changing a
 *                    variant's fields gives it a new id: an old value then decodes as unknown, never as the wrong thing.
 *   (S.args v)       the fields: a header of 8 bytes per field (an int, or a bytes field's length), then the contents
 *   (S.dec kind a)   S.decoded = (ok (v S)) or (unknown): unknown unless kind is a variant's and a decodes exactly
 *   (S.enc v), (S.of b)   kind and args in one bytes value, and back */
static u64 codec_kinds[1024]; static int codec_kind_sym[1024], ncodec_kinds;
static void cd_enc(Buf *o, int nf, const int *ty) { /* x0..x(nf-1) -> bytes: header (ints; each bytes field's end offset), contents */
    int parts = nf; for (int i = 0; i < nf; i++) parts += ty[i] == T_BYTES; if (!parts) { bput(o, "\"\"", 2); return; }
    tb_cats(o, parts); int k = 0;
    for (int i = 0; i < nf; i++) { if (ty[i] == T_INT) bprintf(o, "(table.be64 x%d)", i);
        else { int nb = 0; for (int j = 0; j <= i; j++) nb += ty[j] == T_BYTES; bprintf(o, "(table.be64 "); for (int j = 0; j < nb; j++) bprintf(o, "(+ "); bprintf(o, "%d", 8 * nf);
            for (int j = 0; j <= i; j++) if (ty[j] == T_BYTES) bprintf(o, " (len x%d))", j); bprintf(o, ")"); }
        if (k++) bput(o, ")", 1); }
    for (int i = 0; i < nf; i++) if (ty[i] == T_BYTES) { bprintf(o, "x%d", i); if (k++) bput(o, ")", 1); }
}
static int nf_or_one(int n) { return n ? n : 1; }
static void codec_expand(SX *f, Buf *o) {
    if (f->n != 2 || f->kid[1]->k != 1) die("(codec S) with S a sum declared before it");
    int ss = f->kid[1]->sym; Def *S = defs[ss]; const char *N = sym_name[ss];
    if (!S || S->kind != D_REC || !S->nv) die("codec %s: declare the sum before (codec %s)", N, N);
    u64 kind[256]; if (S->nv > 256) die("codec %s: at most 256 variants", N);
    for (int v = 0; v < S->nv; v++) { if (S->vnf[v] > 30) die("codec %s: at most 30 fields per variant", N);
        Buf l = { 0 }; bprintf(&l, "pure-codec-1 %s %s", N, sym_name[S->vname[v]]);
        for (int i = 0; i < S->vnf[v]; i++) { int ty = S->vfty[v][i]; if (ty != T_INT && ty != T_BYTES) die("codec %s: variant %s: only int and bytes fields", N, sym_name[S->vname[v]]); bprintf(&l, " %s %d", sym_name[S->vfname[v][i]], ty); }
        H h = hbytes(l.p, l.n); free(l.p); kind[v] = (h.a & 0xffffffffffffULL) | 1ULL << 47; /* 48 bits, never small: hand-numbered kinds stay apart */
        for (int i = 0; i < ncodec_kinds; i++) if (codec_kinds[i] == kind[v]) die("codec %s: variant %s's id collides with one of %s (rename a variant)", N, sym_name[S->vname[v]], sym_name[codec_kind_sym[i]]);
        if (ncodec_kinds == 1024) die("too many codec variants"); codec_kinds[ncodec_kinds] = kind[v]; codec_kind_sym[ncodec_kinds++] = ss; }
    #define ARMS(fmt_each) for (int v = 0; v < S->nv; v++) { bprintf(o, " (%s (", sym_name[S->vname[v]]); for (int i = 0; i < S->vnf[v]; i++) bprintf(o, i ? " x%d" : "x%d", i); bprintf(o, ") "); fmt_each; bprintf(o, ")"); }
    bprintf(o, "(sum %s.decoded (ok (v %s)) (unknown))\n", N, N);
    bprintf(o, "(def %s.kind ((v %s)) (case %s v", N, N, N); ARMS(bprintf(o, "%llu", (unsigned long long)kind[v])); bprintf(o, "))\n");
    for (int v = 0; v < S->nv; v++) { bprintf(o, "(def %s.%s.args (", N, sym_name[S->vname[v]]); for (int i = 0; i < S->vnf[v]; i++) bprintf(o, S->vfty[v][i] == T_INT ? "%sx%d" : "%s(x%d bytes)", i ? " " : "", i);
        bprintf(o, ") bytes "); cd_enc(o, S->vnf[v], S->vfty[v]); bprintf(o, ")\n"); }
    bprintf(o, "(def %s.args ((v %s)) bytes (case %s v", N, N, N); ARMS(bprintf(o, "(%s.%s.args", N, sym_name[S->vname[v]]); for (int i = 0; i < S->vnf[v]; i++) bprintf(o, " x%d", i); bprintf(o, ")")); bprintf(o, "))\n");
    /* decoding one variant: fields at offsets from the header; exact: lengths in [0, 2^32] summing, with it, to len a */
    for (int v = 0; v < S->nv; v++) { int nf = S->vnf[v], *ty = S->vfty[v], nb = 0; for (int i = 0; i < nf; i++) nb += ty[i] == T_BYTES;
        const char *V = sym_name[S->vname[v]];
        /* bytes fields' end offsets, from the header: nondecreasing from its end, the last one the value's length */
        bprintf(o, "(def %s.%s.fits ((a bytes)) ", N, V); for (int i = 0; i < nb; i++) bprintf(o, "(and ");
        { char prev[32]; snprintf(prev, sizeof prev, "%d", 8 * nf); int last = -1;
          for (int i = 0; i < nf; i++) if (ty[i] == T_BYTES) last = i;
          if (last < 0) bprintf(o, "(== (len a) %d)", 8 * nf); else bprintf(o, "(== (len a) (table.at64 a %d))", 8 * last);
          for (int i = 0; i < nf; i++) if (ty[i] == T_BYTES) { bprintf(o, " (<= %s (table.at64 a %d)))", prev, 8 * i); snprintf(prev, sizeof prev, "(table.at64 a %d)", 8 * i); } }
        bprintf(o, ")\n");
        bprintf(o, "(def %s.%s.dec ((a bytes)) %s (make %s %s", N, V, N, N, V);
        { char prev[32]; snprintf(prev, sizeof prev, "%d", 8 * nf);
          for (int i = 0; i < nf; i++) { if (ty[i] == T_INT) { bprintf(o, " (table.at64 a %d)", 8 * i); continue; }
              bprintf(o, " (table.slice a %s (table.at64 a %d))", prev, 8 * i); snprintf(prev, sizeof prev, "(table.at64 a %d)", 8 * i); } }
        bprintf(o, "))\n"); }
    bprintf(o, "(def %s.dec (kind (a bytes)) %s.decoded ", N, N);
    for (int v = 0; v < S->nv; v++) { const char *V = sym_name[S->vname[v]]; bprintf(o, "(if (and (== kind %llu) (%s.%s.fits a)) (make %s.decoded ok (%s.%s.dec a)) ", (unsigned long long)kind[v], N, V, N, N, V); }
    bprintf(o, "(make %s.decoded unknown)", N); for (int v = 0; v < S->nv; v++) bput(o, ")", 1); bprintf(o, ")\n");
    bprintf(o, "(def %s.enc ((v %s)) bytes (table.cat (table.be64 (%s.kind v)) (%s.args v)))\n", N, N, N, N);
    bprintf(o, "(def %s.of ((b bytes)) %s.decoded (if (< (len b) 8) (make %s.decoded unknown) (%s.dec (table.at64 b 0) (table.slice b 8 (len b)))))\n", N, N, N, N);
    /* claims: every value decodes back to itself, field by field.  A bytes field after the first sits at an offset
     * decoded from the header, and the exact-length check sums them: with two or more bytes fields in a variant, those
     * fields' claims are bounded- (Z3 proves them for lengths up to 8 in about 11 s; full with function summaries) */
    for (int v = 0; v < S->nv; v++) for (int fi = nf_or_one(S->vnf[v]) - 1, k0 = 0; k0 <= fi; k0++) { int nf = S->vnf[v], *ty = S->vfty[v];
        const char *V = sym_name[S->vname[v]]; int nball = 0; for (int i = 0; i < nf; i++) nball += ty[i] == T_BYTES; int bounded = nf && ty[k0] == T_BYTES && nball > 1;
        if (nf > 5 || nball > 2) break; /* a claim takes at most 6 parameters (the fields and i); past two bytes fields Z3 answers
                                           unknown even bounded, so those variants are left to tests until function summaries */
        if (nf) bprintf(o, "(prove %s%s.roundtrip-%s-%s (", bounded ? "bounded-" : "", N, V, sym_name[S->vfname[v][k0]]); else bprintf(o, "(prove %s.roundtrip-%s (", N, V);
        for (int i = 0; i < nf; i++) bprintf(o, ty[i] == T_INT ? "x%d " : "(x%d bytes) ", i); bprintf(o, "i) ");
        bprintf(o, "(case %s.decoded (%s.dec %llu (%s.%s.args", N, N, (unsigned long long)kind[v], N, V); for (int i = 0; i < nf; i++) bprintf(o, " x%d", i); bprintf(o, ")) (unknown () 0) (ok (w) (case %s w", N);
        for (int z = 0; z < S->nv; z++) { bprintf(o, " (%s (", sym_name[S->vname[z]]); for (int i = 0; i < S->vnf[z]; i++) bprintf(o, i ? " y%d" : "y%d", i); bprintf(o, ") ");
            if (z != v) { bprintf(o, "0)"); continue; }
            if (!nf) bprintf(o, "1"); else if (ty[k0] == T_INT) bprintf(o, "(== y%d x%d)", k0, k0); else bprintf(o, "(and (== (len y%d) (len x%d)) (== (bget y%d i 0) (bget x%d i 0)))", k0, k0, k0, k0);
            bprintf(o, ")"); }
        bprintf(o, "))))\n"); }
    /* S.args v is S.V.args of v's fields, and S.kind v is V's id, by their definitions: so these give every value's roundtrip */
    #undef ARMS
}
/* (cached NAME F): NAME is F, cached by `pure serve` on the bytes of its arguments (src/memo.c, docs/caching.md).
 * F takes up to 6 int and bytes parameters, the first of which may instead be a db, and returns int, bytes or a
 * record of int and bytes fields.  Without a db its result is a function of those bytes alone; with one, of those
 * bytes and the keys it read, which the runtime records and checks against every commit since. */
#define MEMO_MAX 64
static int memo_n, memo_sym[MEMO_MAX]; static u8 memo_mark[MAXSYM];
static int memo_rec_ok(int t) { if (tkind[t] != 3) return 0; Def *r = defs[telem[t]]; if (!r || r->kind != D_REC || r->nv) return 0; for (int i = 0; i < r->nf; i++) if (r->fty[i] != T_INT && r->fty[i] != T_BYTES) return 0; return 1; }
static void cached_expand(SX *f, Buf *o) {
    if (f->n != 3 || f->kid[1]->k != 1 || f->kid[2]->k != 1) die("(cached NAME F) with F defined before it");
    int ns = f->kid[1]->sym; const char *N = sym_name[ns]; Def *F = defs[f->kid[2]->sym];
    if (!F || F->kind != D_FN || F->native) die("cached %s: define %s before (cached %s %s)", N, sym_name[f->kid[2]->sym], N, sym_name[f->kid[2]->sym]);
    for (int i = 0; i < F->np; i++) if (F->pty[i] != T_INT && F->pty[i] != T_BYTES && !(i == 0 && F->pty[i] == T_DB)) die("cached %s: %s's parameters must be int or bytes, after an optional db first (a cached result depends only on its arguments and the keys it read)", N, sym_name[F->sym]);
    if (F->rty != T_INT && F->rty != T_BYTES && !memo_rec_ok(F->rty)) die("cached %s: %s must return int, bytes or a record of int and bytes fields", N, sym_name[F->sym]);
    if (memo_n == MEMO_MAX) die("at most %d cached functions", MEMO_MAX);
    memo_sym[memo_n++] = ns; memo_mark[ns] = 1;
    bprintf(o, "(def %s (", N); for (int i = 0; i < F->np; i++) bprintf(o, F->pty[i] == T_INT ? "%sp%d" : F->pty[i] == T_DB ? "%s(p%d db)" : "%s(p%d bytes)", i ? " " : "", i);
    bprintf(o, ") %s (%s", F->rty == T_INT ? "int" : F->rty == T_BYTES ? "bytes" : sym_name[telem[F->rty]], sym_name[F->sym]);
    for (int i = 0; i < F->np; i++) bprintf(o, " p%d", i); bprintf(o, "))\n");
}
static void tb_commit(void) { /* the edit was accepted: the table's new declaration replaces its old one, or joins the list */
    if (tb_pending < 0) return; int i = 0; while (i < ntbls && tbls[i].sym != tbls[tb_pending].sym) i++;
    if (i < ntbls) tbls[i] = tbls[tb_pending]; else ntbls++; tb_pending = -1;
}
/* A def or prove with more than 6 parameters: parameters 6 on travel in a record NAME%args, built at each call
 * (ast.c, conv) and unpacked by lets at the top of the body.  Calls stay six registers wide, so codegen, tests and
 * proofs see an ordinary 6-parameter definition; the price is one small block per call. */
static int wide_def(SX *f) {
    if (f->k != 2 || f->n < 4 || f->kid[0]->k != 1 || f->kid[1]->k != 1 || f->kid[2]->k != 2 || f->kid[2]->n <= 6) return 0;
    const char *h = sym_name[f->kid[0]->sym]; return !strcmp(h, "def") || !strcmp(h, "prove");
}
static void wide_expand(SX *f, Buf *o) {
    const char *nm = sym_name[f->kid[1]->sym]; SX *ps = f->kid[2]; int np = ps->n;
    bprintf(o, "(rec %s%%args", nm);
    for (int i = 5; i < np; i++) { SX *p = ps->kid[i]; if (p->k == 2 && (p->n != 2 || p->kid[0]->k != 1)) die("param: x or (x T)");
        if (p->k == 2) bprintf(o, " (%s %.*s)", sym_name[p->kid[0]->sym], p->kid[1]->srclen, p->kid[1]->src); else if (p->k == 1) bprintf(o, " (%s int)", sym_name[p->sym]); else die("param: x or (x T)"); }
    bprintf(o, ")\n(%s %s (", sym_name[f->kid[0]->sym], nm);
    for (int i = 0; i < 5; i++) bprintf(o, "%.*s ", ps->kid[i]->srclen, ps->kid[i]->src);
    bprintf(o, "(args%% %s%%args))", nm);
    for (int i = 3; i < f->n - 1; i++) bprintf(o, " %.*s", f->kid[i]->srclen, f->kid[i]->src);
    for (int i = 5; i < np; i++) { SX *p = ps->kid[i]; int s = p->k == 2 ? p->kid[0]->sym : p->sym; bprintf(o, " (let %s (. %s%%args %s args%%)", sym_name[s], nm, sym_name[s]); }
    SX *b = f->kid[f->n - 1]; bprintf(o, " %.*s", b->srclen, b->src); for (int i = 5; i < np; i++) bput(o, ")", 1); bput(o, ")\n", 2);
}
static int expand_form(SX *f, Buf *o) {
    if (wide_def(f)) { wide_expand(f, o); return 1; }
    if (f->k != 2 || f->n < 1 || f->kid[0]->k != 1) return 0; const char *h = sym_name[f->kid[0]->sym];
    if (!strcmp(h, "table")) { table_expand(f, o); return 1; }
    if (!strcmp(h, "migration")) { migration_expand(f, o); return 1; }
    if (!strcmp(h, "codec")) { codec_expand(f, o); return 1; }
    if (!strcmp(h, "cached")) { cached_expand(f, o); return 1; }
    return 0;
}
