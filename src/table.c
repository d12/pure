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
#define TB_MAXF 32
#define TB_MAXI 16
typedef struct { int sym; char pre[64]; int nf, fsym[TB_MAXF], fty[TB_MAXF]; int npk, pk[6]; int ni, iuniq[TB_MAXI], isym[TB_MAXI], inf[TB_MAXI], ifl[TB_MAXI][6]; H layout; int retired; } Table;
typedef struct { int sym, from, to, via, vnp; } Migr;
static Table tbls[256]; static int ntbls; static Migr migrs[256]; static int nmigrs;
static Table *table_named(int sym) { for (int i = 0; i < ntbls; i++) if (tbls[i].sym == sym) return &tbls[i]; return NULL; }
static void tb_lit(Buf *b, const char *s, int n) { /* a Pure string literal for any bytes */
    bput(b, "\"", 1); for (int i = 0; i < n; i++) { u8 c = s[i]; if (c >= 32 && c < 127 && c != '"' && c != '\\') bput(b, &c, 1); else bprintf(b, "\\x%02x", c); } bput(b, "\"", 1);
}
static void tb_pre(Buf *b, Table *t, int tag, const char *rest, int nrest) { char k[160]; int n = strlen(t->pre); memcpy(k, t->pre, n); k[n++] = tag; memcpy(k + n, rest, nrest); tb_lit(b, k, n + nrest); }
/* an index is named in its keys by its position, one byte: keys of different indexes differ at a fixed offset,
 * which the solver sees at once (names there made a two-unique-index save-finds claim time out) */
static void tb_ixp(Buf *b, Table *t, int x) { char k[1] = { (char)(x + 1) }; tb_pre(b, t, 1, k, 1); }
static int tb_field(Table *t, int sym) { for (int i = 0; i < t->nf; i++) if (t->fsym[i] == sym) return i; return -1; }
static int tb_ispk(Table *t, int f) { for (int i = 0; i < t->npk; i++) if (t->pk[i] == f) return i; return -1; }
static const char *tn(Table *t) { return sym_name[t->sym]; }
/* (table.cat (table.cat a b) c)... over n parts emitted by part(i) */
static void tb_enc_val(Buf *b, Table *t, int f, const char *x) { /* order-preserving key encoding of field f's value x */
    bprintf(b, t->fty[f] == T_INT ? "(table.key-int %s)" : "(table.key-bytes %s)", x);
}
static void bputs_(Buf *b, const char *s) { bput(b, s, strlen(s)); }
static void tb_cats(Buf *b, int n) { for (int i = 1; i < n; i++) bprintf(b, "(table.cat "); }
static void tb_parse(SX *f, Table *t) {
    memset(t, 0, sizeof *t);
    if (f->n < 4 || f->kid[1]->k != 1 || f->kid[2]->k != 3) die("(table name \"prefix\" (field int|bytes)... (key f...) (unique ix f...)... (index ix f...)...)");
    t->sym = f->kid[1]->sym; SX *p = f->kid[2];
    if (p->v < 1 || p->v > 32) die("table %s: prefix of 1 to 32 bytes", tn(t));
    for (int i = 0; i < p->v; i++) if (p->str[i] < 32 || p->str[i] > 126) die("table %s: prefix bytes are printable ASCII", tn(t));
    memcpy(t->pre, p->str, p->v);
    for (int i = 0; i < ntbls; i++) if (tbls[i].sym == t->sym) die("table %s is already declared", tn(t));
    for (int i = 3; i < f->n; i++) { SX *c = f->kid[i]; if (c->k != 2 || c->n < 2 || c->kid[0]->k != 1) die("table %s: clause (field T), (key f...), (unique ix f...) or (index ix f...)", tn(t));
        const char *h = sym_name[c->kid[0]->sym];
        if (!strcmp(h, "key")) { if (t->npk) die("table %s: one key clause", tn(t)); if (c->n - 1 > 5) die("table %s: at most 5 key fields", tn(t));
            for (int j = 1; j < c->n; j++) { int fi = c->kid[j]->k == 1 ? tb_field(t, c->kid[j]->sym) : -1; if (fi < 0 || t->fty[fi] != T_INT) die("table %s: key fields are int fields declared before the key clause", tn(t));
                if (tb_ispk(t, fi) >= 0) die("table %s: key field repeated", tn(t)); t->pk[t->npk++] = fi; } }
        else if (!strcmp(h, "unique") || !strcmp(h, "index")) { if (t->ni == TB_MAXI) die("table %s: at most %d indexes", tn(t), TB_MAXI); int x = t->ni++;
            t->iuniq[x] = h[0] == 'u'; if (c->n < 3 || c->kid[1]->k != 1) die("table %s: (%s ix f...)", tn(t), h); t->isym[x] = c->kid[1]->sym;
            if (strlen(sym_name[t->isym[x]]) > 48) die("table %s: index name too long", tn(t));
            for (int j = 0; j < x; j++) if (t->isym[j] == t->isym[x]) die("table %s: index %s repeated", tn(t), sym_name[t->isym[x]]);
            t->inf[x] = c->n - 2; if (t->inf[x] > 4) die("table %s: at most 4 fields per index", tn(t));
            for (int j = 2; j < c->n; j++) { int fi = c->kid[j]->k == 1 ? tb_field(t, c->kid[j]->sym) : -1; if (fi < 0) die("table %s: index %s names an unknown field", tn(t), sym_name[t->isym[x]]); t->ifl[x][j - 2] = fi; } }
        else { if (c->n != 2 || c->kid[1]->k != 1) die("table %s: field (name int) or (name bytes)", tn(t));
            if (t->npk || t->ni) die("table %s: fields come before the key and index clauses", tn(t));
            int ty = parse_type(c->kid[1]); if (ty != T_INT && ty != T_BYTES) die("table %s: field %s: only int and bytes fields", tn(t), h);
            if (tb_field(t, c->kid[0]->sym) >= 0) die("table %s: duplicate field %s", tn(t), h); if (t->nf == TB_MAXF) die("table %s: at most %d fields", tn(t), TB_MAXF);
            t->fsym[t->nf] = c->kid[0]->sym; t->fty[t->nf++] = ty; } }
    if (!t->npk) die("table %s: needs (key f...)", tn(t));
    for (int x = 0; x < t->ni; x++) if (t->inf[x] + (t->iuniq[x] ? 0 : t->npk) > 6) die("table %s: index %s: its fields plus (for a non-unique index) the key fields exceed 6", tn(t), sym_name[t->isym[x]]);
    /* the layout: everything that decides which bytes a row and its index entries occupy */
    Buf l = { 0 }; bprintf(&l, "pure-table-2 %s", t->pre); bput(&l, "", 1);
    for (int i = 0; i < t->nf; i++) bprintf(&l, "f %s %d;", sym_name[t->fsym[i]], t->fty[i]);
    for (int i = 0; i < t->npk; i++) bprintf(&l, "k %d;", t->pk[i]);
    for (int x = 0; x < t->ni; x++) { bprintf(&l, "%c %s", t->iuniq[x] ? 'u' : 'i', sym_name[t->isym[x]]); for (int j = 0; j < t->inf[x]; j++) bprintf(&l, " %d", t->ifl[x][j]); bput(&l, ";", 1); }
    t->layout = hbytes(l.p, l.n); free(l.p);
}
/* parameter lists and argument lists naming the key fields / an index's fields */
static void tb_names(Buf *b, Table *t, const int *fl, int n, const char *pfx) { for (int i = 0; i < n; i++) bprintf(b, " %s%s", pfx, sym_name[t->fsym[fl[i]]]); }
static void tb_params(Buf *b, Table *t, const int *fl, int n) { for (int i = 0; i < n; i++) bprintf(b, t->fty[fl[i]] == T_INT ? " %s" : " (%s bytes)", sym_name[t->fsym[fl[i]]]); }
static void tb_fields_of(Buf *b, Table *t, const int *fl, int n, const char *r) { for (int i = 0; i < n; i++) bprintf(b, " (. %s %s %s)", tn(t), sym_name[t->fsym[fl[i]]], r); }
/* encoding of values named by args (each a printf %s of the field name): cat of key encodings */
static void tb_encs_raw(Buf *b, Table *t, const int *fl, int n, const char *r, int rawlast) { /* rawlast: a bytes value that ends the key needs no length */
    if (!n) { bput(b, "\"\"", 2); return; }
    tb_cats(b, n); for (int i = 0; i < n; i++) { char x[160]; if (r) snprintf(x, sizeof x, "(. %s %s %s)", tn(t), sym_name[t->fsym[fl[i]]], r); else snprintf(x, sizeof x, "%s", sym_name[t->fsym[fl[i]]]);
        if (rawlast && i == n - 1 && t->fty[fl[i]] == T_BYTES) bputs_(b, x); else tb_enc_val(b, t, fl[i], x); if (i) bput(b, ")", 1); }
}
static void tb_encs(Buf *b, Table *t, const int *fl, int n, const char *r) { tb_encs_raw(b, t, fl, n, r, 0); }
static void table_expand(SX *f, Buf *o) {
    if (ntbls == 256) die("too many tables"); Table *t = &tbls[ntbls]; tb_parse(f, t); ntbls++;
    const char *T = tn(t); int npk = t->npk, kb = 8 * npk, onepk = npk == 1;
    int nv = 0, vf[TB_MAXF]; for (int i = 0; i < t->nf; i++) if (tb_ispk(t, i) < 0) vf[nv++] = i; /* value fields, in record order */
    int hdr = 8 * nv; char pkn[64]; snprintf(pkn, sizeof pkn, "%s", sym_name[t->fsym[t->pk[0]]]);
    /* the record */
    bprintf(o, "(rec %s", T); for (int i = 0; i < t->nf; i++) bprintf(o, " (%s %s)", sym_name[t->fsym[i]], t->fty[i] == T_INT ? "int" : "bytes"); bprintf(o, ")\n");
    bprintf(o, "(sum %s.saved (ok (d db)) (taken (index int)))\n", T);
    bprintf(o, "(def %s.layout () bytes ", T); { u8 h[16]; memcpy(h, &t->layout.a, 8); memcpy(h + 8, &t->layout.b, 8); tb_lit(o, (char *)h, 16); } bprintf(o, ")\n");
    bprintf(o, "(def %s.rows () bytes ", T); tb_pre(o, t, 0, "", 0); bprintf(o, ")\n");
    bprintf(o, "(def %s.layout-key () bytes ", T); tb_pre(o, t, 2, "l", 1); bprintf(o, ")\n");
    bprintf(o, "(def %s.seq-key () bytes ", T); tb_pre(o, t, 2, "s", 1); bprintf(o, ")\n");
    /* keys */
    bprintf(o, "(def %s.key (", T); tb_params(o, t, t->pk, npk); bprintf(o, ") bytes (table.cat (%s.rows) ", T); tb_encs(o, t, t->pk, npk, NULL); bprintf(o, "))\n");
    bprintf(o, "(def %s.pk-of ((r %s)) bytes ", T, T); tb_encs(o, t, t->pk, npk, "r"); bprintf(o, ")\n");
    bprintf(o, "(def %s.key-of ((r %s)) bytes (table.cat (%s.rows) (%s.pk-of r)))\n", T, T, T, T);
    /* the codec: header of 8-byte ints and lengths, then the bytes fields' contents */
    bprintf(o, "(def %s.enc ((r %s)) bytes ", T, T);
    { int parts = nv; for (int i = 0; i < nv; i++) parts += t->fty[vf[i]] == T_BYTES; if (!parts) bput(o, "\"\"", 2);
      tb_cats(o, parts); int k = 0;
      for (int i = 0; i < nv; i++) { const char *fn = sym_name[t->fsym[vf[i]]]; if (t->fty[vf[i]] == T_INT) bprintf(o, "(table.be64 (. %s %s r))", T, fn); else bprintf(o, "(table.be64 (len (. %s %s r)))", T, fn); if (k++) bput(o, ")", 1); }
      for (int i = 0; i < nv; i++) if (t->fty[vf[i]] == T_BYTES) { bprintf(o, "(. %s %s r)", T, sym_name[t->fsym[vf[i]]]); if (k++) bput(o, ")", 1); } }
    bprintf(o, ")\n");
    /* decode: lets for each bytes field's length and start, then the record */
    bprintf(o, "(def %s.dec (", T); tb_params(o, t, t->pk, npk); bprintf(o, " (v bytes)) %s ", T);
    { int nb = 0; char at[32] = "0"; snprintf(at, sizeof at, "%d", hdr);
      for (int i = 0; i < nv; i++) if (t->fty[vf[i]] == T_BYTES) { bprintf(o, "(let n%d (table.at64 v %d) (let a%d %s ", i, 8 * i, i, nb ? at : at); snprintf(at, sizeof at, "(+ a%d n%d)", i, i); nb++; }
      bprintf(o, "(new %s", T);
      for (int i = 0; i < t->nf; i++) { int k = tb_ispk(t, i); if (k >= 0) { bprintf(o, " %s", sym_name[t->fsym[i]]); continue; }
          int j = 0; while (vf[j] != i) j++;
          if (t->fty[i] == T_INT) bprintf(o, " (table.at64 v %d)", 8 * j); else bprintf(o, " (table.field v a%d n%d)", j, j); }
      bprintf(o, ")"); for (int i = 0; i < 2 * nb; i++) bput(o, ")", 1); }
    bprintf(o, ")\n");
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
        /* a unique entry's key ends with its values, so a bytes value last needs no length (shorter keys, easier proofs) */
        bprintf(o, "(def %s.%s.prefix (", T, I); tb_params(o, t, fl, n); bprintf(o, ") bytes (table.cat "); tb_ixp(o, t, x); bput(o, " ", 1); tb_encs_raw(o, t, fl, n, NULL, t->iuniq[x]); bprintf(o, "))\n");
        if (t->iuniq[x]) {
            bprintf(o, "(def %s.%s.of ((r %s)) bytes (%s.%s.prefix", T, I, T, T, I); tb_fields_of(o, t, fl, n, "r"); bprintf(o, "))\n");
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
    bprintf(o, "(def %s.unlink ((d db) (r %s)) db ", T, T); for (int x = 0; x < t->ni; x++) bprintf(o, "(db-del "); bprintf(o, "d"); for (int x = 0; x < t->ni; x++) bprintf(o, " (%s.%s.of r))", T, sym_name[t->isym[x]]); bprintf(o, ")\n");
    bprintf(o, "(def %s.link ((d db) (r %s)) db ", T, T); for (int x = 0; x < t->ni; x++) bprintf(o, "(db-put "); bprintf(o, "d");
    for (int x = 0; x < t->ni; x++) bprintf(o, t->iuniq[x] ? " (%s.%s.of r) (%s.pk-of r))" : " (%s.%s.of r) \"\")", T, sym_name[t->isym[x]], T); bprintf(o, ")\n");
    bprintf(o, "(def %s.write ((d db) (r %s)) db (let k (%s.key-of r) (let d1 (if (db-has d k) (%s.unlink d (%s.at d k)) d) (%s.link (db-put ", T, T, T, T, T, T);
    if (onepk) bprintf(o, "(let s (table.at64 (db-get d1 (%s.seq-key) \"\") 0) (if (> (. %s %s r) s) (db-put d1 (%s.seq-key) (table.be64 (. %s %s r))) d1))", T, T, pkn, T, T, pkn); else bprintf(o, "d1");
    bprintf(o, " k (%s.enc r)) r))))\n", T);
    bprintf(o, "(def %s.save ((d db) (r %s)) %s.saved ", T, T, T); int nu = 0;
    for (int x = 0; x < t->ni; x++) if (t->iuniq[x]) { bprintf(o, "(if (%s.%s.clash d r) (make %s.saved taken %d) ", T, sym_name[t->isym[x]], T, x + 1); nu++; }
    bprintf(o, "(make %s.saved ok (%s.write d r))", T, T); for (int i = 0; i < nu; i++) bput(o, ")", 1); bprintf(o, ")\n");
    bprintf(o, "(def %s.del ((d db)", T); tb_params(o, t, t->pk, npk); bprintf(o, ") db (let k (%s.key", T); tb_names(o, t, t->pk, npk, ""); bprintf(o, ") (if (db-has d k) (db-del (%s.unlink d (%s.at d k)) k) d)))\n", T, T);
    /* layout stamp and the consistency check the migrator runs before it commits */
    bprintf(o, "(def %s.stamp ((d db)) db (db-put d (%s.layout-key) (%s.layout)))\n", T, T, T);
    bprintf(o, "(def %s.stamped ((d db)) (let v (db-get d (%s.layout-key) \"\") (let l (%s.layout) (and (== (len v) 16) (and (== (table.at64 v 0) (table.at64 l 0)) (== (table.at64 v 8) (table.at64 l 8)))))))\n", T, T, T);
    bprintf(o, "(def %s.empty ((d db)) (== (db-rank d ", T); tb_pre(o, t, 0, "", 0); bprintf(o, ") (db-rank d "); tb_pre(o, t, 3, "", 0); bprintf(o, ")))\n");
    bprintf(o, "(def %s.row-ok ((d db) (k bytes)) (let r (%s.at d k) ", T, T); for (int x = 0; x < t->ni; x++) bprintf(o, "(and ");
    bprintf(o, "(and (== (len k) %d) (%s.value-ok (db-get d k \"\")))", rl + kb, T);
    for (int x = 0; x < t->ni; x++) bprintf(o, t->iuniq[x] ? " (and (not (%s.%s.clash d r)) (db-has d (%s.%s.of r))))" : " (db-has d (%s.%s.of r)))", T, sym_name[t->isym[x]], T, sym_name[t->isym[x]]);
    bprintf(o, "))\n");
    /* every key in [P\0, P\1) is a well-formed row with all its index entries, and each index holds exactly as many keys
     * as there are rows: so the index entries are exactly the rows' (non-unique entries name their pk, unique ones are checked) */
    bprintf(o, "(def %s.valid ((d db)) (let lo (db-rank d (%s.rows)) (let n (- (db-rank d ", T, T); tb_pre(o, t, 1, "", 0); bprintf(o, ") lo)\n  ");
    for (int x = 0; x < t->ni; x++) { bprintf(o, "(and (== n (- (db-rank d "); { char k[1] = { (char)(x + 2) }; tb_pre(o, t, 1, k, 1); } bprintf(o, ") (db-rank d "); tb_ixp(o, t, x); bprintf(o, "))) "); }
    if (onepk) bprintf(o, "(and (or (== n 0) (<= (table.at-key-int (db-nth d (+ lo (- n 1)) \"\") %d) (table.at64 (db-get d (%s.seq-key) \"\") 0))) ", rl, T); /* ids are never reused */
    bprintf(o, "(for i 0 n ok 1 (and ok (%s.row-ok d (db-nth d (+ lo i) \"\"))))", T); if (onepk) bput(o, ")", 1); for (int x = 0; x < t->ni; x++) bput(o, ")", 1); bprintf(o, ")))\n");
    /* claims, for every database (no invariant assumed): a save that succeeds stores the row and its unique entries, a
     * delete removes the row, neither touches a key outside the table's prefix, and the codec gives back every field */
    char hyp[512]; { int n = 0, pl = strlen(t->pre); for (int i = 0; i < pl; i++) n += snprintf(hyp + n, sizeof hyp - n, i + 1 < pl ? "(and (== (bget k %d 0) %d) " : "(== (bget k %d 0) %d)", i, (u8)t->pre[i]);
      for (int i = 1; i < pl; i++) n += snprintf(hyp + n, sizeof hyp - n, ")"); }
    const char *same = "(let a (db-get d2 k \"?\") (let b (db-get d k \"?\") (and (== (len a) (len b)) (== (bget a i 0) (bget b i 0)))))";
    bprintf(o, "(prove %s.save-has ((d db) (r %s)) (case %s.saved (%s.save d r) (ok (d2) (%s.has d2", T, T, T, T, T); tb_fields_of(o, t, t->pk, npk, "r"); bprintf(o, ")) (taken (x) 1)))\n");
    /* reading one unique entry back through the puts of later ones needs their keys told apart; with bytes values on
     * both sides the solver often gives up past length 8, so those claims (not the last unique index's) are bounded- */
    int lastu = -1; for (int x = 0; x < t->ni; x++) if (t->iuniq[x]) lastu = x;
    for (int x = 0; x < t->ni; x++) if (t->iuniq[x]) { const char *I = sym_name[t->isym[x]];
        bprintf(o, "(prove %s%s.save-finds-%s ((d db) (r %s)) (case %s.saved (%s.save d r) (ok (d2) (let f (%s.%s d2", x == lastu ? "" : "bounded-", T, I, T, T, T, T, I); tb_fields_of(o, t, t->ifl[x], t->inf[x], "r"); bprintf(o, ") ");
        for (int i = 1; i < npk; i++) bprintf(o, "(and "); for (int i = 0; i < npk; i++) { const char *kf = sym_name[t->fsym[t->pk[i]]]; bprintf(o, "(== (. %s %s f) (. %s %s r))", T, kf, T, kf); if (i) bput(o, ")", 1); }
        bprintf(o, ")) (taken (x) 1)))\n"); }
    bprintf(o, "(prove %s.del-removes ((d db)", T); tb_params(o, t, t->pk, npk); bprintf(o, ") (not (%s.has (%s.del d", T, T); tb_names(o, t, t->pk, npk, ""); bprintf(o, ")"); tb_names(o, t, t->pk, npk, ""); bprintf(o, ")))\n");
    bprintf(o, "(prove %s.save-stays-inside ((d db) (r %s) (k bytes) i) (or %s (case %s.saved (%s.save d r) (ok (d2) %s) (taken (x) 1))))\n", T, T, hyp, T, T, same);
    if (npk < 4) { bprintf(o, "(prove %s.del-stays-inside ((d db)", T); tb_params(o, t, t->pk, npk); bprintf(o, " (k bytes) i) (or %s (let d2 (%s.del d", hyp, T); tb_names(o, t, t->pk, npk, ""); bprintf(o, ") %s)))\n", same); }
    /* a bytes field after the first sits at an offset decoded from the header: Z3 proves those in 5-10 s, near its
     * timeout, so they are claimed bounded- (every row whose fields are at most 8 bytes; full with function summaries) */
    for (int i = 0, nb = 0; i < t->nf; i++) { if (tb_ispk(t, i) >= 0) continue; const char *fn = sym_name[t->fsym[i]];
        bprintf(o, "(prove %s%s.codec-%s ((r %s) i) (let s (%s.dec", t->fty[i] == T_BYTES && nb++ ? "bounded-" : "", T, fn, T, T); tb_fields_of(o, t, t->pk, npk, "r"); bprintf(o, " (%s.enc r)) ", T);
        if (t->fty[i] == T_INT) bprintf(o, "(== (. %s %s s) (. %s %s r))))\n", T, fn, T, fn);
        else bprintf(o, "(and (== (len (. %s %s s)) (len (. %s %s r))) (== (bget (. %s %s s) i 0) (bget (. %s %s r) i 0)))))\n", T, fn, T, fn, T, fn, T, fn); }
}
/* (migration M (from A) (to B) (via F)): F is (def F ((r A)) B ...) or (def F ((d db) (r A)) B ...), d the database
 * before the migration.  M : db -> M.result rewrites every row of A as a row of B (A's keys, indexes and stamp removed
 * first, so A and B may share a prefix), stops at the first unique clash, and stamps B's layout. */
static void migration_expand(SX *f, Buf *o) {
    if (f->n != 5 || f->kid[1]->k != 1) die("(migration name (from table) (to table) (via fn))");
    Migr *m = &migrs[nmigrs]; memset(m, 0, sizeof *m); m->sym = f->kid[1]->sym; m->vnp = -1;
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
    const char *M = sym_name[m->sym], *a = tn(A), *b = tn(B);
    bprintf(o, "(rec %s.st (d db) (bad int) (at int))\n(sum %s.result (ok (d db)) (taken (index int) (row int)))\n", M, M);
    bprintf(o, "(def %s.clear ((d db)) db (let lo (db-rank d ", M); tb_pre(o, A, 0, "", 0); bprintf(o, ") (let hi (db-rank d "); tb_pre(o, A, 3, "", 0); bprintf(o, ") (for i lo hi acc d (db-del acc (db-nth d i \"\"))))))\n");
    bprintf(o, "(def %s.step ((d0 db) (s %s.st) i) %s.st (if (> (. %s.st bad s) 0) s\n  (case %s.saved (%s.save (. %s.st d s) (%s %s(%s.nth d0 i)))\n    (ok (d) (new %s.st d 0 0)) (taken (x) (new %s.st (. %s.st d s) x i)))))\n",
            M, M, M, M, b, b, M, sym_name[m->via], m->vnp == 2 ? "d0 " : "", a, M, M, M);
    bprintf(o, "(def %s.finish ((d0 db) (d db)) db (%s.stamp ", M, b);
    if (A->npk == 1 && B->npk == 1) bprintf(o, "(let s (max (table.at64 (db-get d0 (%s.seq-key) \"\") 0) (table.at64 (db-get d (%s.seq-key) \"\") 0)) (if (> s 0) (db-put d (%s.seq-key) (table.be64 s)) d))", a, b, b); else bprintf(o, "d");
    bprintf(o, "))\n");
    bprintf(o, "(def %s ((d db)) %s.result (let s (for i 0 (%s.count d) s (new %s.st (%s.clear d) 0 0) (%s.step d s i))\n  (if (> (. %s.st bad s) 0) (make %s.result taken (. %s.st bad s) (. %s.st at s)) (make %s.result ok (%s.finish d (. %s.st d s))))))\n",
            M, M, a, M, M, M, M, M, M, M, M, M, M);
}
static int expand_form(SX *f, Buf *o) {
    if (f->k != 2 || f->n < 1 || f->kid[0]->k != 1) return 0; const char *h = sym_name[f->kid[0]->sym];
    if (!strcmp(h, "table")) { table_expand(f, o); return 1; }
    if (!strcmp(h, "migration")) { migration_expand(f, o); return 1; }
    return 0;
}
