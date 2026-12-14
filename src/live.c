/* ------------------------------------------------------------ long-lived connections and server push (docs/live.md)
 * #include'd by host.c.  Protocol-neutral: the host keeps, per connection, three things a program returns by field name.
 *   state  (bytes) the connection's state, given back as the input's `state` on every later call (framer, entry, push)
 *          and "" on a new connection.  It is the only thing that outlives a call on a connection, so a connection
 *          is a fold of pure steps over its messages: a test replays a connection by threading `state` by hand.
 *   topics (bytes) 8-byte big-endian topic ids: the connection's subscriptions, replaced by every result that has
 *          the field.  The host indexes them (topic -> connections) in each worker.
 *   notify (bytes) 8-byte topic ids to publish once this call's commit is done (the --tick result may have it too).
 * --push FN, (def FN ((d db) (x I)) P ...) or without the db, runs when a topic a connection holds was published:
 * on a snapshot that contains the commit that published it, with `in` = the topics that fired (8 bytes each,
 * deduplicated; every topic it holds when more than 64 fired or the ring overran) and `state` = the connection's.
 * P is read like a framed entry's result (out, close, state, topics, notify, db).  Several publications before a
 * push are one push, so a push must read what is new from the database (a cursor in `state`), never assume one
 * call per event: that is also what makes a lost or coalesced wake harmless.  Its answer waits, like any answer,
 * until what it read is durable.
 * Publication crosses workers through a ring in shared memory (fetch-add a slot, write the topic, then its stamp)
 * and a pipe per worker to wake its event loop; a worker that falls a whole ring behind wakes every subscriber. */
#define LV_RING (1u << 16)
#define LV_NB (1u << 16)
#define LV_MAXSTATE ((size_t)1 << 20)
#define LV_MAXTOPICS 4096
typedef struct Sub { u64 t; Conn *c; struct Sub *bn, *bp; } Sub;
typedef struct { u64 head, pad[7]; u64 t[LV_RING], s[LV_RING]; } LvRing;
static LvRing *lv_r; static u64 lv_pos; static int lv_pipe[DBS_MAXW][2], lv_nw; static Conn lv_pc; /* lv_pc: this worker's wake pipe's marker */
static Def *hst_p; static OutK hst_po; static Sub *lv_b[LV_NB]; static Conn **lv_wq; static int lv_nq, lv_cq;
static u64 lv_conns, lv_nsubs, lv_pushes, lv_pubs, lv_overruns;
static u32 lv_hash(u64 t) { t ^= t >> 33; t *= 0xff51afd7ed558ccdULL; t ^= t >> 33; return (u32)t & (LV_NB - 1); }
static u64 lv_be64(const u8 *p) { u64 v = 0; for (int i = 0; i < 8; i++) v = v << 8 | p[i]; return v; }
static void lv_unsub(Conn *c) {
    for (int i = 0; i < c->nsub; i++) { Sub *s = &c->subs[i]; if (s->bp) s->bp->bn = s->bn; else lv_b[lv_hash(s->t)] = s->bn; if (s->bn) s->bn->bp = s->bp; }
    lv_nsubs -= c->nsub; if (c->nsub) lv_conns--; free(c->subs); c->subs = 0; c->nsub = 0;
}
static void lv_subscribe(Conn *c, const u8 *p, i64 n) { /* replace c's topics with p's; unchanged topics cost one compare each */
    int k = (int)(n / 8); if (k > LV_MAXTOPICS) { c->close = 1; k = 0; }
    if (k == c->nsub) { int same = 1; for (int i = 0; i < k && same; i++) same = c->subs[i].t == lv_be64(p + 8 * i); if (same) return; }
    lv_unsub(c); if (!k) return;
    c->subs = xcalloc(k, sizeof(Sub)); c->nsub = k; lv_nsubs += k; lv_conns++;
    for (int i = 0; i < k; i++) { Sub *s = &c->subs[i]; s->t = lv_be64(p + 8 * i); s->c = c; u32 h = lv_hash(s->t); s->bn = lv_b[h]; if (s->bn) s->bn->bp = s; lv_b[h] = s; }
}
static void lv_wake(Conn *c, u64 t, int all) {
    if (!c->woken) { c->woken = 1; c->nfired = 0; c->fall = 0; if (lv_nq == lv_cq) { lv_cq = lv_cq ? lv_cq * 2 : 1024; lv_wq = realloc(lv_wq, lv_cq * sizeof *lv_wq); if (!lv_wq) die("oom"); } lv_wq[lv_nq++] = c; }
    if (all || c->fall) { c->fall = 1; return; }
    for (int i = 0; i < c->nfired; i++) if (c->fired[i] == t) return;
    if (c->nfired == 64) c->fall = 1; else c->fired[c->nfired++] = t;
}
static void lv_fire(u64 t) { for (Sub *s = lv_b[lv_hash(t)]; s; s = s->bn) if (s->t == t) lv_wake(s->c, t, 0); }
static void lv_all(void) { lv_overruns++; for (u32 h = 0; h < LV_NB; h++) for (Sub *s = lv_b[h]; s; s = s->bn) lv_wake(s->c, 0, 1); }
static void lv_publish(i64 v) { /* v: a bytes value of 8-byte topics */
    if (!lv_r) return; i64 n = *(i64 *)v / 8; const u8 *p = (const u8 *)v + 8; if (n <= 0) return;
    for (i64 i = 0; i < n; i++) { u64 at = __atomic_fetch_add(&lv_r->head, 1, __ATOMIC_ACQ_REL); u64 j = at % LV_RING;
        __atomic_store_n(&lv_r->s[j], 0, __ATOMIC_RELEASE); __atomic_store_n(&lv_r->t[j], lv_be64(p + 8 * i), __ATOMIC_RELAXED); __atomic_store_n(&lv_r->s[j], at + 1, __ATOMIC_RELEASE); }
    lv_pubs += n; char one = 1; for (int w = 0; w < lv_nw; w++) if (w != dbs_w && write(lv_pipe[w][1], &one, 1)) {} /* a full pipe already holds a wake */
}
static void lv_drain(void) { /* topics published since this worker last looked, its own included */
    if (!lv_r) return; u64 h = __atomic_load_n(&lv_r->head, __ATOMIC_ACQUIRE);
    if (h - lv_pos > LV_RING) { lv_all(); lv_pos = h; return; }
    while (lv_pos < h) { u64 j = lv_pos % LV_RING, s = __atomic_load_n(&lv_r->s[j], __ATOMIC_ACQUIRE);
        if (s != lv_pos + 1) { if (s > lv_pos + 1) { lv_all(); lv_pos = h; } return; } /* 0 or older: its writer is between fetch-add and stamp; the wake comes */
        u64 t = __atomic_load_n(&lv_r->t[j], __ATOMIC_RELAXED);
        if (__atomic_load_n(&lv_r->s[j], __ATOMIC_ACQUIRE) != lv_pos + 1) { lv_all(); lv_pos = h; return; } /* overwritten while read */
        lv_fire(t); lv_pos++; }
}
static int lv_pending(void) { return lv_nq || (lv_r && __atomic_load_n(&lv_r->head, __ATOMIC_ACQUIRE) != lv_pos); }
/* the fields a call returned for its connection: state, topics, and topics to publish (after its commit) */
static void lv_apply(Conn *c, i64 rs, OutK *o) {
    if (o->state >= 0) { i64 v = FLD(rs, o->state), n = *(i64 *)v;
        if ((size_t)n > LV_MAXSTATE) c->close = 1;
        else { if ((size_t)n > c->nst || !c->st) { free(c->st); c->st = xmalloc(n ? n : 1); } memcpy(c->st, (u8 *)v + 8, n); c->nst = n; if (!n) { free(c->st); c->st = 0; } } }
    if (o->topics >= 0 && c->fd >= 0) { i64 v = FLD(rs, o->topics); lv_subscribe(c, (u8 *)v + 8, *(i64 *)v); }
    if (o->notify >= 0) lv_publish(FLD(rs, o->notify));
}
static int lv_cmp(const void *a, const void *b) { u64 x = *(const u64 *)a, y = *(const u64 *)b; return x < y ? -1 : x > y; }
static void lv_push_one(Conn *c) {
    u64 tb[LV_MAXTOPICS]; int n = 0; u8 buf[8 * LV_MAXTOPICS];
    if (c->fall) for (int i = 0; i < c->nsub; i++) tb[n++] = c->subs[i].t; else for (int i = 0; i < c->nfired; i++) tb[n++] = c->fired[i];
    qsort(tb, n, 8, lv_cmp); int m = 0; for (int i = 0; i < n; i++) if (!m || tb[m - 1] != tb[i]) tb[m++] = tb[i];
    for (int i = 0; i < m; i++) for (int b = 0; b < 8; b++) buf[8 * i + b] = (u8)(tb[i] >> (56 - 8 * b));
    hst_plain(); hst_cur = c; hst_sync = 0; lv_pushes++;
    i64 rs = txn(hst_p->code[0], hst_po.db, mk_input((const char *)buf, 8 * (size_t)m)); hst_cur = 0;
    if (hst_sync > c->dneed) c->dneed = hst_sync; hst_sync = 0;
    if (!rs) { c->close = 1; return; } /* a trap: the client reconnects and resumes from its own cursor */
    i64 w = FLD(rs, hst_po.out); cbuf(&c->out, &c->nout, &c->capout, (u8 *)w + 8, *(i64 *)w); if (hst_po.oblob >= 0) out_blob(c, FLD(rs, hst_po.oblob));
    if (hst_po.close >= 0 && FLD(rs, hst_po.close)) c->close = 1;
    if (hst_po.log >= 0) lg_take(&c->lq, FLD(rs, hst_po.log), c->peer, 0, *(i64 *)w);
    lv_apply(c, rs, &hst_po);
}
static void ready_add(Conn *c, int dead);
static void lv_run(void) { /* one push per woken connection; pushes that wake others run on the next loop turn */
    lv_drain(); int n = lv_nq; if (!n) return; Conn **q = lv_wq; lv_wq = 0; lv_nq = lv_cq = 0;
    for (int i = 0; i < n; i++) { Conn *c = q[i]; if (!c) continue; c->woken = 0; if (c->close || c->flow || c->sp) continue; lv_push_one(c); ready_add(c, 0); }
    free(q);
}
static void lv_forget(Conn *c) { if (c->woken) for (int i = 0; i < lv_nq; i++) if (lv_wq[i] == c) lv_wq[i] = 0; lv_unsub(c); free(c->st); }
static void lv_setup(const char *pname, int workers) { /* before the workers fork: the ring and every worker's wake pipe are shared */
    if (pname) { hst_p = defs[intern(pname, strlen(pname))]; if (fl_on) die("serve: --push does not combine with a flow entry");
        int dbp = hst_p && hst_p->np >= 2 && hst_p->pty[0] == T_DB, np = hst_p ? hst_p->np : 0; if (np == 2 + dbp && is_cfg(hst_p->pty[np - 1])) { cf_bind(hst_p->pty[np - 1], pname); np--; }
        if (!hst_p || hst_p->kind != D_FN || np != 1 + dbp || telem[hst_p->pty[dbp]] != hst_in.r->sym || tkind[hst_p->rty] != 3 || (dbp && hst_o.db < 0))
            die("serve: --push %s must be (def %s ((x %s)) P ...)%s over the entry's input record, with P a record (docs/live.md)", pname, pname, sym_name[hst_in.r->sym], hst_o.db >= 0 ? " or (def FN ((d db) (x I)) P ...)" : "");
        out_bind(&hst_po, defs[telem[hst_p->rty]], dbp, 1); }
    if (!hst_p) return;
    lv_r = mmap(0, sizeof(LvRing), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0); if (lv_r == MAP_FAILED) die("serve: cannot map the topic ring");
    lv_nw = workers; for (int w = 0; w < workers; w++) { if (pipe(lv_pipe[w])) die("serve: pipe"); fcntl(lv_pipe[w][0], F_SETFL, O_NONBLOCK); fcntl(lv_pipe[w][1], F_SETFL, O_NONBLOCK); }
}
