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
struct Spool; struct Conn; static void spool_drain(struct Conn *c); static struct Spool *spool_start(u64 n); static void blob_sweep(void); static u64 blob_max_spool; static int blob_serving; static void blob_dir_init(const char *dbdir); static const u8 *blob_slice(i64 r, size_t *s, size_t *e); static void out_blob(struct Conn *c, i64 r); static void fs_index(void);
struct Sub; typedef struct Conn { int kind, fd; char *in; size_t nin, capin; char *out; size_t nout, capout, sent; int close, mclose; size_t need, mlen; struct Flow *flow; u64 dneed; struct Spool *sp; int bready; u8 bref[48];
    char *st; size_t nst; struct Sub *subs; int nsub, woken, nfired, fall, rdy; u64 fired[64]; int parked; double park_t0; struct Tail *tl; int ntl, captl; int dnwait; char peer[48]; double t0; Buf lq; char lim[48]; struct LmHit *lh; int nlh; struct Conn *nx, *pv; double last, at0; int served; } Conn; /* nx, pv: the open connections (hst_conns); last: its last byte in; at0: the first unanswered message's first byte, for the latency histogram */ /* peer: the client's address; t0: when its current message's first byte arrived; lq: log entries waiting for their answers to leave (src/hostlog.c) */ /* parked: its message waits for a version (src/reload.c) */ /* st: the connection's state (docs/live.md); subs: its topics; fired: topics that woke it since its last push (fall: too many, all of them) */ /* sp: a body being spooled to a blob file; bready: bref is the spooled body of the framed message */ /* kind 0; an outgoing connection (src/client.c) is kind 1, a health-port connection kind 2 */
typedef struct { Def *r; int in, now, entropy, blob, state, version, stale, peer, error, limited; } InK;           /* field indices, -1 when the record lacks one */
typedef struct { Def *r; int used, out, close, need, db, spool, state, topics, notify, want, oblob, log, limit, uncount; } OutK;
/* a slice of a --files mapping (src/blob.c, never unmapped) to send after the first `at` bytes of out: no copy */
typedef struct Tail { size_t at; const u8 *p; size_t n; } Tail;
static Def *hst_h, *hst_t, *hst_f; static InK hst_in; static OutK hst_o, hst_to, hst_fo;
static int hst_draining; /* SIGTERM: finishing what was received (src/hostops.c) */
static size_t hst_max_in = (size_t)64 << 20; /* a connection that buffers more unconsumed bytes is closed */
static const u8 *hst_bref; /* the spooled body of the message being run (src/blob.c), or none */
static Conn *hst_cur; /* the connection whose state the entry, framer or push sees */
static char rl_hex[33]; static const char *hst_stale; /* the live app version; why a message cannot run (src/reload.c) */
static u64 hst_calls, hst_sync; static int hst_locked; /* hst_sync: the commit a response waits for (group commit) */
static sigjmp_buf hst_jmp; static volatile sig_atomic_t hst_in_handler; static int hst_sig; static const char *hst_err; /* hst_sig: what ended the last trapped call; hst_err: why, for the trap's (error bytes) */
static u64 hst_pc, hst_fp; /* the generated code the last trap was in; the frame that called the handler */
#if defined(__aarch64__)
static int is_ret(u64 a) { return !(a & 3) && *(u32 *)(a - 4) == (0xD63F0000 | 16 << 5); } /* after blr x16, how gen calls */
#else
static int is_ret(u64 a) { const u8 *p = (const u8 *)a - 7; return p[0] == 0xFF && p[1] == 0x14 && p[2] == 0x25; } /* after call [slot] */
#endif
/* a trap in a primitive is named by the Pure code that called it: the first return address into the code region above it */
static void hst_trap_sig(int sig, siginfo_t *si, void *uc) { (void)si; if (hst_in_handler) {
    hst_pc = os_trap_pc(uc); u64 r = (u64)code_region;
    if (hst_pc - r >= code_used) for (u64 *p = (u64 *)(((u64)__builtin_frame_address(0) + 7) & ~7UL); (u64)p < hst_fp; p++) if (*p - r < code_used && *p - r >= 8 && is_ret(*p)) { hst_pc = *p - 1; break; }
    hst_sig = sig; siglongjmp(hst_jmp, sig); } _exit(3); }
#define HST_DBFAIL() do { hst_sig = -1; siglongjmp(hst_jmp, 1); } while (0)
static void cbuf(char **p, size_t *n, size_t *cap, const void *s, size_t k) { if (!k) return;
    if (*n + k > *cap) { while (*n + k > *cap) *cap = *cap ? *cap * 2 : 4096; *p = realloc(*p, *cap); if (!*p) die("oom"); }
    memcpy(*p + *n, s, k); *n += k;
}
static int hname_eq(const char *h, size_t hn, const char *f) { size_t fn = strlen(f); if (hn != fn) return 0; for (size_t i = 0; i < hn; i++) if (tolower((u8)h[i]) != f[i]) return 0; return 1; }
static i64 mkbytes(const char *s, size_t n) { i64 p = arena_block(n, 1); memcpy((u8 *)p + 8, s, n); return p; }
#define FLD(v, i) (((i64 *)(v))[1 + (i)])
static double now(void);
/* binding by name: every field of the record must be one the host fills (or reads), with the right type */
static int bind_field(Def *r, int i, const char *n, int ty, const char *f) { if (strcmp(sym_name[r->fname[i]], n)) return 0; if (r->fty[i] != ty) die("serve: field %s of %s must be %s", n, sym_name[r->sym], f); return 1; }
static void in_bind_opt(InK *k, Def *r, int need_in) {
    k->r = r; k->in = k->now = k->entropy = k->blob = k->state = k->version = k->stale = k->peer = k->error = k->limited = -1;
    for (int i = 0; i < r->nf; i++) { if (bind_field(r, i, "in", T_BYTES, "bytes")) k->in = i; else if (bind_field(r, i, "now", T_INT, "int")) k->now = i;
        else if (bind_field(r, i, "entropy", T_BYTES, "bytes")) k->entropy = i; else if (bind_field(r, i, "blob", T_BYTES, "bytes")) k->blob = i;
        else if (need_in && bind_field(r, i, "state", T_BYTES, "bytes")) k->state = i;
        else if (bind_field(r, i, "version", T_BYTES, "bytes")) k->version = i; else if (bind_field(r, i, "stale", T_BYTES, "bytes")) k->stale = i;
        else if (bind_field(r, i, "peer", T_BYTES, "bytes")) k->peer = i; else if (bind_field(r, i, "error", T_BYTES, "bytes")) k->error = i; else if (bind_field(r, i, "limited", T_BYTES, "bytes")) k->limited = i;
        else die("serve: input record %s has field %s; the host fills only in, now, entropy, blob, state, version, stale, peer, error and limited", sym_name[r->sym], sym_name[r->fname[i]]); }
    if (k->in < 0 && need_in) die("serve: input record %s needs (in bytes)", sym_name[r->sym]);
}
static void in_bind(InK *k, Def *r) { in_bind_opt(k, r, 1); }
/* mode 0: a stream entry's output (used, out, close, need); 1: a framed entry's (out, close); 2: the framer's
 * (len, out, close, need), with len kept in k->used */
static void out_bind(OutK *k, Def *r, int db, int mode) {
    k->r = r; k->used = k->out = k->close = k->need = k->db = k->spool = k->state = k->topics = k->notify = k->want = k->oblob = k->log = k->limit = k->uncount = -1; const char *un = mode == 2 ? "len" : "used";
    for (int i = 0; i < r->nf; i++) { if (mode != 1 && bind_field(r, i, un, T_INT, "int")) k->used = i; else if (bind_field(r, i, "out", T_BYTES, "bytes")) k->out = i;
        else if (bind_field(r, i, "close", T_INT, "int")) k->close = i; else if (mode != 1 && bind_field(r, i, "need", T_INT, "int")) k->need = i;
        else if (r->fty[i] == T_DB && mode != 2) k->db = i; else if (mode == 2 && bind_field(r, i, "spool", T_INT, "int")) k->spool = i; else if (mode == 2 && bind_field(r, i, "want", T_BYTES, "bytes")) k->want = i;
        else if (mode != 2 && bind_field(r, i, "state", T_BYTES, "bytes")) k->state = i; else if (mode != 2 && bind_field(r, i, "topics", T_BYTES, "bytes")) k->topics = i;
        else if (bind_field(r, i, "log", T_BYTES, "bytes")) k->log = i; else if (mode == 2 && bind_field(r, i, "limit", T_BYTES, "bytes")) k->limit = i;
        else if (mode != 2 && bind_field(r, i, "uncount", T_BYTES, "bytes")) k->uncount = i;
        else if (mode != 2 && bind_field(r, i, "notify", T_BYTES, "bytes")) k->notify = i; else if (mode != 2 && bind_field(r, i, "out-blob", T_BYTES, "bytes")) k->oblob = i;
        else die("serve: output record %s has field %s; the host reads only %s", sym_name[r->sym], sym_name[r->fname[i]], mode == 0 ? "used, out, out-blob, close, need, state, topics, notify, log, uncount and a db" : mode == 1 ? "out, out-blob, close, state, topics, notify, log, uncount and a db (with --frame or for --push)" : "len, out, close, need, spool, want, log and limit (a --frame result)"); }
    if (k->out < 0 || (mode != 1 && k->used < 0)) die("serve: output record %s needs %s", sym_name[r->sym], mode == 0 ? "(used int) and (out bytes)" : mode == 1 ? "(out bytes)" : "(len int) and (out bytes)");
    if ((k->db >= 0) != db) die(db ? "serve: the entry takes a db, so %s needs a db field" : "serve: %s has a db field but the entry takes no db", sym_name[r->sym]);
}
/* 32 fresh bytes from the kernel's generator, drawn 4 KB at a time: one getrandom per 128 calls instead of one per call.
 * Each byte is handed out once and wiped; every worker empties its copy of the pool right after the fork. */
static u8 hst_pool[4096]; static size_t hst_pat = sizeof hst_pool;
static void hst_entropy(u8 *r) {
    if (hst_pat == sizeof hst_pool) { for (size_t i = 0; i < sizeof hst_pool; i += 256) if (getentropy(hst_pool + i, 256)) die("serve: getentropy"); hst_pat = 0; }
    memcpy(r, hst_pool + hst_pat, 32); memset(hst_pool + hst_pat, 0, 32); hst_pat += 32;
}
static void hst_forked(void) { memset(hst_pool, 0, sizeof hst_pool); hst_pat = sizeof hst_pool; } /* no two workers share a byte */
static i64 mk_input_k(InK *k, const char *b, size_t n) {
    i64 x = arena_block(k->r->nf, 0); if (k->in >= 0) FLD(x, k->in) = mkbytes(b, n);
    if (k->now >= 0) { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); FLD(x, k->now) = (i64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000; }
    if (k->entropy >= 0) { u8 r[32]; hst_entropy(r); FLD(x, k->entropy) = mkbytes((const char *)r, 32); }
    if (k->blob >= 0) FLD(x, k->blob) = hst_bref ? mkbytes((const char *)hst_bref, 48) : mkbytes("", 0);
    if (k->state >= 0) FLD(x, k->state) = hst_cur && hst_cur->st ? mkbytes(hst_cur->st, hst_cur->nst) : mkbytes("", 0);
    if (k->version >= 0) FLD(x, k->version) = mkbytes(rl_hex, 32);
    if (k->stale >= 0) FLD(x, k->stale) = hst_stale ? mkbytes(hst_stale, strlen(hst_stale)) : mkbytes("", 0);
    if (k->peer >= 0) FLD(x, k->peer) = hst_cur ? mkbytes(hst_cur->peer, strlen(hst_cur->peer)) : mkbytes("", 0);
    if (k->error >= 0) FLD(x, k->error) = hst_err ? mkbytes(hst_err, strlen(hst_err)) : mkbytes("", 0);
    if (k->limited >= 0) FLD(x, k->limited) = hst_cur ? mkbytes(hst_cur->lim, strlen(hst_cur->lim)) : mkbytes("", 0);
    return x;
}
static i64 mk_input(const char *b, size_t n) { return mk_input_k(&hst_in, b, n); }
/* ---- --config FILE: deployment settings as a value.  An entry may take one more parameter, a record whose
 * fields (bytes or int) the host fills by name from `name = value` lines; later files override earlier ones
 * (base settings, then the environment's).  The record is built once, before workers fork, outside the arena
 * and the heap, so it is immutable and shared like a literal: a call pays nothing for it.  It is an argument,
 * so the entry stays a pure function and a test passes a literal record.  Startup refuses a field no file
 * sets and a setting no field names (a typo is an error, not a silent default).  Settings are values that can
 * reach a response or the database, so secrets stay out of them: keys are --key (mac) and --sign. */
static const char *cf_files[16]; static int cf_n, cf_env; static i64 hst_cfg; static Def *hst_cfr;
typedef struct { char *k, *v, *file; int used; } CfKV; static CfKV cf_kv[512]; static int cf_nkv;
static char *cf_trim(char *s) { while (*s == ' ' || *s == '\t') s++; char *e = s + strlen(s); while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0; return s; }
static void cf_load(void) {
    for (int f = 0; f < cf_n; f++) { FILE *fp = fopen(cf_files[f], "r"); if (!fp) die("config: cannot read %s", cf_files[f]); char line[8192]; int ln = 0;
        while (fgets(line, sizeof line, fp)) { ln++; char *s = cf_trim(line); if (!*s || *s == '#' || *s == ';') continue; char *eq = strchr(s, '=');
            if (!eq) die("config: %s:%d: expected name = value", cf_files[f], ln); *eq = 0; char *k = cf_trim(s), *v = cf_trim(eq + 1); int j = 0;
            while (j < cf_nkv && strcmp(cf_kv[j].k, k)) j++; if (j == cf_nkv) { if (cf_nkv == 512) die("config: more than 512 settings"); cf_kv[cf_nkv++].k = strdup(k); }
            cf_kv[j].v = strdup(v); cf_kv[j].file = (char *)cf_files[f]; }
        fclose(fp); }
}
static int is_cfg(int ty) { return tkind[ty] == 3 && defs[telem[ty]] && !defs[telem[ty]]->nv && (cf_n || cf_env); } /* a record parameter after the input, with --config or --config-env */
static void cf_bind(int ty, const char *who) {
    Def *r = defs[telem[ty]];
    if (hst_cfr) { if (hst_cfr != r) die("serve: %s takes config %s, but another entry takes %s: use one config record", who, sym_name[r->sym], sym_name[hst_cfr->sym]); return; }
    hst_cfr = r; cf_load(); i64 *b = xcalloc(1 + r->nf, 8); b[0] = r->nf;
    for (int i = 0; i < r->nf; i++) { const char *n = sym_name[r->fname[i]]; int j = 0; while (j < cf_nkv && strcmp(cf_kv[j].k, n)) j++;
        const char *v; char en[256]; /* --config-env: a field no file sets comes from the environment, admin-token from ADMIN_TOKEN (exact bytes, not trimmed) */
        if (j == cf_nkv) { size_t k = 0; for (; n[k] && k < sizeof en - 1; k++) en[k] = n[k] == '-' || n[k] == '.' ? '_' : toupper((u8)n[k]); en[k] = 0;
            if (!cf_env || !(v = getenv(en))) die("config: no file sets %s, a field of %s%s%s", n, sym_name[r->sym], cf_env ? ", and the environment has no " : "", cf_env ? en : ""); }
        else { cf_kv[j].used = 1; v = cf_kv[j].v; }
        if (r->fty[i] == T_BYTES) { size_t m = strlen(v); i64 *p = xcalloc(1, 16 + m); p[0] = m; memcpy(p + 1, v, m); b[1 + i] = (i64)p; }
        else if (r->fty[i] == T_INT) { char *e; errno = 0; long long x = strtoll(v, &e, 10); if (!*v || *e || errno) die("config: %s = %s (%s): %s is an int field of %s", n, v, j < cf_nkv ? cf_kv[j].file : "environment", n, sym_name[r->sym]); b[1 + i] = x; }
        else die("config: field %s of %s must be bytes or int", n, sym_name[r->sym]); }
    for (int j = 0; j < cf_nkv; j++) if (!cf_kv[j].used) die("config: %s sets %s, but %s has no such field", cf_kv[j].file, cf_kv[j].k, sym_name[r->sym]);
    hst_cfg = (i64)b;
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
#include "dbnet.c"
typedef struct { int nxv, evv, ncv, origin; Def *c, *req, *raw, *out; Endp *e; InK *xin; } FlowK; /* origin: the request field naming the host, for a public endpoint */ /* xin: the event variant also takes a fresh input (now, entropy) */
static FlowK fl_k[64]; static int fl_nk, fl_on, fl_start_v, fl_reply_v, fl_max = 16, fl_db = -1, fl_nxf = -1, fl_unc = -1; static Def *fl_ev, *fl_nx; /* fl_db, fl_nxf, fl_unc: a db flow's result record fields */
static void lm_uncount(struct Conn *c, i64 v); /* src/limit.c */
#define hst_dbon (hst_o.db >= 0 || fl_db >= 0) /* the entry runs on the database: a handler or a db flow */
static char *fl_end[64], *fl_sign[64]; static int fl_nend, fl_nsign; static FILE *fl_vlog; static u64 fl_calls, fl_viol, fl_busy;
static Endp fl_eps[64]; static int fl_neps;
/* A flow in flight owns one slice of the arena (FL_SLOTS slices), so a flow parked on a call keeps its state,
 * request and outcome values in place while other requests run in other slices: parking costs nothing and
 * nothing is copied.  A finished flow's slice is reused whole, as the arena is reset between requests. */
#define FL_SLOTS 256
typedef struct Flow { Conn *c; int slot, steps, insync, tick; u64 bump; i64 ev, nx; FlowK *k; Out *o; } Flow; /* tick: a --tick run, no connection */
static int tk_live; /* --tick runs in flight */
static Flow *fl_live[FL_SLOTS]; static int fl_free[FL_SLOTS], fl_nfree; static size_t fl_slice;
static u64 pl_end; /* the end of the arena for calls outside flows, once flows hold slices */
static void hst_plain(void) { arena_reset(); if (pl_end) arena_ctl[1] = pl_end; }
static void fl_enter(Flow *f) { arena_ctl[0] = f->bump; arena_ctl[1] = (u64)arena_base + (u64)(f->slot + 1) * fl_slice; }
static void fl_leave(Flow *f) { f->bump = arena_ctl[0]; }
static int fl_call(void *code, i64 a, i64 *r) { /* a trap anywhere in Pure code ends the flow with a 500 */
    hst_pc = 0; hst_fp = (u64)__builtin_frame_address(0); if (sigsetjmp(hst_jmp, 0)) { hst_in_handler = 0; return 0; }
    hst_in_handler = 1; *r = ((i64(*)(i64, i64))code)(a, hst_cfg); hst_in_handler = 0; return 1; /* the config record: a last parameter, or ignored (C ABI) */
}
static void put_clean_buf(Buf *b, const u8 *s, i64 k) { for (i64 i = 0; i < k; i++) { char ch = s[i] == '\r' || s[i] == '\n' ? ' ' : s[i]; bput(b, &ch, 1); } }
/* the request record as an HTTP request: method, path, query and body by name, timeout-ms, every other non-empty bytes
 * field a header (CR and LF replaced, so no field can inject a header); signed as the endpoint's --sign says */
static void fl_request(FlowK *k, Endp *e, i64 call, char *method, int *tmo, Buf *o) {
    Def *Q = k->req; Buf cl = { 0 }; size_t off[64][2]; int nh = 0; const char *hn[64]; size_t mo = 0, mn = 0, po = 0, pn = 0, qo = 0, qn = 0; const u8 *bdy = (const u8 *)""; i64 nb = 0; int bb = 0; *tmo = 5000;
    for (int i = 0; i < Q->nf; i++) { const char *f = sym_name[Q->fname[i]]; i64 v = ((i64 *)call)[1 + i];
        if (Q->fty[i] == T_INT) { if (!strcmp(f, "timeout-ms") && v > 0) *tmo = v > 600000 ? 600000 : v; continue; }
        if (Q->fty[i] != T_BYTES) continue; const u8 *s = (const u8 *)v + 8; i64 n = *(i64 *)v;
        if (!strcmp(f, "body-blob")) { size_t a, z; const u8 *p = n == 48 ? blob_slice(v, &a, &z) : 0; if (p) { bdy = p + a; nb = z - a; bb = 1; } continue; } /* a blob slice as the body (src/blob.c) */
        if (!strcmp(f, "body")) { if (!bb) { bdy = s; nb = n; } continue; }
        size_t at = cl.n; put_clean_buf(&cl, s, n);
        if (!strcmp(f, "method")) { mo = at; mn = n; } else if (!strcmp(f, "path")) { po = at; pn = n; } else if (!strcmp(f, "query")) { qo = at; qn = n; }
        else if (i == k->origin) continue;
        else if (n && nh < 64 && strcmp(f, "host") && strcmp(f, "content-length") && (strcmp(f, "authorization") || !e->auth)) { /* the program's own credential only where the runtime signs nothing */ hn[nh] = f; off[nh][0] = at; off[nh][1] = n; nh++; } }
    if (!mn || mn > 15) { strcpy(method, "GET"); } else { memcpy(method, cl.p + mo, mn); method[mn] = 0; }
    Hdr h[64]; for (int i = 0; i < nh; i++) h[i] = (Hdr){ hn[i], strlen(hn[i]), (u8 *)cl.p + off[i][0], off[i][1] };
    build_req(e, method, (u8 *)cl.p + po, pn, (u8 *)cl.p + qo, qn, h, nh, bdy, nb, o); free(cl.p);
}
static Endp *fl_target(FlowK *k, i64 call, int *why) {
    i64 v = k->origin >= 0 ? ((i64 *)call)[1 + k->origin] : 0; return call_endp(k->e, v ? (const u8 *)v + 8 : (const u8 *)"", v ? *(i64 *)v : 0, why);
}
/* transport: 0 a response arrived, 1 could not connect or no request byte was sent (safe to retry), 2 timed out after
 * sending (the call may have taken effect), 3 broken (reset, truncated or not HTTP; may also have taken effect),
 * 4 refused before anything was sent: a public endpoint's origin is malformed or its host is not allowed (permanent) */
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
    if (f->tick) tk_live--;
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
    i64 ev = sum_block(k->evv, 2 + !!k->xin); ((i64 *)ev)[2] = ((i64 *)f->nx)[2]; ((i64 *)ev)[3] = out; if (k->xin) ((i64 *)ev)[4] = mk_input_k(k->xin, "", 0); f->ev = ev; return 1;
}
static i64 txn(void *code, int dbf, i64 x);
/* run steps until the flow replies or parks on a call */
static void fl_advance(Flow *f) {
    fl_enter(f);
    for (;;) {
        if (f->steps++ >= fl_max) { hst_sig = -2; fl_finish(f, 0, 500, "flow exceeded its step limit\n"); return; }
        i64 nx;
        if (fl_db >= 0) { /* a db flow: every step is a transaction of its own, as a --tick step is */
            i64 rs = txn(hst_h->code[0], fl_db, f->ev); if (!rs) { fl_finish(f, 0, 500, "resource trap\n"); return; }
            if (fl_unc >= 0 && f->c) lm_uncount(f->c, FLD(rs, fl_unc));
            if (f->c && hst_sync > f->c->dneed) f->c->dneed = hst_sync; /* the reply waits for every commit the flow made */
            nx = FLD(rs, fl_nxf); }
        else if (!fl_call(hst_h->code[0], f->ev, &nx)) { fl_finish(f, 0, 500, "resource trap\n"); return; }
        i64 tag = ((i64 *)nx)[1]; if (tag == fl_reply_v) { fl_leave(f); fl_finish(f, ((i64 *)nx)[2], 0, 0); return; }
        FlowK *k = 0; for (int j = 0; j < fl_nk; j++) if (fl_k[j].nxv == tag) k = &fl_k[j];
        if (fl_db >= 0 && hst_sync) { dbs_sync(hst_sync); hst_sync = 0; } /* the outbox: what the flow committed is durable before its call leaves */
        f->k = k; f->nx = nx; int why; Endp *e = fl_target(k, ((i64 *)nx)[3], &why); fl_calls++;
        if (!e) { if (!fl_outcome(f, why, 0)) return; continue; } /* refused by the address policy (4), or no room (1): nothing was sent */
        char m[16]; int tmo; Buf rq = { 0 }; fl_request(k, e, ((i64 *)nx)[3], m, &tmo, &rq);
        Out *o = out_get(e);
        if (!o) { free(rq.p); if (!fl_outcome(f, 1, 0)) return; continue; } /* no socket or no route: nothing was sent */
        f->o = o; fl_leave(f); out_start(o, f, &rq, m, tmo); return;
    }
}
static void tk_advance(Flow *f);
static void flow_call_done(void *fv, Out *moved, int tr, Resp *r) {
    Flow *f = fv; if (tr == -1) { f->o = moved; return; } f->o = 0;
    fl_enter(f); int go = fl_outcome(f, tr, r); if (!go) return; fl_leave(f); if (f->tick) tk_advance(f); else fl_advance(f);
}
static void fl_timeouts(void) {
    double t = now(); for (int i = 0; i < FL_SLOTS; i++) { Flow *f = fl_live[i]; if (f && f->o && t > f->o->deadline) out_finish(f->o, f->o->sent ? 2 : 1, 0); }
}
static int fl_wait_ms(void) {
    double t = now(), m = -1; for (int i = 0; i < FL_SLOTS; i++) { Flow *f = fl_live[i]; if (f && f->o && (m < 0 || f->o->deadline < m)) m = f->o->deadline; }
    return m < 0 ? -1 : m <= t ? 0 : (int)((m - t) * 1000) + 1;
}
static Endp *fl_endpoint(const char *cn) { /* --endpoint NAME=ADDR binds contract NAME, or every contract named NAME.something (NAME may hold dots
 * itself: oidc.apple binds oidc.apple.keys and oidc.apple.token); the longest NAME wins, and among equals the last given */
    size_t cl = strlen(cn); Endp *best = 0; size_t bn = 0;
    for (int j = 0; j < fl_neps; j++) { size_t n = strlen(fl_eps[j].name); if (n <= cl && !memcmp(fl_eps[j].name, cn, n) && (n == cl || cn[n] == '.') && n >= bn) { best = &fl_eps[j]; bn = n; } }
    return best;
}
static void fl_endpoints(void) { /* --endpoint and --sign, once, for flows and --tick alike */
    static int done; if (done) return; done = 1;
    for (int j = 0; j < fl_nend; j++) { char *eq = strchr(fl_end[j], '='); if (!eq || eq - fl_end[j] >= 64) die("--endpoint NAME=https://HOST[:PORT] | NAME=HOST:PORT");
        Endp *e = &fl_eps[fl_neps++]; memcpy(e->name, fl_end[j], eq - fl_end[j]);
        if (!strcmp(eq + 1, "public")) { e->pub = 1; cl_ca_load(); continue; } /* the host comes from each request (client.c) */
        parse_url(eq + 1, e, 0, 0); if (!ep_resolve(e)) fprintf(stderr, "serve: cannot resolve %s yet: calls to it fail until it does\n", e->host); /* one outside service gone from DNS must not keep the server from starting */ if (e->tls) cl_ca_load(); }
    for (int j = 0; j < fl_nsign; j++) { char *eq = strchr(fl_sign[j], '='); int hit = 0; if (!eq) die("--sign NAME=SPEC");
        for (int i = 0; i < fl_neps; i++) if (strlen(fl_eps[i].name) == (size_t)(eq - fl_sign[j]) && !memcmp(fl_eps[i].name, fl_sign[j], eq - fl_sign[j])) { endpoint_sign(&fl_eps[i], eq + 1); hit = 1; }
        if (!hit) die("--sign %.*s: no --endpoint of that name", (int)(eq - fl_sign[j]), fl_sign[j]); }
    if (!fl_vlog) fl_vlog = stderr;
    /* calls that are not flows (requests when only --tick makes calls, --push, a trap answered outside a flow) start
     * at arena_base, so the slices a parked flow keeps its state in must lie above them: slot 0 when every request is a
     * flow, the lower half when only ticks are */
    fl_slice = (arena_size / FL_SLOTS) & ~(size_t)4095; int lo = fl_on ? 1 : FL_SLOTS / 2; for (int i = FL_SLOTS - 1; i >= lo; i--) fl_free[fl_nfree++] = i;
    pl_end = (u64)arena_base + (u64)lo * fl_slice;
}
/* every variant of N but `skip` names a contract C and is (C (st T) (call Q)); E then has (C (st T) (o OUT)), or,
 * when xin is given, (C (st T) (o OUT) (x I)) with I its input record, filled afresh when the outcome arrives */
static void fl_contracts(const char *hname, Def *E, Def *N, int skip, FlowK *ks, int *nk, InK *xin) {
    fl_endpoints();
    for (int v = 0; v < N->nv; v++) { if (v == skip) continue; const char *cn = sym_name[N->vname[v]]; Def *c = defs[N->vname[v]];
        if (!c || c->kind != D_CONTRACT) die("serve: %s: result variant %s names no contract", hname, cn);
        FlowK *k = &ks[(*nk)++]; k->c = c; k->nxv = v; k->req = defs[c->callees[0]]; k->out = defs[c->callees[1]]; k->raw = defs[telem[defs[c->callees[2]]->pty[0]]];
        k->ncv = variant_named(k->out, "nonconforming"); k->evv = variant_named(E, cn);
        if (N->vnf[v] != 2 || N->vfty[v][1] != rec_of(k->req->sym)) die("serve: %s: result variant %s must be (%s (st T) (call %s))", hname, cn, cn, sym_name[k->req->sym]);
        int ne = k->evv < 0 ? 0 : E->vnf[k->evv]; k->xin = xin && ne == 3 && E->vfty[k->evv][2] == rec_of(xin->r->sym) ? xin : 0;
        if (k->evv < 0 || (ne != 2 && !k->xin) || E->vfty[k->evv][0] != N->vfty[v][0] || E->vfty[k->evv][1] != rec_of(k->out->sym))
            die("serve: %s: the event sum needs (%s (st T) (o %s)%s) with the same T as the result variant", hname, cn, sym_name[k->out->sym], xin ? ", optionally with (x I) after it" : "");
        const char *dot = strchr(cn, '.'); int pl = dot ? (int)(dot - cn) : (int)strlen(cn);
        if (!(k->e = fl_endpoint(cn))) die("serve: contract %s has no endpoint: pass --endpoint %.*s=https://HOST, %.*s=HOST:PORT or %.*s=public", cn, pl, cn, pl, cn, pl, cn);
        k->origin = -1; for (int i = 0; i < k->req->nf; i++) if (!strcmp(sym_name[k->req->fname[i]], "origin") && k->req->fty[i] == T_BYTES) k->origin = i;
        if (k->e->pub && k->origin < 0) die("serve: contract %s goes to a public endpoint, so its request record %s needs (origin bytes): https://HOST[:PORT]", cn, sym_name[k->req->sym]); }
}
/* dbh: a db flow (def FN ((d db) (ev E)) T ...), T a record of (db db) and (next N); every step commits like a --tick step */
static void fl_setup(const char *hname, int dbh) {
    Def *E = defs[telem[hst_h->pty[dbh]]], *N = defs[telem[hst_h->rty]];
    if (dbh) { Def *R = N; fl_db = fl_nxf = fl_unc = -1;
        for (int i = 0; i < R->nf; i++) { const char *f = sym_name[R->fname[i]];
            if (R->fty[i] == T_DB) fl_db = i; else if (!strcmp(f, "next") && tkind[R->fty[i]] == 3 && defs[telem[R->fty[i]]]->nv) fl_nxf = i; else if (bind_field(R, i, "uncount", T_BYTES, "bytes")) fl_unc = i;
            else die("serve: flow %s: result record %s has field %s; the host reads only a db, (next N) with N a sum and (uncount bytes)", hname, sym_name[R->sym], f); }
        if (fl_db < 0 || fl_nxf < 0) die("serve: flow %s: result record %s needs (db db) and (next N) (docs/effects.md)", hname, sym_name[R->sym]);
        N = defs[telem[R->fty[fl_nxf]]]; }
    fl_ev = E; fl_nx = N; fl_on = 1;
    fl_start_v = variant_named(E, "start"); fl_reply_v = variant_named(N, "reply");
    if (fl_start_v < 0 || E->vnf[fl_start_v] != 1 || tkind[E->vfty[fl_start_v][0]] != 3) die("serve: flow %s: its event sum needs (start (x I)) with an input record I", hname);
    if (fl_reply_v < 0 || N->vnf[fl_reply_v] != 1 || tkind[N->vfty[fl_reply_v][0]] != 3) die("serve: flow %s: its result sum needs (reply (o O)) with an output record O", hname);
    in_bind(&hst_in, defs[telem[E->vfty[fl_start_v][0]]]); out_bind(&hst_o, defs[telem[N->vfty[fl_reply_v][0]]], 0, hst_f != 0);
    char who[300]; snprintf(who, sizeof who, "flow %s", hname); fl_contracts(who, E, N, fl_reply_v, fl_k, &fl_nk, &hst_in);
}
/* ---- calling the entry on a connection's buffered bytes */
static int tx_db; /* the db field of the result being committed, while a transaction runs */
static u64 hst_ran_seq; /* the database version the handler's last run read: recorded with its input (src/debug.c) */
/* PURE_RERUNS=1: a line for each rerun: the message's first line, how long the lost run took, how many commits it raced, and
 * the read (its number and interval) that one of them wrote into, with that key */
static int rerun_key(char *b, i64 key) { if (!key) { b[0] = '*'; return 1; } int n = 0; i64 l = *(i64 *)key; const u8 *k = (u8 *)key + 8; for (i64 i = 0; i < l && i < 60; i++) n += snprintf(b + n, 5, k[i] > 32 && k[i] < 127 ? "%c" : "\\%02x", k[i]); return n; }
static void rerun_log(double dt, u64 behind, int locked) { if (!db_wl_why) return;
    i64 *w = db_wlog_sorted ? db_wl_w : db_wlog; int nw = db_wlog_sorted ? db_wl_wn : db_wlog_n, at = 0; if (dbs_met) while (at < nw - 1 && !db_wl_in(w + 2 * at, dbs_met)) at++;
    char b[1200]; int n = snprintf(b, 200, "pure serve: rerun%s after %.1f ms, %llu commits behind, %d reads, ", locked ? " under the lock" : "", dt * 1e3, (unsigned long long)behind, nw);
    if (!dbs_met) n += snprintf(b + n, 60, db_wlog_full ? "too many" : "too far behind");
    else { n += snprintf(b + n, 40, "read %d ", at); n += rerun_key(b + n, w[2 * at]); n += snprintf(b + n, 5, " .. "); n += rerun_key(b + n, w[2 * at + 1]); n += snprintf(b + n, 9, " meets "); n += rerun_key(b + n, dbs_met); }
    n += snprintf(b + n, 12, hst_cur ? " in " : " in a tick"); if (hst_cur) for (size_t i = 0; i < hst_cur->nin && i < 100 && (u8)hst_cur->in[i] >= 32; i++) b[n++] = hst_cur->in[i];
    b[n++] = '\n'; if (write(2, b, n) < 0) {} }
static i64 txn(void *code, int dbf, i64 x) { /* 0 after a trap */
    i64 rs; tx_db = dbf; hst_pc = 0; hst_fp = (u64)__builtin_frame_address(0); if (sigsetjmp(hst_jmp, 0)) { hst_in_handler = 0; memo_root = 0; if (tx_db >= 0) { if (hst_locked) dbs_unlock(); hst_locked = 0; dbs_unpin(); } return 0; }
    if (dbf < 0) { hst_in_handler = 1; rs = ((i64(*)(i64, i64))code)(x, hst_cfg); hst_in_handler = 0; return rs; }
    if (dn_paddr) { /* --primary: run on the local copy; a write commits on the primary or reruns on a newer copy (src/dbnet.c) */
        typedef i64 (*hfn)(i64, i64, i64); int fresh = !dn_linear; DbSnap v; i64 nd;
    dn_run: v = dbs_snap(); db_wl_new(); dbw_reset();
        hst_ran_seq = v.seq; memo_at(v.root, v.seq, 0); hst_in_handler = 1; rs = ((hfn)code)(v.root, x, hst_cfg); hst_in_handler = 0; memo_root = 0; nd = FLD(rs, dbf);
        if (nd == v.root && !fresh) { u64 rv; if (dn_read_seq(&rv)) HST_DBFAIL(); fresh = 1; /* read only: the copy must hold the read version (src/dbnet.c) */
            if (rv > v.seq) { dbs_unpin(); if (dn_wait(rv)) HST_DBFAIL(); goto dn_run; } }
        Def *ent = dn_entry(code);
        if (nd != v.root && dn_pipe && ent && dn_send_commit(v.seq, ent, x, v.root, nd)) { dbs_unpin(); dn_pend_new = 1; return rs; } /* answered later in the turn (dn_collect) */
        for (int t = 0; nd != v.root; t++) { static DbWs ws; dbs_ws_keys(&ws, v.root, nd); u64 s; int c = dn_commit(v.seq, &ws, &s, ent, x);
            if (c < 0 || t == 1000) HST_DBFAIL(); /* the outcome is unknown, as with any database whose connection breaks during a commit */
            dbs_unpin(); if (c == 0 && t >= 1 && dn_lock(&s)) HST_DBFAIL(); /* conflicted twice: rerun holding the commit lock */
            if (c && dn_linear) { if (s > dn_floor) dn_floor = s; } else if (dn_wait(s)) HST_DBFAIL();
            if (c) { if (dn_out) { rs = dn_out; FLD(rs, dbf) = dbs->root; } break; } /* read your writes: the copy holds the commit before the answer leaves; a rerun on the primary answers with its output */
            __atomic_fetch_add(&dbs->reruns, 1, __ATOMIC_RELAXED); v = dbs_snap(); db_wl_new(); dbw_reset();
            hst_ran_seq = v.seq; memo_at(v.root, v.seq, 0); hst_in_handler = 1; rs = ((hfn)code)(v.root, x, hst_cfg); hst_in_handler = 0; memo_root = 0; nd = FLD(rs, dbf);
            if (nd == v.root && t >= 1) dn_unlock(); }
        dbs_unpin(); return rs; }
    /* run on a pinned snapshot with no lock; a write commits if nothing committed since, else reruns serially */
    typedef i64 (*hfn)(i64, i64, i64); u64 am = arena_ctl[0]; int tries = 0; DbSnap v; double t0;
    run: arena_ctl[0] = am; v = dbs_snap(); db_wl_new(); dbw_reset(); t0 = now();
    hst_ran_seq = v.seq; memo_at(v.root, v.seq, 0); hst_in_handler = 1; rs = ((hfn)code)(v.root, x, hst_cfg); hst_in_handler = 0; memo_root = 0; i64 nd = FLD(rs, dbf);
    if (nd != v.root) { static DbWs ws; dbs_ws_keys(&ws, v.root, nd); /* outside the lock: the lock covers only checking, appending and publishing */
        double dt = now() - t0; if (db_wlog_n > 64 && __atomic_load_n(&dbs->seq, __ATOMIC_ACQUIRE) != v.seq) db_wl_sort();
        dbs_lock(); hst_locked = 1;
        DbSnap cur = dbs_cur(); i64 rb;
        if (cur.tok != v.tok && db_wlog_n > 64 && !db_wlog_sorted) { hst_locked = 0; dbs_unlock(); db_wl_sort(); dbs_lock(); hst_locked = 1; cur = dbs_cur(); }
        /* raced: keep the result if the commits since did not touch what it read or wrote (same file generation),
         * else rerun it on the current version: serially, but a run over 2 ms, which would hold up every other write,
         * first twice more without the lock */
        if (cur.tok != v.tok && cur.tok >> 48 == v.tok >> 48 && (rb = dbs_rebase(&ws, v.seq, cur.root, cur.seq)) >= 0) { dbs->rebases++; v = cur; nd = rb; }
        else if (cur.tok != v.tok && dt > 2e-3 && tries < 2) { dbs->reruns++; tries++; rerun_log(dt, cur.seq - v.seq, 0); hst_locked = 0; dbs_unlock(); dbs_unpin(); goto run; }
        else if (cur.tok != v.tok) { dbs->reruns++; rerun_log(dt, cur.seq - v.seq, 1); arena_ctl[0] = am; v = cur; hst_ran_seq = v.seq; memo_at(v.root, v.seq, 1); hst_in_handler = 1; rs = ((hfn)code)(v.root, x, hst_cfg); hst_in_handler = 0; memo_root = 0; nd = FLD(rs, dbf); dbs_ws(&ws, v.root, nd); }
        u64 c = dbs_commit_ws(v.root, nd, &ws); if (c == DBS_FULL) HST_DBFAIL(); /* disk full: nothing written, a database trap (503); reads go on */
        if (c) v.seq = c; hst_locked = 0; dbs_unlock(); }
    dbs_unpin(); if (v.seq > hst_sync) hst_sync = v.seq;
    return rs;
}
static i64 guarded(i64 x) { hst_ran_seq = ~0ULL; i64 rs = txn(hst_h->code[0], hst_o.db, x); if (dbg_rec) dbg_record(hst_h, hst_h->np >= 2 && hst_h->pty[0] == T_DB, x, hst_ran_seq); return rs; } /* PURE_RECORD: each input and the version it read, for pure debug --replay */
#include "hostlog.c"
#include "limit.c"
#include "live.c"
/* the output's out-blob: a blob reference whose slice goes after `out` (protocol-neutral: the program framed it).  A slice of
 * a --files file is queued by pointer into its mapping, which lives as long as the process; anything else is copied */
static const u8 *fs_slice(i64 r, size_t *n);
static void out_blob(Conn *c, i64 r) {
    if (*(i64 *)r != 48) return; size_t n; const u8 *p = fs_slice(r, &n);
    if (p && n > 16384) { if (c->ntl == c->captl) { c->captl = c->captl ? 2 * c->captl : 4; c->tl = realloc(c->tl, c->captl * sizeof *c->tl); if (!c->tl) die("oom"); }
        c->tl[c->ntl++] = (Tail){ c->nout, p, n }; return; }
    size_t s, e; if (!p) { p = blob_slice(r, &s, &e); if (!p) return; p += s; n = e - s; }
    cbuf(&c->out, &c->nout, &c->capout, p, n);
}
/* send `out`, consume `used`; 1 if the host should call again on what is left */
static int apply_out(Conn *c, i64 rs, OutK *o, size_t rem) {
    i64 used = o->used >= 0 ? FLD(rs, o->used) : (i64)rem, w = FLD(rs, o->out), need = o->need >= 0 ? FLD(rs, o->need) : 0; /* framed: the message */
    size_t n0 = c->nout; int t0n = c->ntl;
    cbuf(&c->out, &c->nout, &c->capout, (u8 *)w + 8, *(i64 *)w); if (o->oblob >= 0) out_blob(c, FLD(rs, o->oblob)); lv_apply(c, rs, o);
    if (o->log >= 0) { u64 sent = c->nout - n0; for (int i = t0n; i < c->ntl; i++) sent += c->tl[i].n; lg_take(&c->lq, FLD(rs, o->log), c->peer, c->t0, sent); }
    if (o->uncount >= 0) lm_uncount(c, FLD(rs, o->uncount)); /* --limit: hits this message shouldn't have made */
    if (hst_f && c->mclose) { c->close = 1; c->mclose = 0; } /* the framer said this message ends the connection */
    if (o != &hst_fo) { c->bready = 0; c->lim[0] = 0; } /* the message, and its spooled body, are done */
    if (used < 0) used = 0; if ((size_t)used > rem) used = rem;
    memmove(c->in, c->in + used, c->nin - used); c->nin -= used;
    if (used && o != &hst_fo && !c->at0) c->at0 = c->t0;
    if (used && o != &hst_fo) c->served = 1;
    if (used && o != &hst_fo && hst_draining && c->nin == used) c->close = 1; /* stopping: the answer goes out with the end of the connection behind it, in the same flush */
    if (used) c->t0 = c->nin ? now() : 0; /* a pipelined message's time starts when the one before it is answered */
    if (o->close >= 0 && FLD(rs, o->close)) { c->close = 1; return 0; }
    if (!used) { c->need = need > 0 && (size_t)need > rem ? (size_t)need : rem + 1; return 0; }
    c->need = 0; return 1;
}
/* after a trap (or a flow over its step limit): --trap FN answers in a fresh arena, else the connection closes */
/* a --trap FN that takes a db runs as a transaction of its own on the current version (the trapped call's writes are
 * gone), so it can record an error report that a --tick job delivers later (docs/logging.md) */
static int trap_call(i64 x, i64 *rs) { if (hst_to.db >= 0) { *rs = txn(hst_t->code[0], hst_to.db, x); return *rs != 0; } return fl_call(hst_t->code[0], x, rs); }
static const char *hst_at(void) { static char b[700]; char w[600]; if (!hst_pc) return ""; trap_where(hst_pc, w, sizeof w); snprintf(b, sizeof b, " at=\"%s\"", w + 4); return b; } /* the definition it was in */
static void trapped(Conn *c, Flow *f) {
    const char *why = hst_why(hst_sig); hst_traps++;
    if (!hst_t || hst_to.log < 0) lg_host("level=error source=host msg=trap error=%s entry=%s%s peer=%s%s", why, sym_name[hst_h->sym], hst_at(), c->peer[0] ? c->peer : "-", hst_t ? "" : " closed=1");
    if (!hst_t) { c->close = 1; return; }
    if (f) { arena_ctl[0] = (u64)arena_base + (u64)f->slot * fl_slice; arena_ctl[1] = arena_ctl[0] + fl_slice; } else hst_plain(); /* a flow's own slice: others are live */
    hst_bref = c->bready ? c->bref : 0; hst_err = why; i64 x = mk_input(c->in, c->mlen), rs; hst_bref = 0; hst_err = 0;
    if (!trap_call(x, &rs)) { lg_host("level=error source=host msg=\"trap handler trapped\" error=%s trap=%s peer=%s", hst_why(hst_sig), sym_name[hst_t->sym], c->peer[0] ? c->peer : "-"); c->close = 1; return; }
    if (hst_sync > c->dneed) c->dneed = hst_sync; /* its report is durable before the answer leaves */
    if (apply_out(c, rs, &hst_to, c->mlen)) c->need = 0;
}
/* call the entry while bytes are buffered and it consumes some; a call that consumes nothing waits for `need` */
/* --frame FN: the framer sees every buffered byte and says how long the first message is; the entry then sees
 * exactly that message (and is not told about later ones), and the host consumes it.  0 if nothing to run yet */
static int rl_want(const char *w, size_t n, Conn *c, char *why, size_t wn); static void rl_park_add(Conn *c); static H rl_live; static Conn rl_wc; static void rl_watch(int ep);
static int frame(Conn *c) {
    c->mlen = c->nin; if (!hst_f) return 1; i64 rs;
    for (int again = 0;; again++) {
    if (fl_on) { if (!fl_nfree) { fl_busy++; c->close = 1; return 0; } /* scratch in the slice the flow will take */
        arena_ctl[0] = (u64)arena_base + (u64)fl_free[fl_nfree - 1] * fl_slice; arena_ctl[1] = arena_ctl[0] + fl_slice; } else hst_plain();
    if (!fl_call(hst_f->code[0], mk_input(c->in, c->nin), &rs)) { c->close = 1; return 0; }
    i64 n = FLD(rs, hst_fo.used);
    if (n <= 0) { apply_out(c, rs, &hst_fo, c->nin); return 0; } /* consumes nothing: an error reply and close, or wait for `need` */
    c->mlen = (size_t)n > c->nin ? c->nin : (size_t)n; c->mclose = hst_fo.close >= 0 && FLD(rs, hst_fo.close);
    i64 w = hst_fo.want >= 0 ? FLD(rs, hst_fo.want) : 0;
    if (w && *(i64 *)w) { /* the message needs a version of the program (src/reload.c) */
        H v0 = rl_live; char why[1024]; int r = rl_want((const char *)w + 8, *(i64 *)w, c, why, sizeof why);
        if (r > 0 && !heq(v0, rl_live) && !again) continue; /* a reload just happened: frame again with the new framer */
        if (!r) { c->mclose = 0; rl_park_add(c); return 0; }
        if (r < 0) { c->park_t0 = 0; c->mclose = 0; hst_stale = why; i64 x = mk_input(c->in, c->mlen); hst_stale = 0; /* answered by --trap, with stale saying why */
            if (!hst_t || !trap_call(x, &rs)) { c->close = 1; return 0; }
            apply_out(c, rs, &hst_to, c->mlen); return 0; } }
    c->park_t0 = 0; break; }
    lm_check(c, hst_fo.limit >= 0 ? FLD(rs, hst_fo.limit) : 0); /* --limit: counted once, when the message is about to run */
    i64 sp = hst_fo.spool >= 0 ? FLD(rs, hst_fo.spool) : 0;
    if (sp > 0) { /* the next sp bytes are this message's body: to a blob file as they arrive, never buffered whole */
        if ((u64)sp > blob_max_spool || !(c->sp = spool_start(sp))) { c->close = 1; return 0; }
        if (c->capin < 262144) { c->capin = 262144; c->in = realloc(c->in, c->capin); if (!c->in) die("oom"); }
        spool_drain(c); return !c->sp && !c->close; }
    return 1;
}
/* call the entry while bytes are buffered and it consumes some; a call that consumes nothing waits for `need` */
static void process(Conn *c) {
    while (!c->close && !c->flow && !c->sp && !c->dnwait && (c->bready || (c->nin && c->nin >= c->need))) { /* a parked flow holds the connection's later bytes until it answers, keeping replies in order */
        if (!c->bready) { hst_bref = 0; if (!frame(c)) return; } /* a spooled body that just completed: its head is still framed */
        hst_calls++; hst_bref = c->bready ? c->bref : 0;
        if (fl_on) { if (!fl_nfree) { fl_busy++; c->close = 1; return; } /* every slice holds a parked flow */
            Flow *fl = xcalloc(1, sizeof *fl); fl->slot = fl_free[--fl_nfree]; fl_live[fl->slot] = fl; fl->c = c; fl->bump = (u64)arena_base + (u64)fl->slot * fl_slice; fl_enter(fl);
            i64 ev = sum_block(fl_start_v, 1); ((i64 *)ev)[2] = mk_input(c->in, c->mlen); hst_bref = 0; fl->ev = ev; fl_leave(fl); c->flow = fl; fl->insync = 1;
            fl_advance(fl); /* runs until it replies or parks on a call; a parked flow answers later, through conn_resume */
            if (c->flow) { c->flow->insync = 0; return; } continue; }
        hst_plain(); dn_pipe = dn_paddr && dn_np < DN_NP && hst_cur == c; dn_pend_new = 0; i64 rs = guarded(mk_input(c->in, c->mlen)); hst_bref = 0; dn_pipe = 0;
        if (rs && dn_pend_new) { DnP *q = &dn_pq[dn_np++]; q->c = c; q->enc.n = 0; dn_enc(&q->enc, rs, hst_h->rty, 0); c->dnwait = 1; return; } /* its commit is in flight: the connection waits */
        if (!rs) { trapped(c, 0); continue; }
        if (!apply_out(c, rs, &hst_o, c->mlen)) return;
    }
}
/* ---- --tick FN: work the host starts by itself, on a timer, over the database (background jobs, schedules)
 * FN is (def FN ((d db) (ev E)) T ...), optionally with the config record last.  E has (tick (x I)), I an input
 * record without `in` (now, entropy), and a variant per contract it calls; T is a record of (db db), the database
 * to commit, (wait int), how many ms until FN wants to run again if nothing changes, and (next N), N a sum of
 * (done) and contract variants (C (st S) (call Q)) as for flows.  E's contract variants may carry a third field
 * (x I), a fresh clock and entropy, since an outcome can arrive long after the tick that asked for the call.
 * Each step is a database transaction like a request's, so it reruns on a race and a trap commits nothing.
 * Before a call leaves, the commit that preceded it is durable (an outbox): a program that records "attempt in
 * flight" in that commit finds the record after a crash and knows the call may have been made.  Every worker
 * ticks (--tick-workers N: the first N); each runs FN when its `wait` is over, or, at most every --tick-ms (default
 * 100), when another commit happened since its last run.  The workers' polls are spread evenly over that period, so
 * a job enqueued by a request starts within about --tick-ms / workers.  Workers that run FN at once race like
 * concurrent requests: the claim that commits first wins, and the other run is rebased or rerun on top of it, where
 * it finds the claim and takes the next piece of work.  Up to --jobs N
 * (default 16) ticks may be parked on calls at once; a tick that starts a call is followed at once by another,
 * which picks the next piece of work.  The host knows nothing of queues: lib/jobs.pure is one in Pure. */
static Def *tk_h; static InK tk_in; static FlowK tk_k[64]; static int tk_nk, tk_tick_v, tk_done_v, tk_db, tk_wait, tk_next, tk_notify, tk_log = -1;
static int tk_max = 16, tk_poll = 100, tk_again, tk_nw = 1 << 30; /* tk_nw: --tick-workers, how many workers tick */ static double tk_at, tk_last; static u64 tk_seen, tk_runs, tk_traps;
static double now_ms(void) { return now() * 1e3; }
static void tk_setup(const char *n) {
    tk_h = defs[intern(n, strlen(n))]; Def *h = tk_h;
    if (!h || h->kind != D_FN || h->np < 2 || h->np > 3 || h->pty[0] != T_DB || tkind[h->pty[1]] != 3 || !defs[telem[h->pty[1]]]->nv || tkind[h->rty] != 3 || defs[telem[h->rty]]->nv)
        die("serve: --tick %s must be (def %s ((d db) (ev E)) T ...) with E a sum and T a record (docs/jobs.md)", n, n);
    if (h->np == 3) { if (!is_cfg(h->pty[2])) die("serve: --tick %s: its third parameter must be a config record, with --config FILE", n); cf_bind(h->pty[2], n); }
    Def *E = defs[telem[h->pty[1]]], *R = defs[telem[h->rty]]; tk_db = tk_wait = tk_next = tk_notify = tk_log = -1;
    for (int i = 0; i < R->nf; i++) { const char *f = sym_name[R->fname[i]];
        if (R->fty[i] == T_DB) tk_db = i; else if (!strcmp(f, "wait") && R->fty[i] == T_INT) tk_wait = i;
        else if (!strcmp(f, "next") && tkind[R->fty[i]] == 3 && defs[telem[R->fty[i]]]->nv) tk_next = i;
        else if (!strcmp(f, "notify") && R->fty[i] == T_BYTES) tk_notify = i; /* topics to publish after the commit (docs/live.md) */
        else if (!strcmp(f, "log") && R->fty[i] == T_BYTES) tk_log = i;
        else die("serve: --tick %s: result record %s has field %s; the host reads only a db, (wait int), (next N) with N a sum, (notify bytes) and (log bytes)", n, sym_name[R->sym], f); }
    if (tk_db < 0 || tk_wait < 0 || tk_next < 0) die("serve: --tick %s: result record %s needs (db db), (wait int) and (next N)", n, sym_name[R->sym]);
    Def *N = defs[telem[R->fty[tk_next]]]; tk_tick_v = variant_named(E, "tick"); tk_done_v = variant_named(N, "done");
    if (tk_tick_v < 0 || E->vnf[tk_tick_v] != 1 || tkind[E->vfty[tk_tick_v][0]] != 3) die("serve: --tick %s: its event sum needs (tick (x I)) with an input record I", n);
    if (tk_done_v < 0 || N->vnf[tk_done_v]) die("serve: --tick %s: its next sum needs a variant (done)", n);
    in_bind_opt(&tk_in, defs[telem[E->vfty[tk_tick_v][0]]], 0);
    char who[300]; snprintf(who, sizeof who, "--tick %s", n); fl_endpoints(); fl_contracts(who, E, N, tk_done_v, tk_k, &tk_nk, &tk_in);
}
static void tk_finish(Flow *f, const char *why) {
    if (why) { tk_traps++; lg_host("level=error source=host msg=\"tick trapped\" tick=%s error=%s%s next_ms=1000", sym_name[tk_h->sym], why, hst_at()); tk_at = now_ms() + 1000; } /* this step committed nothing */
    else if (f->steps > 1) tk_at = 0; /* a run that made calls finished: more work may be due */
    fl_finish(f, 0, 0, 0);
}
/* run steps until the tick is done or parks on a call */
static void tk_advance(Flow *f) {
    fl_enter(f);
    for (;;) {
        if (f->steps++ >= fl_max) { tk_finish(f, "steps"); return; }
        i64 rs = txn(tk_h->code[0], tk_db, f->ev); if (!rs) { tk_finish(f, hst_why(hst_sig)); return; }
        if (tk_notify >= 0) lv_publish(FLD(rs, tk_notify));
        if (tk_log >= 0) lg_take(&lg_tq, FLD(rs, tk_log), "", 0, 0);
        i64 nx = FLD(rs, tk_next), tag = ((i64 *)nx)[1];
        if (tag == tk_done_v) { if (f->steps == 1) { i64 w = FLD(rs, tk_wait); tk_at = now_ms() + (w < 1 ? 1 : w > 3600000 ? 3600000 : w); } tk_finish(f, 0); return; }
        if (f->steps == 1) tk_again = 1; /* it found work: look for more at once */
        FlowK *k = 0; for (int j = 0; j < tk_nk; j++) if (tk_k[j].nxv == tag) k = &tk_k[j];
        if (hst_sync) { dbs_sync(hst_sync); hst_sync = 0; } /* the outbox: what this step committed is durable before its call leaves */
        f->k = k; f->nx = nx; int why; Endp *e = fl_target(k, ((i64 *)nx)[3], &why); fl_calls++;
        if (!e) { if (!fl_outcome(f, why, 0)) return; continue; }
        char m[16]; int tmo; Buf rq = { 0 }; fl_request(k, e, ((i64 *)nx)[3], m, &tmo, &rq);
        Out *o = out_get(e);
        if (!o) { free(rq.p); if (!fl_outcome(f, 1, 0)) return; continue; }
        f->o = o; fl_leave(f); out_start(o, f, &rq, m, tmo); return;
    }
}
/* start ticks that are due: called once per event-loop turn by the first worker */
static void tk_run(void) {
    for (int n = 0; n < tk_max && tk_live < tk_max && fl_nfree; n++) {
        double t = now_ms();
        if (t < tk_at) { if (t < tk_last + tk_poll) return; u64 s = __atomic_load_n(&dbs->seq, __ATOMIC_ACQUIRE); tk_last = t; if (s == tk_seen) return; }
        tk_seen = __atomic_load_n(&dbs->seq, __ATOMIC_ACQUIRE); tk_last = t; tk_runs++; tk_again = 0;
        Flow *f = xcalloc(1, sizeof *f); f->tick = 1; f->slot = fl_free[--fl_nfree]; fl_live[f->slot] = f; f->bump = (u64)arena_base + (u64)f->slot * fl_slice; fl_enter(f);
        i64 ev = sum_block(tk_tick_v, 1); ((i64 *)ev)[2] = mk_input_k(&tk_in, "", 0); f->ev = ev; fl_leave(f); tk_live++;
        tk_advance(f); if (!tk_again) return;
    }
}
static int tk_on(void) { return tk_h && dbs_w < tk_nw; }
static int tk_wait_ms(void) { if (!tk_on() || tk_live >= tk_max || !fl_nfree) return -1; /* a run finishing is an event of its own */ double t = now_ms(), m = tk_at < tk_last + tk_poll ? tk_at : tk_last + tk_poll; return m <= t ? 0 : (int)(m - t) + 1; }
#include "reload.c"
/* --health-port N: every connection to N gets one line, "ok pid P calls N" and, with a database, "commit C durable D
 * keys K", and is closed.  It is the host's operations port, separate from the program's, so the program's
 * protocol stays the program's: `curl --http0.9 -s localhost:N` reads it.  200-equivalent: this worker's event
 * loop runs and, with a database, it can pin the current version. */
static int hst_health = -1; static struct stat hst_st;
static int hst_health_head(char *b, int cap); static const char *hst_swap_state(void);
static void health(Conn *c) { /* kind 2: a connection to the health port; answered once its request (any bytes, or EOF) arrives */
    char b[4096]; while (recv(c->fd, b, sizeof b, 0) > 0) {}
    int n = hst_health_head(b, 1024); n += snprintf(b + n, 256, " worker %d calls %llu version %s", dbs_w, (unsigned long long)hst_calls, rl_hex);
    if (rl_on) n += snprintf(b + n, 128, " reloads %llu rejected %llu last-reload-ms %.3f%s", (unsigned long long)rl_reloads, (unsigned long long)rl_rejects, rl_last_ms, rl_bad ? " disk-rejected" : "");
    if (rl_on == 2) n += snprintf(b + n, 32, " swap %s", hst_swap_state()); /* ok: every worker runs this version; pending; rejected */
    if (lv_r) n += snprintf(b + n, 160, " live %llu subs %llu pushes %llu published %llu overruns %llu", (unsigned long long)lv_conns, (unsigned long long)lv_nsubs, (unsigned long long)lv_pushes, (unsigned long long)lv_pubs, (unsigned long long)lv_overruns);
    if (lm_n) n += snprintf(b + n, 64, " limited %llu", (unsigned long long)lm_refused);
    n += snprintf(b + n, 128, " traps %llu log-lines %llu log-dropped %llu", (unsigned long long)hst_traps, (unsigned long long)lg_lines, (unsigned long long)lg_dropped);
    if (tk_on()) n += snprintf(b + n, 128, " ticks %llu tick-traps %llu ticking %d", (unsigned long long)tk_runs, (unsigned long long)tk_traps, tk_live);
    if (hst_dbon || tk_h) { DbSnap v = dbs_snap(); i64 r = v.root; n += snprintf(b + n, 256, " commit %llu durable %llu keys %lld reruns %llu rebases %llu", (unsigned long long)v.seq, (unsigned long long)__atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE), (long long)db_count(r), (unsigned long long)dbs->reruns, (unsigned long long)dbs->rebases);
        if (dbs->full) n += snprintf(b + n, 64, " full %llu", (unsigned long long)dbs->full); /* commits refused for want of disk */ dbs_unpin();
        if (dbs_file) n += snprintf(b + n, 256, " file %llu disk %llu db-live %llu cleaned %llu punched %llu", (unsigned long long)dbs->end, (unsigned long long)(fstat(dbsf.fd, &hst_st) ? 0 : hst_st.st_blocks * 512), (unsigned long long)dbs->live, (unsigned long long)dbs->cleaned, (unsigned long long)dbs->punched); }
    if (memo_n && memo_budget) n += snprintf(b + n, 220, " cache-hits %llu cache-misses %llu cache-evicted %llu cache-bytes %llu cache-stale %llu cache-carried %llu", (unsigned long long)memo_hits, (unsigned long long)memo_misses, (unsigned long long)memo_evicted, (unsigned long long)memo_bytes, (unsigned long long)memo_stale, (unsigned long long)memo_moved);
    n += snprintf(b + n, 16, "\n"); if (send(c->fd, b, n, MSG_NOSIGNAL) < 0) {}
}
static int flush_out(Conn *c) { /* out, with each queued tail sent from its mapping at its place */
    for (;;) { size_t lim = c->ntl ? c->tl[0].at : c->nout;
        while (c->sent < lim) { ssize_t w = send(c->fd, c->out + c->sent, lim - c->sent, MSG_NOSIGNAL);
            if (w < 0) { if (errno == EAGAIN) return 1; return -1; } c->sent += w; }
        if (!c->ntl) break; Tail *t = &c->tl[0];
        while (t->n) { ssize_t w = send(c->fd, t->p, t->n, MSG_NOSIGNAL); if (w < 0) { if (errno == EAGAIN) return 1; return -1; } t->p += w; t->n -= w; }
        memmove(c->tl, c->tl + 1, --c->ntl * sizeof *c->tl); }
    c->nout = c->sent = 0; return 0;
}
static void spool_abort(struct Spool *s);
static Conn **ready; static int *rdead, nready;
static void rl_park_del(Conn *c);
static void hst_unlink(Conn *c);
static void conn_free(int ep, Conn *c) { hst_unlink(c); free(c->lh); if (c->lq.n) lg_conn(&c->lq); free(c->lq.p); rl_park_del(c); if (c->flow) c->flow->c = 0; spool_abort(c->sp); lv_forget(c); if (c->rdy) for (int i = 0; i < nready; i++) if (ready[i] == c) { ready[i] = ready[--nready]; rdead[i] = rdead[nready]; break; } /* the flow finishes its calls; its answer is dropped */ ev_del(ep, c->fd); close(c->fd); free(c->in); free(c->out); free(c->tl); free(c); }
/* connections to flush at the end of this loop turn: each at most once, so none is freed while still listed */
static Conn hst_hc; /* the health socket's marker */
static int cready; static int srv_ep; /* grows: a push can make every connection ready at once */
/* the answers to a turn's pipelined commits, in order: our own result stands (DONE), or the primary's rerun of it
 * (DONE with its output), or it reruns here the blocking way (CONFLICT: the primary could not run it).  Then the copy
 * catches up once, the answers are applied in order, and each connection goes on with its next message */
static void ready_add(Conn *c, int dead);
static void dn_collect(void) {
    int n = dn_np; dn_np = 0; u64 mx = 0; DnHdr h; static u64 seqs[DN_NP]; static int kind[DN_NP]; static Buf outs[DN_NP], encs[DN_NP]; static Conn *cs[DN_NP];
    for (int i = 0; i < n; i++) { cs[i] = dn_pq[i].c; Buf t = encs[i]; encs[i] = dn_pq[i].enc; dn_pq[i].enc = t; } /* run_conn below queues the next turn's commits */
    for (int i = 0; i < n; i++) { kind[i] = -1;
        if (dn_fd < 0 || dn_recv(dn_fd, &h, &dn_rb)) { if (dn_fd >= 0) { dn_close(dn_fd); dn_fd = -1; fprintf(stderr, "pure db: lost the primary %s\n", dn_paddr); } continue; }
        if (h.type == DN_DONE) { seqs[i] = h.a; kind[i] = h.b & 1; if (h.a > mx) mx = h.a; if (kind[i]) { outs[i].n = 0; bput(&outs[i], dn_rb.p, dn_rb.n); } }
        else if (h.type == DN_CONFLICT) kind[i] = 2;
        else { dn_close(dn_fd); dn_fd = -1; } }
    int waited = 1; if (mx && dn_linear) { if (mx > dn_floor) dn_floor = mx; } else if (mx) waited = !dn_wait(mx); /* linearizable: answers need not wait for the copy (dn_read_version) */
    for (int i = 0; i < n; i++) { Conn *c = cs[i]; c->dnwait = 0; hst_cur = c; hst_plain(); i64 rs = 0;
        if (kind[i] == 2) rs = guarded(mk_input(c->in, c->mlen)); /* dn_pipe is 0: the blocking path, which reruns or locks */
        else if (kind[i] >= 0 && waited) { const u8 *p = (u8 *)(kind[i] ? outs[i].p : encs[i].p), *e = p + (kind[i] ? outs[i].n : encs[i].n);
            if (dn_dec(&p, e, hst_h->rty, &rs, 0)) rs = 0; else FLD(rs, hst_o.db) = dbs->root; }
        if (!rs) trapped(c, 0); else apply_out(c, rs, &hst_o, c->mlen);
        hst_cur = 0; run_conn(c); ready_add(c, 0); }
}
static void ready_add(Conn *c, int dead) { if (c->rdy) { for (int i = nready - 1; i >= 0; i--) if (ready[i] == c) { rdead[i] |= dead; return; } }
    if (nready == cready) { cready = cready ? cready * 2 : 1024; ready = realloc(ready, cready * sizeof *ready); rdead = realloc(rdead, cready * sizeof *rdead); if (!ready || !rdead) die("oom"); }
    c->rdy = 1; ready[nready] = c; rdead[nready++] = dead; }
static void run_conn(Conn *c) { hst_sync = 0; hst_cur = c; process(c); hst_cur = 0; if (hst_sync > c->dneed) c->dneed = hst_sync; hst_sync = 0;
    if (!c->nin && c->nsub && c->capin) { free(c->in); c->in = 0; c->capin = 0; } } /* a long-lived connection holds no buffer while idle */ /* dneed: the commit its answers wait for */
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
static volatile sig_atomic_t hst_stop;
#include "hostops.c"
static void serve_loop(int ls) {
    int ep = ev_open(); srv_ep = cl_ep = ep; ev_add(ep, ls, OS_IN, 0); hst_tnow = now(); if (hst_health >= 0) ev_add(ep, hst_health, OS_IN, &hst_hc);
    OsEvent evs[256]; if (lv_r) ev_add(ep, lv_pipe[dbs_w][0], OS_IN, &lv_pc); rl_watch(ep);
    if (hst_dbon) { if (pipe(sy_pipe)) die("serve: pipe"); fcntl(sy_pipe[0], F_SETFL, O_NONBLOCK); ev_add(ep, sy_pipe[0], OS_IN, &hst_sc);
        sigset_t all, old; sigfillset(&all); pthread_sigmask(SIG_BLOCK, &all, &old); /* faults and signals stay with the event loop */
        pthread_t t; if (pthread_create(&t, 0, sy_main, 0)) die("serve: cannot start the sync thread"); pthread_sigmask(SIG_SETMASK, &old, 0); }
    for (;;) { hst_turn(ep); hst_round++;
        int tw = tk_wait_ms(), fw = fl_on || tk_h ? fl_wait_ms() : -1; if (lv_pending()) tw = 0; int rw = rl_wait_ms(); if (rw >= 0 && (tw < 0 || rw < tw)) tw = rw; int k = ev_wait_ms(ep, evs, 256, hst_wait_cap(tw < 0 ? fw : fw < 0 || tw < fw ? tw : fw)); hst_tnow = now(); if (k < 0) { if (errno == EINTR) continue; die("waiting for events"); }
        for (int i = 0; i < k; i++) {
            Conn *c = ev_ptr(&evs[i]);
            if (c == &lv_pc) { char b[256]; while (read(lv_pipe[dbs_w][0], b, sizeof b) > 0) {} continue; } /* topics were published: drained below */
            if (c == &rl_wc) continue; /* a file event: rl_turn below reads it */
            if (c == &hst_sc) { char b[256]; while (read(sy_pipe[0], b, sizeof b) > 0) {} continue; } /* a sync finished: the waiting answers are checked below */
            if (c == &hst_hc) { for (;;) { int fd = os_accept(hst_health); if (fd < 0) break; Conn *h = xcalloc(1, sizeof *h); h->kind = 2; h->fd = fd; ev_add(ep, fd, OS_IN, h); } continue; }
            if (!c) { if (hst_ls >= 0 && !hst_acc_off) hst_accept(ep, hst_ls); continue; }
            if (c->kind == 2) { health(c); ev_del(ep, c->fd); close(c->fd); free(c); continue; }
            if (c->kind == 1) { out_event((Out *)c, ev_bits(&evs[i])); continue; }
            if (ev_out(&evs[i])) { int r = flush_out(c); if (r < 0 || (r == 0 && c->close && !c->flow)) { conn_free(ep, c); continue; }
                if (r == 0) ev_mod(ep, c->fd, OS_IN, c); continue; }
            int dead = 0;
            for (;;) { if (c->capin - c->nin < 4096) { c->capin = c->capin ? c->capin * 2 : 8192; c->in = realloc(c->in, c->capin); }
                ssize_t r = recv(c->fd, c->in + c->nin, c->capin - c->nin, 0);
                if (r > 0) { size_t room = c->capin - c->nin; c->last = hst_tnow; if (!c->nin && !c->t0) c->t0 = now(); c->nin += r; if (c->sp) spool_drain(c); if (c->nin > hst_max_in) { dead = 1; break; }
                    if ((size_t)r < room) break; continue; } /* a short read drained the socket; level-triggered epoll reports any more (or EOF) next turn */ if (r == 0 || errno != EAGAIN) dead = 1; break; }
            if (c->nin > hst_max_in) c->close = 1; else run_conn(c);
            if (dead) ev_del(ep, c->fd); /* no more readiness reports while its answer may wait for a sync */
            ready_add(c, dead);
        }
        while (dn_np) dn_collect(); /* pipelined commits: every answer of the turn before anything else uses the connection to the primary */
        if (fl_on || tk_h) fl_timeouts();
        blob_sweep();
        if (tk_on() && !hst_draining) tk_run();
        if (lv_r) lv_run();
        rl_turn(); /* --reload: saved files become the code every later call runs */
        /* group commit: no response leaves before the commits it reports, or the versions it read, are durable */
        /* group commit: no answer leaves before the commits it reports, or the versions it read, are durable */
        u64 dur = hst_dbon ? __atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE) : 0, want = 0; int np = 0;
        /* no sync of ours in flight: sync here, as one loop turn did before (lowest latency for a lone request);
         * one in flight: leave the rest to the thread and go on serving */
        if (hst_dbon) { u64 mx = 0; for (int i = 0; i < nready; i++) if (ready[i]->dneed > mx) mx = ready[i]->dneed;
            if (mx > dur) { pthread_mutex_lock(&sy_m); int idle = sy_want <= sy_done; pthread_mutex_unlock(&sy_m);
                if (idle) { dbs_sync(mx); dur = __atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE); } } }
        hst_tnow = now(); /* answers leave now: the latency histogram's clock */
        for (int i = 0; i < nready; i++) { Conn *c = ready[i]; int dead = rdead[i];
            if (c->dneed > dur) { ready[np] = c; rdead[np++] = dead; if (c->dneed > want) want = c->dneed; continue; }
            c->dneed = 0; c->rdy = 0; if (c->lq.n) lg_conn(&c->lq); hst_answered(c); int r = flush_out(c);
            if (r < 0 || (r == 0 && ((c->close && !c->flow) || dead))) { conn_free(ep, c); continue; }
            if (r == 1) ev_mod(ep, c->fd, OS_OUT, c); else if (c->nsub && c->capout) { free(c->out); c->out = 0; c->capout = 0; }
        }
        nready = np;
        lg_turn();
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
    int dbh = hst_h->np >= 2 && hst_h->pty[0] == T_DB, np = hst_h->np;
    if (np == 2 + dbh && is_cfg(hst_h->pty[np - 1])) { cf_bind(hst_h->pty[np - 1], hname); np--; } /* the config record, last */
    if (np == 1 && tkind[hst_h->pty[0]] == 3 && defs[telem[hst_h->pty[0]]]->nv && tkind[hst_h->rty] == 3 && defs[telem[hst_h->rty]]->nv) fl_setup(hname, 0);
    else if (dbh && np == 2 && tkind[hst_h->pty[1]] == 3 && defs[telem[hst_h->pty[1]]]->nv && tkind[hst_h->rty] == 3 && !defs[telem[hst_h->rty]]->nv) fl_setup(hname, 1);
    else { if (np != 1 + dbh || tkind[hst_h->pty[dbh]] != 3 || tkind[hst_h->rty] != 3 || defs[telem[hst_h->pty[dbh]]]->nv)
            die("serve: %s must be (def %s ((x I)) O ...), (def %s ((d db) (x I)) O ...) over records I and O, or a flow step (def %s ((ev E)) N ...) over sums or (def %s ((d db) (ev E)) T ...), each optionally with a config record last (docs/architecture.md)", hname, hname, hname, hname, hname);
        in_bind(&hst_in, defs[telem[hst_h->pty[dbh]]]); out_bind(&hst_o, defs[telem[hst_h->rty]], dbh, hst_f != 0); }
    if (tname) { hst_t = defs[intern(tname, strlen(tname))]; int tdb = hst_t && hst_t->np == 2 && hst_t->pty[0] == T_DB;
        if (!hst_t || hst_t->kind != D_FN || hst_t->np != 1 + tdb || telem[hst_t->pty[tdb]] != hst_in.r->sym || tkind[hst_t->rty] != 3 || (tdb && !hst_dbon))
            die("serve: --trap %s must be (def %s ((x %s)) O ...)%s", tname, tname, sym_name[hst_in.r->sym], hst_dbon ? " or (def FN ((d db) (x I)) O ...)" : "");
        out_bind(&hst_to, defs[telem[hst_t->rty]], tdb, hst_f != 0); }
    if (hst_f && telem[hst_f->pty[0]] != hst_in.r->sym) die("serve: --frame %s must take the entry's input record %s", fname, sym_name[hst_in.r->sym]);
    struct sigaction sa = { 0 }; sa.sa_sigaction = hst_trap_sig; sa.sa_flags = SA_NODEFER | SA_SIGINFO; sigaction(SIGILL, &sa, 0); sigaction(SIGTRAP, &sa, 0); sigaction(SIGSEGV, &sa, 0);
}
static void hst_stop_sig(int sig) { (void)sig; hst_stop = 1; }
static const char *hst_push_name; /* --push FN */
static int serve(const char *hname, int port, int workers, const char *dbdir, const char *tname, const char *fname, int hport, const char *tick) {
    host_setup(hname, tname, fname); lv_setup(hst_push_name, workers); lg_setup(); lm_setup();
    if (tick) { if (!dbdir) die("serve: --tick needs --db DIR: its work is kept in the database"); tk_setup(tick); }
    arena_ctl[2] = rc_allowed(); /* a request's loops reclaim their garbage: its logs keep copies (db_lk) */
    if ((cf_n || cf_env) && !hst_cfr) die("serve: --config given, but no entry takes a config record");
    if ((hst_dbon || tick) && workers > DBS_MAXW) die("serve: at most %d workers", DBS_MAXW);
    if (dbdir && !hst_pidfile) { snprintf(hst_pidbuf, sizeof hst_pidbuf, "%s/serve.pid", dbdir); hst_pidfile = hst_pidbuf; }
    if (hst_takeover) { if (!hst_pidfile) die("serve: --takeover needs --db DIR or --pid-file FILE to find the running server"); hst_takeover_fork(); }
    signal(SIGPIPE, SIG_IGN);
    { struct sigaction st = { 0 }; st.sa_handler = hst_stop_sig; sigaction(SIGTERM, &st, 0); sigaction(SIGINT, &st, 0); if (rl_on == 2) { st.sa_handler = rl_hup_sig; sigaction(SIGHUP, &st, 0); } } /* no SA_RESTART: the wait returns EINTR */
    /* everything that can refuse the program happens before a running server is told to stop: compiling, the blob directory, endpoints */
    if (dbdir) mkdir(dbdir, 0755);
    blob_serving = 1; blob_dir_init(dbdir); fs_index(); if (fl_nend) fl_endpoints(); /* the blob directory beside the database; presign may name any endpoint */
    double tc; compile_all(0, &tc); pack_flush();
    /* PURE_PERFMAP=1: compile_def has named every function in /tmp/perf-PID.map (src/runtime.c) */
    memo_install(); /* (cached NAME F): NAME's production slot looks its arguments up first (src/memo.c) */
    hst_ops_setup(workers, port, hport); /* listening from here on: connections queue in the kernel while the database opens */
    if (hst_takeover) { hst_takeover_stop_old(); dbs_lock_tries = (hst_drain_ms + 60000) / 50; }
    if (hst_dbon || tick) {
        if (dn_paddr) { if (!dbdir) die("serve: --primary needs --db DIR for the local copy"); dn_open(dbdir); } else
        dbstore_open(dbdir, 1, 1, 0, 0); } /* before the fork: every worker maps the same heap, control block and file */
    if (dn_paddr) { dn_entry_add(hst_h); dn_entry_add(tk_h); dn_entry_add(hst_p); }
    if (dn_paddr) dn_follow_start();
    if (dn_paddr && hst_dbon) { dn_tables(); if (dn_fd >= 0) { dn_close(dn_fd); dn_fd = -1; } } /* each worker dials its own */
    else if (hst_dbon && tables_commit(0, 1, 1) < 0) die("serve: the database does not match the program's tables (docs/tables.md)");
    if (hst_dbon) db_serve_logged();
    rl_setup(); /* the app version, and --reload's view of the files (src/reload.c) */
    for (int w = 1; w < workers; w++) { pid_t p = fork(); if (p < 0) die("serve: fork"); if (p == 0) { dbs_w = w; break; } hst_pids[w] = p; }
    hst_forked(); if (dn_pids) dn_pids[dbs_w] = getpid(); /* each worker owns its arena copy and its own listening socket */
    hst_ops_forked();
    if (tk_on()) { int nw = workers < tk_nw ? workers : tk_nw; tk_last = now_ms() - tk_poll + (double)tk_poll * (dbs_w + 1) / nw; } /* spread the workers' polls over --tick-ms */
    fprintf(stderr, "pure serve: %s on :%d (pid %d), %d defs compiled in %.3f ms%s%s%s, version %s%s\n", hname, port, getpid(), nall, tc * 1e3, fl_on ? ", flow over contracts" : "", tk_on() ? ", ticking " : "", tk_on() ? tick : "", rl_hex, rl_on == 1 ? ", reloading on save" : rl_on == 2 ? ", swapping on SIGHUP" : "");
    if (!dbs_w) hst_ready();
    serve_loop(hst_ls); return 0;
}
