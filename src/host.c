/* ------------------------------------------------------------ pure serve: the host, a pure program over byte streams
 * The host is the language's whole contact with clients, and it knows no protocol (docs/architecture.md).
 * The entry is an ordinary definition (def main ((x I)) O ...) or, with the database, (def main ((d db) (x I)) O ...),
 * over records the program declares and the host binds by field name:
 *   I: (in bytes) every byte buffered on the connection and not yet consumed, (now int) wall-clock ms since the
 *      epoch, (entropy bytes) 32 bytes from getentropy.  Clock and entropy are inputs, so the entry stays a pure
 *      function of its argument and a transaction that reruns after a race sees the same values.
 *   O: (used int) bytes of `in` consumed, (out bytes) bytes to send, (close int) close once `out` is sent,
 *      (need int) when nothing was consumed, how many bytes `in` must hold before the next call, and (db db)
 *      the database to commit, exactly when the entry takes one.
 * The host calls the entry while bytes are buffered and it consumes some, so pipelining, framing, error replies
 * and keep-alive are the program's (framework/http.pure does HTTP/1.1).  Each call runs in a fresh arena, and
 * nothing outlives a call but the bytes written back and a committed database, so a test of the entry on a
 * constructed buffer runs exactly the code a live connection does.  A trap answers with --trap FN, a function of
 * the same input that the host calls in a fresh arena (its db is never committed), or else closes the connection. */
#include <sys/socket.h>
#include <sys/random.h> /* getentropy, on Linux and macOS */
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <fcntl.h>
#include <errno.h>
#include <setjmp.h>
#include <arpa/inet.h>
#include <netdb.h>
typedef struct Conn { int kind, fd; char *in; size_t nin, capin; char *out; size_t nout, capout, sent; int close, mclose; size_t need, mlen; struct Flow *flow; u64 dneed; } Conn; /* kind 0; an outgoing connection (src/client.c) is kind 1, a health-port connection kind 2 */
typedef struct { Def *r; int in, now, entropy; } InK;           /* field indices, -1 when the record lacks one */
typedef struct { Def *r; int used, out, close, need, db; } OutK;
static Def *hst_h, *hst_t, *hst_f; static InK hst_in; static OutK hst_o, hst_to, hst_fo;
static size_t hst_max_in = (size_t)64 << 20; /* a connection that buffers more unconsumed bytes is closed */
static u64 hst_calls, hst_sync; static int hst_locked; /* hst_sync: the commit a response waits for (group commit) */
static sigjmp_buf hst_jmp; static volatile sig_atomic_t hst_in_handler;
static void hst_trap_sig(int sig) { if (hst_in_handler) siglongjmp(hst_jmp, sig); _exit(3); }
static void cbuf(char **p, size_t *n, size_t *cap, const void *s, size_t k) { if (!k) return;
    if (*n + k > *cap) { while (*n + k > *cap) *cap = *cap ? *cap * 2 : 4096; *p = realloc(*p, *cap); if (!*p) die("oom"); }
    memcpy(*p + *n, s, k); *n += k;
}
static int hname_eq(const char *h, size_t hn, const char *f) { size_t fn = strlen(f); if (hn != fn) return 0; for (size_t i = 0; i < hn; i++) if (tolower((u8)h[i]) != f[i]) return 0; return 1; }
static i64 mkbytes(const char *s, size_t n) { i64 p = arena_block(n, 1); memcpy((u8 *)p + 8, s, n); return p; }
#define FLD(v, i) (((i64 *)(v))[1 + (i)])
/* binding by name: every field of the record must be one the host fills (or reads), with the right type */
static int bind_field(Def *r, int i, const char *n, int ty, const char *f) { if (strcmp(sym_name[r->fname[i]], n)) return 0; if (r->fty[i] != ty) die("serve: field %s of %s must be %s", n, sym_name[r->sym], f); return 1; }
static void in_bind(InK *k, Def *r) {
    k->r = r; k->in = k->now = k->entropy = -1;
    for (int i = 0; i < r->nf; i++) { if (bind_field(r, i, "in", T_BYTES, "bytes")) k->in = i; else if (bind_field(r, i, "now", T_INT, "int")) k->now = i;
        else if (bind_field(r, i, "entropy", T_BYTES, "bytes")) k->entropy = i; else die("serve: input record %s has field %s; the host fills only in, now and entropy", sym_name[r->sym], sym_name[r->fname[i]]); }
    if (k->in < 0) die("serve: input record %s needs (in bytes)", sym_name[r->sym]);
}
/* mode 0: a stream entry's output (used, out, close, need); 1: a framed entry's (out, close); 2: the framer's
 * (len, out, close, need), with len kept in k->used */
static void out_bind(OutK *k, Def *r, int db, int mode) {
    k->r = r; k->used = k->out = k->close = k->need = k->db = -1; const char *un = mode == 2 ? "len" : "used";
    for (int i = 0; i < r->nf; i++) { if (mode != 1 && bind_field(r, i, un, T_INT, "int")) k->used = i; else if (bind_field(r, i, "out", T_BYTES, "bytes")) k->out = i;
        else if (bind_field(r, i, "close", T_INT, "int")) k->close = i; else if (mode != 1 && bind_field(r, i, "need", T_INT, "int")) k->need = i;
        else if (r->fty[i] == T_DB && mode != 2) k->db = i;
        else die("serve: output record %s has field %s; the host reads only %s", sym_name[r->sym], sym_name[r->fname[i]], mode == 0 ? "used, out, close, need and a db" : mode == 1 ? "out, close and a db (with --frame)" : "len, out, close and need (a --frame result)"); }
    if (k->out < 0 || (mode != 1 && k->used < 0)) die("serve: output record %s needs %s", sym_name[r->sym], mode == 0 ? "(used int) and (out bytes)" : mode == 1 ? "(out bytes)" : "(len int) and (out bytes)");
    if ((k->db >= 0) != db) die(db ? "serve: the entry takes a db, so %s needs a db field" : "serve: %s has a db field but the entry takes no db", sym_name[r->sym]);
}
static i64 mk_input(const char *b, size_t n) {
    i64 x = arena_block(hst_in.r->nf, 0); FLD(x, hst_in.in) = mkbytes(b, n);
    if (hst_in.now >= 0) { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); FLD(x, hst_in.now) = (i64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000; }
    if (hst_in.entropy >= 0) { u8 r[32]; if (getentropy(r, 32)) die("serve: getentropy"); FLD(x, hst_in.entropy) = mkbytes((const char *)r, 32); }
    return x;
}

/* ---- flows: entries that reach other services only through contracts (docs/effects.md)
 * A flow entry is (def step ((ev E)) N ...) over two sums the program declares. E has a variant (start (x I));
 * N has (reply (o O)), with I and O the input and output records above (no db). Every other variant of N is
 * named after a contract C and holds (st T) (call Q), where Q is C's request record; E then has a variant C
 * holding (st T) (o OUT), where OUT is C's outcome sum. The host calls step on (start x); on a reply it
 * applies O to the connection; on C it makes the call through the outgoing transport (src/client.c: HTTP/1.1
 * and HTTPS, with the endpoint's signing), fills C's raw record by field name, runs C's mold on it and calls
 * step again with (C st outcome). Code only ever sees outcomes, so tests pass outcomes as values and proofs
 * quantify over every variant. A mold that answers `nonconforming` is logged as a ready-made Pure fixture.
 * The outgoing transport is the one place the core speaks a protocol, because it holds what programs must
 * not see as values: TLS sessions, signing keys, OAuth tokens (docs/architecture.md). */
static i64 sum_block(int tag, int nf) { i64 p = arena_block(1 + nf, 0); ((i64 *)p)[1] = tag; return p; }
static int variant_named(Def *s, const char *n) { for (int v = 0; v < s->nv; v++) if (!strcmp(sym_name[s->vname[v]], n)) return v; return -1; }
static int hdr_get(const char *hdr, size_t hl, const char *f, const char **vs, size_t *vn) {
    for (const char *l = hdr, *e = hdr + hl; l < e;) {
        const char *nl = memchr(l, '\n', e - l); if (!nl) nl = e; const char *co = memchr(l, ':', nl - l);
        if (co && hname_eq(l, co - l, f)) { const char *s = co + 1, *t = nl; while (s < t && (*s == ' ' || *s == '\t')) s++; while (t > s && (t[-1] == '\r' || t[-1] == ' ')) t--; *vs = s; *vn = t - s; return 1; }
        l = nl + 1; }
    return 0;
}
#include "client.c"
typedef struct { int nxv, evv, ncv; Def *c, *req, *raw, *out; Endp *e; } FlowK;
static FlowK fl_k[64]; static int fl_nk, fl_on, fl_start_v, fl_reply_v, fl_max = 16; static Def *fl_ev, *fl_nx;
static char *fl_end[64], *fl_sign[64]; static int fl_nend, fl_nsign; static FILE *fl_vlog; static u64 fl_calls, fl_viol, fl_busy;
static Endp fl_eps[64]; static int fl_neps;
/* A flow in flight owns one slice of the arena (FL_SLOTS slices), so a flow parked on a call keeps its state,
 * request and outcome values in place while other requests run in other slices: parking costs nothing and
 * nothing is copied.  A finished flow's slice is reused whole, as the arena is reset between requests. */
#define FL_SLOTS 256
typedef struct Flow { Conn *c; int slot, steps, insync; u64 bump; i64 ev, nx; FlowK *k; Out *o; } Flow;
static Flow *fl_live[FL_SLOTS]; static int fl_free[FL_SLOTS], fl_nfree; static size_t fl_slice;
static void fl_enter(Flow *f) { arena_ctl[0] = f->bump; arena_ctl[1] = (u64)arena_base + (u64)(f->slot + 1) * fl_slice; }
static void fl_leave(Flow *f) { f->bump = arena_ctl[0]; }
static int fl_call(void *code, i64 a, i64 *r) { /* a trap anywhere in Pure code ends the flow with a 500 */
    if (sigsetjmp(hst_jmp, 1)) { hst_in_handler = 0; return 0; }
    hst_in_handler = 1; *r = ((i64(*)(i64))code)(a); hst_in_handler = 0; return 1;
}
static void put_clean_buf(Buf *b, const u8 *s, i64 k) { for (i64 i = 0; i < k; i++) { char ch = s[i] == '\r' || s[i] == '\n' ? ' ' : s[i]; bput(b, &ch, 1); } }
/* the request record as an HTTP request: method, path, query and body by name, timeout-ms, every other non-empty bytes
 * field a header (CR and LF replaced, so no field can inject a header); signed as the endpoint's --sign says */
static void fl_request(FlowK *k, i64 call, char *method, int *tmo, Buf *o) {
    Def *Q = k->req; Buf cl = { 0 }; size_t off[64][2]; int nh = 0; const char *hn[64]; size_t mo = 0, mn = 0, po = 0, pn = 0, qo = 0, qn = 0; const u8 *bdy = (const u8 *)""; i64 nb = 0; *tmo = 5000;
    for (int i = 0; i < Q->nf; i++) { const char *f = sym_name[Q->fname[i]]; i64 v = ((i64 *)call)[1 + i];
        if (Q->fty[i] == T_INT) { if (!strcmp(f, "timeout-ms") && v > 0) *tmo = v > 600000 ? 600000 : v; continue; }
        if (Q->fty[i] != T_BYTES) continue; const u8 *s = (const u8 *)v + 8; i64 n = *(i64 *)v;
        if (!strcmp(f, "body")) { bdy = s; nb = n; continue; }
        size_t at = cl.n; put_clean_buf(&cl, s, n);
        if (!strcmp(f, "method")) { mo = at; mn = n; } else if (!strcmp(f, "path")) { po = at; pn = n; } else if (!strcmp(f, "query")) { qo = at; qn = n; }
        else if (n && nh < 64 && strcmp(f, "host") && strcmp(f, "content-length") && strcmp(f, "authorization")) { hn[nh] = f; off[nh][0] = at; off[nh][1] = n; nh++; } }
    if (!mn || mn > 15) { strcpy(method, "GET"); } else { memcpy(method, cl.p + mo, mn); method[mn] = 0; }
    Hdr h[64]; for (int i = 0; i < nh; i++) h[i] = (Hdr){ hn[i], strlen(hn[i]), (u8 *)cl.p + off[i][0], off[i][1] };
    build_req(k->e, method, (u8 *)cl.p + po, pn, (u8 *)cl.p + qo, qn, h, nh, bdy, nb, o); free(cl.p);
}
/* transport: 0 a response arrived, 1 could not connect or no request byte was sent (safe to retry), 2 timed out after
 * sending (the call may have taken effect), 3 broken (reset, truncated or not HTTP; may also have taken effect) */
static i64 fl_raw(FlowK *k, int tr, Resp *r) {
    Def *W = k->raw; i64 raw = arena_block(W->nf, 0);
    for (int i = 0; i < W->nf; i++) { const char *f = sym_name[W->fname[i]]; i64 v = 0;
        if (W->fty[i] == T_INT) v = !strcmp(f, "transport") ? tr : !strcmp(f, "status") && !tr ? r->status : 0;
        else if (W->fty[i] == T_BYTES) { const char *s = ""; size_t n = 0; if (!tr) { if (!strcmp(f, "body")) { s = r->body.p ? r->body.p : ""; n = r->body.n; } else hdr_get(r->hdr, r->hl, f, &s, &n); } v = mkbytes(s, n); }
        ((i64 *)raw)[1 + i] = v; }
    return raw;
}
static void src_val(FILE *f, i64 v, int ty) { /* a value as Pure source, so a logged response is a fixture an agent can paste into a test */
    if (ty != T_BYTES) { fprintf(f, "%lld", (long long)v); return; }
    fputc('"', f); for (i64 i = 0, n = *(i64 *)v; i < n; i++) { u8 c = ((u8 *)v)[8 + i]; if (c == '"' || c == '\\') fprintf(f, "\\%c", c); else if (c >= 32 && c < 127) fputc(c, f); else fprintf(f, "\\x%02x", c); } fputc('"', f);
}
static int apply_out(Conn *c, i64 rs, OutK *o, size_t rem);
static void trapped(Conn *c, Flow *f);
static void conn_resume(Conn *c);
static void fl_finish(Flow *f, i64 rs, int code, const char *msg) {
    Conn *c = f->c; if (c) { c->flow = 0; if (rs) apply_out(c, rs, &hst_o, c->mlen); else trapped(c, f); } /* code, msg: the reason, for a future log */
    u64 used = f->bump - ((u64)arena_base + (u64)f->slot * fl_slice); if (used > (8u << 20)) madvise(arena_base + (u64)f->slot * fl_slice, used, MADV_DONTNEED); /* give a big flow's pages back */
    fl_live[f->slot] = 0; fl_free[fl_nfree++] = f->slot; int sync = f->insync; free(f);
    if (c && !sync) conn_resume(c);
}
/* the mold's outcome for a finished call becomes the next event; 0 if the flow ended (a trap) */
static int fl_outcome(Flow *f, int tr, Resp *r) {
    FlowK *k = f->k; i64 raw = fl_raw(k, tr, r), out;
    if (!fl_call(defs[k->c->callees[2]]->code[0], raw, &out)) { fl_finish(f, 0, 500, "resource trap\n"); return 0; }
    if (((i64 *)out)[1] == k->ncv) { Def *W = k->raw; fl_viol++;
        fprintf(fl_vlog, "; contract %s: the mold answered nonconforming (pure serve, unix time %lld)\n(new %s", sym_name[k->c->sym], (long long)time(0), sym_name[W->sym]);
        for (int i = 0; i < W->nf; i++) { fputc(' ', fl_vlog); src_val(fl_vlog, ((i64 *)raw)[1 + i], W->fty[i]); } fputs(")\n", fl_vlog); fflush(fl_vlog); }
    i64 ev = sum_block(k->evv, 2); ((i64 *)ev)[2] = ((i64 *)f->nx)[2]; ((i64 *)ev)[3] = out; f->ev = ev; return 1;
}
/* run steps until the flow replies or parks on a call */
static void fl_advance(Flow *f) {
    fl_enter(f);
    for (;;) {
        if (f->steps++ >= fl_max) { fl_finish(f, 0, 500, "flow exceeded its step limit\n"); return; }
        i64 nx; if (!fl_call(hst_h->code[0], f->ev, &nx)) { fl_finish(f, 0, 500, "resource trap\n"); return; }
        i64 tag = ((i64 *)nx)[1]; if (tag == fl_reply_v) { fl_leave(f); fl_finish(f, ((i64 *)nx)[2], 0, 0); return; }
        FlowK *k = 0; for (int j = 0; j < fl_nk; j++) if (fl_k[j].nxv == tag) k = &fl_k[j];
        f->k = k; f->nx = nx; char m[16]; int tmo; Buf rq = { 0 }; fl_request(k, ((i64 *)nx)[3], m, &tmo, &rq); fl_calls++;
        Out *o = out_get(k->e);
        if (!o) { free(rq.p); if (!fl_outcome(f, 1, 0)) return; continue; } /* no socket or no route: nothing was sent */
        f->o = o; fl_leave(f); out_start(o, f, &rq, m, tmo); return;
    }
}
static void flow_call_done(void *fv, Out *moved, int tr, Resp *r) {
    Flow *f = fv; if (tr == -1) { f->o = moved; return; } f->o = 0;
    fl_enter(f); int go = fl_outcome(f, tr, r); if (!go) return; fl_leave(f); fl_advance(f);
}
static void fl_timeouts(void) {
    double t = now(); for (int i = 0; i < FL_SLOTS; i++) { Flow *f = fl_live[i]; if (f && f->o && t > f->o->deadline) out_finish(f->o, f->o->sent ? 2 : 1, 0); }
}
static int fl_wait_ms(void) {
    double t = now(), m = -1; for (int i = 0; i < FL_SLOTS; i++) { Flow *f = fl_live[i]; if (f && f->o && (m < 0 || f->o->deadline < m)) m = f->o->deadline; }
    return m < 0 ? -1 : m <= t ? 0 : (int)((m - t) * 1000) + 1;
}
static Endp *fl_endpoint(const char *cn) { /* --endpoint NAME=ADDR binds contract NAME, or every contract named NAME.something; the last match wins */
    size_t cl = strlen(cn); const char *dot = strchr(cn, '.'); size_t pl = dot ? (size_t)(dot - cn) : cl;
    for (int j = fl_neps - 1; j >= 0; j--) { size_t n = strlen(fl_eps[j].name); if ((n == cl && !memcmp(fl_eps[j].name, cn, n)) || (n == pl && !memcmp(fl_eps[j].name, cn, n))) return &fl_eps[j]; }
    return 0;
}
static void fl_setup(const char *hname) {
    Def *E = defs[telem[hst_h->pty[0]]], *N = defs[telem[hst_h->rty]]; fl_ev = E; fl_nx = N; fl_on = 1;
    fl_start_v = variant_named(E, "start"); fl_reply_v = variant_named(N, "reply");
    if (fl_start_v < 0 || E->vnf[fl_start_v] != 1 || tkind[E->vfty[fl_start_v][0]] != 3) die("serve: flow %s: its event sum needs (start (x I)) with an input record I", hname);
    if (fl_reply_v < 0 || N->vnf[fl_reply_v] != 1 || tkind[N->vfty[fl_reply_v][0]] != 3) die("serve: flow %s: its result sum needs (reply (o O)) with an output record O", hname);
    in_bind(&hst_in, defs[telem[E->vfty[fl_start_v][0]]]); out_bind(&hst_o, defs[telem[N->vfty[fl_reply_v][0]]], 0, hst_f != 0);
    for (int j = 0; j < fl_nend; j++) { char *eq = strchr(fl_end[j], '='); if (!eq || eq - fl_end[j] >= 64) die("--endpoint NAME=https://HOST[:PORT] | NAME=HOST:PORT");
        Endp *e = &fl_eps[fl_neps++]; memcpy(e->name, fl_end[j], eq - fl_end[j]); parse_url(eq + 1, e, 0, 0);
        if (!ep_resolve(e)) die("serve: cannot resolve %s", e->host); if (e->tls) cl_ca_load(); }
    for (int j = 0; j < fl_nsign; j++) { char *eq = strchr(fl_sign[j], '='); int hit = 0; if (!eq) die("--sign NAME=SPEC");
        for (int i = 0; i < fl_neps; i++) if (strlen(fl_eps[i].name) == (size_t)(eq - fl_sign[j]) && !memcmp(fl_eps[i].name, fl_sign[j], eq - fl_sign[j])) { endpoint_sign(&fl_eps[i], eq + 1); hit = 1; }
        if (!hit) die("--sign %.*s: no --endpoint of that name", (int)(eq - fl_sign[j]), fl_sign[j]); }
    for (int v = 0; v < N->nv; v++) { if (v == fl_reply_v) continue; const char *cn = sym_name[N->vname[v]]; Def *c = defs[N->vname[v]];
        if (!c || c->kind != D_CONTRACT) die("serve: flow %s: result variant %s names no contract", hname, cn);
        FlowK *k = &fl_k[fl_nk++]; k->c = c; k->nxv = v; k->req = defs[c->callees[0]]; k->out = defs[c->callees[1]]; k->raw = defs[telem[defs[c->callees[2]]->pty[0]]];
        k->ncv = variant_named(k->out, "nonconforming"); k->evv = variant_named(E, cn);
        if (N->vnf[v] != 2 || N->vfty[v][1] != rec_of(k->req->sym)) die("serve: flow %s: result variant %s must be (%s (st T) (call %s))", hname, cn, cn, sym_name[k->req->sym]);
        if (k->evv < 0 || E->vnf[k->evv] != 2 || E->vfty[k->evv][0] != N->vfty[v][0] || E->vfty[k->evv][1] != rec_of(k->out->sym))
            die("serve: flow %s: the event sum needs (%s (st T) (o %s)) with the same T as the result variant", hname, cn, sym_name[k->out->sym]);
        const char *dot = strchr(cn, '.'); int pl = dot ? (int)(dot - cn) : (int)strlen(cn);
        if (!(k->e = fl_endpoint(cn))) die("serve: contract %s has no endpoint: pass --endpoint %.*s=https://HOST or %.*s=HOST:PORT", cn, pl, cn, pl, cn); }
    if (!fl_vlog) fl_vlog = stderr;
    fl_slice = (arena_size / FL_SLOTS) & ~(size_t)4095; for (int i = FL_SLOTS - 1; i >= 0; i--) fl_free[fl_nfree++] = i;
}
/* ---- calling the entry on a connection's buffered bytes */
static i64 guarded(i64 x) { /* 0 after a trap */
    i64 rs; if (sigsetjmp(hst_jmp, 1)) { hst_in_handler = 0; if (hst_o.db >= 0) { if (hst_locked) dbs_unlock(); hst_locked = 0; dbs_unpin(); } return 0; }
    if (hst_o.db < 0) { hst_in_handler = 1; rs = ((i64(*)(i64))hst_h->code[0])(x); hst_in_handler = 0; return rs; }
    /* run on a pinned snapshot with no lock; a write commits if nothing committed since, else reruns serially */
    typedef i64 (*hfn)(i64, i64); DbSnap v = dbs_snap(); db_wlog_n = 0; db_wlog_full = 0; db_wkn = 0; db_wk_full = 0;
    hst_in_handler = 1; rs = ((hfn)hst_h->code[0])(v.root, x); hst_in_handler = 0; i64 nd = FLD(rs, hst_o.db);
    if (nd != v.root) { static DbWs ws; dbs_ws_keys(&ws, v.root, nd); /* outside the lock: the lock covers only checking, appending and publishing */
        dbs_lock(); hst_locked = 1;
        DbSnap cur = dbs_cur(); i64 rb;
        /* raced: keep the result if the commits since did not touch what it read or wrote (same file generation, so
         * the diff skips shared subtrees), else rerun it serially on the current version */
        if (cur.tok != v.tok && cur.tok >> 48 == v.tok >> 48 && (rb = dbs_rebase(&ws, v.seq, cur.root, cur.seq)) >= 0) { dbs->rebases++; v = cur; nd = rb; }
        else if (cur.tok != v.tok) { dbs->reruns++; v = cur; hst_in_handler = 1; rs = ((hfn)hst_h->code[0])(v.root, x); hst_in_handler = 0; nd = FLD(rs, hst_o.db); dbs_ws(&ws, v.root, nd); }
        u64 c = dbs_commit_ws(v.root, nd, &ws); if (c) v.seq = c; hst_locked = 0; dbs_unlock(); }
    dbs_unpin(); if (v.seq > hst_sync) hst_sync = v.seq;
    return rs;
}
/* send `out`, consume `used`; 1 if the host should call again on what is left */
static int apply_out(Conn *c, i64 rs, OutK *o, size_t rem) {
    i64 used = o->used >= 0 ? FLD(rs, o->used) : (i64)rem, w = FLD(rs, o->out), need = o->need >= 0 ? FLD(rs, o->need) : 0; /* framed: the message */
    cbuf(&c->out, &c->nout, &c->capout, (u8 *)w + 8, *(i64 *)w);
    if (hst_f && c->mclose) { c->close = 1; c->mclose = 0; } /* the framer said this message ends the connection */
    if (used < 0) used = 0; if ((size_t)used > rem) used = rem;
    memmove(c->in, c->in + used, c->nin - used); c->nin -= used;
    if (o->close >= 0 && FLD(rs, o->close)) { c->close = 1; return 0; }
    if (!used) { c->need = need > 0 && (size_t)need > rem ? (size_t)need : rem + 1; return 0; }
    c->need = 0; return 1;
}
/* after a trap (or a flow over its step limit): --trap FN answers in a fresh arena, else the connection closes */
static void trapped(Conn *c, Flow *f) {
    if (!hst_t) { c->close = 1; return; }
    if (f) { arena_ctl[0] = (u64)arena_base + (u64)f->slot * fl_slice; arena_ctl[1] = arena_ctl[0] + fl_slice; } else arena_reset(); /* a flow's own slice: others are live */
    i64 x = mk_input(c->in, c->mlen), rs;
    if (!fl_call(hst_t->code[0], x, &rs)) { c->close = 1; return; }
    if (apply_out(c, rs, &hst_to, c->mlen)) c->need = 0;
}
/* call the entry while bytes are buffered and it consumes some; a call that consumes nothing waits for `need` */
/* --frame FN: the framer sees every buffered byte and says how long the first message is; the entry then sees
 * exactly that message (and is not told about later ones), and the host consumes it.  0 if nothing to run yet */
static int frame(Conn *c) {
    c->mlen = c->nin; if (!hst_f) return 1;
    if (fl_on) { if (!fl_nfree) { fl_busy++; c->close = 1; return 0; } /* scratch in the slice the flow will take */
        arena_ctl[0] = (u64)arena_base + (u64)fl_free[fl_nfree - 1] * fl_slice; arena_ctl[1] = arena_ctl[0] + fl_slice; } else arena_reset();
    i64 rs; if (!fl_call(hst_f->code[0], mk_input(c->in, c->nin), &rs)) { c->close = 1; return 0; }
    i64 n = FLD(rs, hst_fo.used);
    if (n <= 0) { apply_out(c, rs, &hst_fo, c->nin); return 0; } /* consumes nothing: an error reply and close, or wait for `need` */
    c->mlen = (size_t)n > c->nin ? c->nin : (size_t)n; c->mclose = hst_fo.close >= 0 && FLD(rs, hst_fo.close); return 1;
}
/* call the entry while bytes are buffered and it consumes some; a call that consumes nothing waits for `need` */
static void process(Conn *c) {
    while (!c->close && !c->flow && c->nin && c->nin >= c->need) { /* a parked flow holds the connection's later bytes until it answers, keeping replies in order */
        if (!frame(c)) return;
        hst_calls++;
        if (fl_on) { if (!fl_nfree) { fl_busy++; c->close = 1; return; } /* every slice holds a parked flow */
            Flow *fl = xcalloc(1, sizeof *fl); fl->slot = fl_free[--fl_nfree]; fl_live[fl->slot] = fl; fl->c = c; fl->bump = (u64)arena_base + (u64)fl->slot * fl_slice; fl_enter(fl);
            i64 ev = sum_block(fl_start_v, 1); ((i64 *)ev)[2] = mk_input(c->in, c->mlen); fl->ev = ev; fl_leave(fl); c->flow = fl; fl->insync = 1;
            fl_advance(fl); /* runs until it replies or parks on a call; a parked flow answers later, through conn_resume */
            if (c->flow) { c->flow->insync = 0; return; } continue; }
        arena_reset(); i64 rs = guarded(mk_input(c->in, c->mlen));
        if (!rs) { trapped(c, 0); continue; }
        if (!apply_out(c, rs, &hst_o, c->mlen)) return;
    }
}
/* --health-port N: every connection to N gets one line, "ok pid P calls N" and, with a database, "commit C durable D
 * keys K", and is closed.  It is the host's operations port, separate from the program's, so the program's
 * protocol stays the program's: `curl --http0.9 -s localhost:N` reads it.  200-equivalent: this worker's event
 * loop runs and, with a database, it can pin the current version. */
static int hst_health = -1;
static void health(Conn *c) { /* kind 2: a connection to the health port; answered once its request (any bytes, or EOF) arrives */
    char b[4096]; while (recv(c->fd, b, sizeof b, 0) > 0) {}
    int n = snprintf(b, 256, "ok pid %d calls %llu", getpid(), (unsigned long long)hst_calls);
    if (hst_o.db >= 0) { DbSnap v = dbs_snap(); i64 r = v.root; n += snprintf(b + n, 256, " commit %llu durable %llu keys %lld reruns %llu rebases %llu", (unsigned long long)v.seq, (unsigned long long)__atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE), (long long)db_count(r), (unsigned long long)dbs->reruns, (unsigned long long)dbs->rebases); dbs_unpin(); }
    n += snprintf(b + n, 16, "\n"); if (send(c->fd, b, n, MSG_NOSIGNAL) < 0) {}
}
static int flush_out(Conn *c) {
    while (c->sent < c->nout) { ssize_t w = send(c->fd, c->out + c->sent, c->nout - c->sent, MSG_NOSIGNAL);
        if (w < 0) { if (errno == EAGAIN) return 1; return -1; } c->sent += w; }
    c->nout = c->sent = 0; return 0;
}
static void conn_free(int ep, Conn *c) { if (c->flow) c->flow->c = 0; /* the flow finishes its calls; its answer is dropped */ ev_del(ep, c->fd); close(c->fd); free(c->in); free(c->out); free(c); }
/* connections to flush at the end of this loop turn: each at most once, so none is freed while still listed */
static Conn hst_hc; /* the health socket's marker */
static Conn *ready[1024]; static int rdead[1024], nready; static int srv_ep;
static void ready_add(Conn *c, int dead) { for (int i = 0; i < nready; i++) if (ready[i] == c) { rdead[i] |= dead; return; } if (nready < 1024) { ready[nready] = c; rdead[nready++] = dead; } }
static void run_conn(Conn *c) { hst_sync = 0; process(c); if (hst_sync > c->dneed) c->dneed = hst_sync; hst_sync = 0; } /* dneed: the commit its answers wait for */
static void conn_resume(Conn *c) { run_conn(c); ready_add(c, 0); } /* a parked flow answered: later pipelined requests run now */
/* group commit off the event loop: each worker's sync thread runs the fdatasync for the highest commit an answer
 * waits for and wakes the loop through a pipe, so the loop keeps serving while the disk works and the requests
 * that arrive meanwhile join the next sync.  Every request is answered with a wake, even when another worker's
 * sync already covered it (that worker wakes only its own loop). */
static Conn hst_sc; static int sy_pipe[2] = { -1, -1 };
static pthread_mutex_t sy_m = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t sy_c = PTHREAD_COND_INITIALIZER; static u64 sy_want, sy_done;
static void *sy_main(void *a) { (void)a;
    for (;;) { pthread_mutex_lock(&sy_m); while (sy_want <= sy_done) pthread_cond_wait(&sy_c, &sy_m); u64 t = sy_want; pthread_mutex_unlock(&sy_m);
        dbs_sync_bg(t); sy_done = t; char one = 1; if (write(sy_pipe[1], &one, 1)) {} }
    return 0;
}
static void serve_loop(int ls) {
    int ep = ev_open(); srv_ep = cl_ep = ep; ev_add(ep, ls, OS_IN, 0); if (hst_health >= 0) ev_add(ep, hst_health, OS_IN, &hst_hc);
    OsEvent evs[256];
    if (hst_o.db >= 0) { if (pipe(sy_pipe)) die("serve: pipe"); fcntl(sy_pipe[0], F_SETFL, O_NONBLOCK); ev_add(ep, sy_pipe[0], OS_IN, &hst_sc);
        sigset_t all, old; sigfillset(&all); pthread_sigmask(SIG_BLOCK, &all, &old); /* faults and signals stay with the event loop */
        pthread_t t; if (pthread_create(&t, 0, sy_main, 0)) die("serve: cannot start the sync thread"); pthread_sigmask(SIG_SETMASK, &old, 0); }
    for (;;) {
        int k = ev_wait_ms(ep, evs, 256, fl_on ? fl_wait_ms() : -1); if (k < 0) { if (errno == EINTR) continue; die("waiting for events"); }
        for (int i = 0; i < k; i++) {
            Conn *c = ev_ptr(&evs[i]);
            if (c == &hst_sc) { char b[256]; while (read(sy_pipe[0], b, sizeof b) > 0) {} continue; } /* a sync finished: the waiting answers are checked below */
            if (c == &hst_hc) { for (;;) { int fd = os_accept(hst_health); if (fd < 0) break; Conn *h = xcalloc(1, sizeof *h); h->kind = 2; h->fd = fd; ev_add(ep, fd, OS_IN, h); } continue; }
            if (!c) { for (;;) { int fd = os_accept(ls); if (fd < 0) break; int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                    c = xcalloc(1, sizeof *c); c->fd = fd; ev_add(ep, fd, OS_IN, c); } continue; }
            if (c->kind == 2) { health(c); ev_del(ep, c->fd); close(c->fd); free(c); continue; }
            if (c->kind == 1) { out_event((Out *)c, ev_bits(&evs[i])); continue; }
            if (ev_out(&evs[i])) { int r = flush_out(c); if (r < 0 || (r == 0 && c->close && !c->flow)) { conn_free(ep, c); continue; }
                if (r == 0) ev_mod(ep, c->fd, OS_IN, c); continue; }
            int dead = 0;
            for (;;) { if (c->capin - c->nin < 4096) { c->capin = c->capin ? c->capin * 2 : 8192; c->in = realloc(c->in, c->capin); }
                ssize_t r = recv(c->fd, c->in + c->nin, c->capin - c->nin, 0);
                if (r > 0) { c->nin += r; if (c->nin > hst_max_in) { dead = 1; break; } continue; } if (r == 0 || errno != EAGAIN) dead = 1; break; }
            if (c->nin > hst_max_in) c->close = 1; else run_conn(c);
            if (dead) ev_del(ep, c->fd); /* no more readiness reports while its answer may wait for a sync */
            ready_add(c, dead);
        }
        if (fl_on) fl_timeouts();
        /* group commit: no response leaves before the commits it reports, or the versions it read, are durable */
        /* group commit: no answer leaves before the commits it reports, or the versions it read, are durable */
        u64 dur = hst_o.db >= 0 ? __atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE) : 0, want = 0; int np = 0;
        /* no sync of ours in flight: sync here, as one loop turn did before (lowest latency for a lone request);
         * one in flight: leave the rest to the thread and go on serving */
        if (hst_o.db >= 0) { u64 mx = 0; for (int i = 0; i < nready; i++) if (ready[i]->dneed > mx) mx = ready[i]->dneed;
            if (mx > dur) { pthread_mutex_lock(&sy_m); int idle = sy_want <= sy_done; pthread_mutex_unlock(&sy_m);
                if (idle) { dbs_sync(mx); dur = __atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE); } } }
        for (int i = 0; i < nready; i++) { Conn *c = ready[i]; int dead = rdead[i];
            if (c->dneed > dur) { ready[np] = c; rdead[np++] = dead; if (c->dneed > want) want = c->dneed; continue; }
            c->dneed = 0; int r = flush_out(c);
            if (r < 0 || (r == 0 && ((c->close && !c->flow) || dead))) { conn_free(ep, c); continue; }
            if (r == 1) ev_mod(ep, c->fd, OS_OUT, c);
        }
        nready = np;
        if (want) { pthread_mutex_lock(&sy_m); if (want > sy_want) { sy_want = want; pthread_cond_signal(&sy_c); } pthread_mutex_unlock(&sy_m); }
    }
}
static int srv_listen(int port) {
    int ls = os_listen_socket(), one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one); setsockopt(ls, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(ls, (struct sockaddr *)&a, sizeof a) || listen(ls, 1024)) die("serve: cannot listen on port %d", port);
    return ls;
}
/* check the entry's shape and bind its records; shared by serve and the fuzzer */
static void host_setup(const char *hname, const char *tname, const char *fname) {
    if (fname) { hst_f = defs[intern(fname, strlen(fname))]; if (!hst_f || hst_f->kind != D_FN || hst_f->np != 1 || tkind[hst_f->pty[0]] != 3 || tkind[hst_f->rty] != 3) die("serve: --frame %s must be (def %s ((x I)) F ...) over records", fname, fname);
        out_bind(&hst_fo, defs[telem[hst_f->rty]], 0, 2); }
    hst_h = defs[intern(hname, strlen(hname))];
    if (!hst_h || hst_h->kind != D_FN) die("serve: no function %s", hname);
    int dbh = hst_h->np == 2 && hst_h->pty[0] == T_DB;
    if (hst_h->np == 1 && tkind[hst_h->pty[0]] == 3 && defs[telem[hst_h->pty[0]]]->nv && tkind[hst_h->rty] == 3 && defs[telem[hst_h->rty]]->nv) fl_setup(hname);
    else { if (hst_h->np != 1 + dbh || tkind[hst_h->pty[dbh]] != 3 || tkind[hst_h->rty] != 3 || defs[telem[hst_h->pty[dbh]]]->nv)
            die("serve: %s must be (def %s ((x I)) O ...), (def %s ((d db) (x I)) O ...) over records I and O, or a flow step (def %s ((ev E)) N ...) over sums (docs/architecture.md)", hname, hname, hname, hname);
        in_bind(&hst_in, defs[telem[hst_h->pty[dbh]]]); out_bind(&hst_o, defs[telem[hst_h->rty]], dbh, hst_f != 0); }
    if (tname) { hst_t = defs[intern(tname, strlen(tname))];
        if (!hst_t || hst_t->kind != D_FN || hst_t->np != 1 || telem[hst_t->pty[0]] != hst_in.r->sym || tkind[hst_t->rty] != 3) die("serve: --trap %s must be (def %s ((x %s)) O ...)", tname, tname, sym_name[hst_in.r->sym]);
        out_bind(&hst_to, defs[telem[hst_t->rty]], 0, hst_f != 0); }
    if (hst_f && telem[hst_f->pty[0]] != hst_in.r->sym) die("serve: --frame %s must take the entry's input record %s", fname, sym_name[hst_in.r->sym]);
    struct sigaction sa = { 0 }; sa.sa_handler = hst_trap_sig; sa.sa_flags = SA_NODEFER; sigaction(SIGILL, &sa, 0); sigaction(SIGTRAP, &sa, 0); sigaction(SIGSEGV, &sa, 0);
}
static int serve(const char *hname, int port, int workers, const char *dbdir, const char *tname, const char *fname, int hport) {
    host_setup(hname, tname, fname);
    if (hst_o.db >= 0) { if (workers > DBS_MAXW) die("serve: at most %d workers", DBS_MAXW);
        dbstore_open(dbdir, 1, 1, 0, 0); } /* before the fork: every worker maps the same heap, control block and file */
    double tc; compile_all(0, &tc); pack_flush(); if (hst_o.db >= 0) db_serve_logged();
    signal(SIGPIPE, SIG_IGN);
#if defined(__APPLE__)
    int ls = srv_listen(port); /* BSD SO_REUSEPORT hands every connection to one socket: the workers share this one */
    if (hport) hst_health = srv_listen(hport);
    for (int w = 1; w < workers; w++) if (fork() == 0) { dbs_w = w; break; }
#else
    for (int w = 1; w < workers; w++) if (fork() == 0) { dbs_w = w; break; } /* each worker owns its arena copy and its own listening socket */
    int ls = srv_listen(port); /* SO_REUSEPORT: the kernel balances connections over the workers' sockets */
    if (hport) hst_health = srv_listen(hport);
#endif
    fprintf(stderr, "pure serve: %s on :%d (pid %d), %d defs compiled in %.3f ms%s\n", hname, port, getpid(), nall, tc * 1e3, fl_on ? ", flow over contracts" : "");
    serve_loop(ls); return 0;
}
