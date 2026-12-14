/* ---- logs and traps as values (docs/logging.md; #included by host.c)
 * Every output record (entry, trap, push, framer, --tick result) may have (log bytes): text the host appends to the
 * log (--log FILE, else stderr) once the call's answer is ready to leave, that is after the commit it reports is
 * durable; a line for work that was never acknowledged is never written.  "" writes nothing, so a program keeps quiet
 * for polled actions.  The host adds a newline when the text lacks one, and nothing else: the line is the program's.
 * --log-format FN names (def FN ((r R)) bytes ...), a formatter over a record the host fills by field name: (log bytes)
 * the call's text, (peer bytes) the client's address, (us int) microseconds from the message's first byte to its
 * answer being ready (durable commit included), (sent int) bytes answered, (now int) wall-clock ms, (worker int).
 * Only the host knows how long a call took, so it hands that to Pure instead of formatting anything itself.
 * At most --log-rate N lines a second per worker (default 1000, bursts of a second); the rest are counted (health
 * port: log-lines, log-dropped) and one line says how many, so an error storm cannot fill a disk.  Each loop turn's
 * lines go out in one write to an O_APPEND file, so lines from several workers never interleave. */
static int lg_fd = 2, lg_rate = 1000; static const char *lg_fn_name; static Def *lg_fn; static u64 lg_lines, lg_dropped, lg_drop_said, hst_traps;
static int lg_flog = -1, lg_fpeer = -1, lg_fus = -1, lg_fsent = -1, lg_fnow = -1, lg_fworker = -1; static double lg_tok, lg_tat;
static Buf lg_out, lg_tq; /* lg_out: this worker's lines, written once per loop turn; lg_tq: entries with no connection (ticks, the host's own) */
static void lg_open(const char *path) { lg_fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644); if (lg_fd < 0) die("serve: cannot open --log %s", path); }
#define LG_MAX 65536 /* one entry; a longer one is cut */
/* a pending entry: [u32 n][u32 peer n][f64 t0][u64 sent][n bytes][peer bytes] in the connection's queue */
static void lg_put(Buf *q, const u8 *s, size_t n, const char *peer, double t0, u64 sent) {
    if (n > LG_MAX) n = LG_MAX; u32 a = (u32)n, b = (u32)strlen(peer); bput(q, &a, 4); bput(q, &b, 4); bput(q, &t0, 8); bput(q, &sent, 8); bput(q, s, n); bput(q, peer, b);
}
static int lg_admit(void) { /* token bucket: lg_rate lines a second, bursts of one second */
    if (!lg_rate) return 1; double t = now(); lg_tok += (t - lg_tat) * lg_rate; lg_tat = t; if (lg_tok > lg_rate) lg_tok = lg_rate;
    if (lg_tok < 1) { lg_dropped++; return 0; } lg_tok -= 1; return 1;
}
static void lg_line(const u8 *s, size_t n) { if (!n) return; bput(&lg_out, s, n); if (s[n - 1] != '\n') bput(&lg_out, "\n", 1); lg_lines++; }
static int fl_call(void *code, i64 a, i64 *r);
static void hst_plain(void);
static void lg_emit(const u8 *s, size_t n, const char *peer, double t0, u64 sent, int force) {
    if (!n || (!lg_admit() && !force)) return;
    if (!lg_fn) { lg_line(s, n); return; }
    hst_plain(); Def *R = defs[telem[lg_fn->pty[0]]]; i64 r = arena_block(R->nf, 0), out; struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    if (lg_flog >= 0) FLD(r, lg_flog) = mkbytes((const char *)s, n); if (lg_fpeer >= 0) FLD(r, lg_fpeer) = mkbytes(peer, strlen(peer));
    if (lg_fus >= 0) FLD(r, lg_fus) = t0 > 0 ? (i64)((now() - t0) * 1e6) : 0; if (lg_fsent >= 0) FLD(r, lg_fsent) = (i64)sent;
    if (lg_fnow >= 0) FLD(r, lg_fnow) = (i64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000; if (lg_fworker >= 0) FLD(r, lg_fworker) = dbs_w;
    if (!fl_call(lg_fn->code[0], r, &out)) { lg_line(s, n); return; } /* a trap in the formatter: the call's own text, unformatted */
    lg_line((u8 *)out + 8, *(i64 *)out);
}
/* the queued entries of a connection whose answers are leaving (or that is closing) */
static void lg_conn(Buf *q) {
    for (size_t at = 0; at < q->n;) { u32 a, b; double t0; u64 sent; memcpy(&a, q->p + at, 4); memcpy(&b, q->p + at + 4, 4); memcpy(&t0, q->p + at + 8, 8); memcpy(&sent, q->p + at + 16, 8);
        char peer[64]; memcpy(peer, q->p + at + 24 + a, b < 63 ? b : 63); peer[b < 63 ? b : 63] = 0;
        lg_emit((u8 *)q->p + at + 24, a, peer, t0, sent, q == &lg_tq && !strncmp(q->p + at + 24, "level=warn source=host msg=\"log lines dropped\"", 47)); at += 24 + a + b; }
    q->n = 0;
}
/* a call's (log bytes), queued until its answer leaves; t0 the message's first byte (0: not a message) */
static void lg_take(Buf *q, i64 v, const char *peer, double t0, u64 sent) { if (*(i64 *)v) lg_put(q, (u8 *)v + 8, *(i64 *)v, peer, t0, sent); }
/* a line of the host's own (a trap nobody answered, a tick that trapped): logfmt, so it parses with the program's lines,
 * and queued like a tick's, so the --log formatter stamps it too (it may not run here: a call's arena may be live) */
static void lg_host(const char *fmt, ...) {
    char b[1024]; va_list ap; va_start(ap, fmt); int n = vsnprintf(b, sizeof b, fmt, ap); va_end(ap); if (n < 0) return; if (n >= (int)sizeof b) n = sizeof b - 1;
    lg_put(&lg_tq, (u8 *)b, n, "", 0, 0);
}
static void lg_turn(void) { /* once per loop turn, when no call is running: the entries without a connection, then the write */
    if (lg_dropped != lg_drop_said) { char b[160]; int n = snprintf(b, sizeof b, "level=warn source=host msg=\"log lines dropped\" dropped=%llu rate=%d", (unsigned long long)(lg_dropped - lg_drop_said), lg_rate); lg_drop_said = lg_dropped; lg_put(&lg_tq, (u8 *)b, n, "", 0, 0); }
    if (lg_tq.n) lg_conn(&lg_tq);
    if (!lg_out.n) return;
    for (size_t at = 0; at < lg_out.n;) { ssize_t w = write(lg_fd, lg_out.p + at, lg_out.n - at); if (w <= 0) { if (w < 0 && errno == EINTR) continue; break; } at += w; } /* a full disk drops lines, never the server */
    lg_out.n = 0;
}
static void lg_setup(void) { /* before the workers fork */
    lg_tok = lg_rate; lg_tat = now();
    if (!lg_fn_name) return; lg_fn = defs[intern(lg_fn_name, strlen(lg_fn_name))];
    if (!lg_fn || lg_fn->kind != D_FN || lg_fn->np != 1 || tkind[lg_fn->pty[0]] != 3 || defs[telem[lg_fn->pty[0]]]->nv || lg_fn->rty != T_BYTES) die("serve: --log-format %s must be (def %s ((r R)) bytes ...) over a record R (docs/logging.md)", lg_fn_name, lg_fn_name);
    Def *R = defs[telem[lg_fn->pty[0]]];
    for (int i = 0; i < R->nf; i++) { if (bind_field(R, i, "log", T_BYTES, "bytes")) lg_flog = i; else if (bind_field(R, i, "peer", T_BYTES, "bytes")) lg_fpeer = i;
        else if (bind_field(R, i, "us", T_INT, "int")) lg_fus = i; else if (bind_field(R, i, "sent", T_INT, "int")) lg_fsent = i;
        else if (bind_field(R, i, "now", T_INT, "int")) lg_fnow = i; else if (bind_field(R, i, "worker", T_INT, "int")) lg_fworker = i;
        else die("serve: --log-format %s: record %s has field %s; the host fills only log, peer, us, sent, now and worker", lg_fn_name, sym_name[R->sym], sym_name[R->fname[i]]); }
}
/* why a call trapped, for the trap's (error bytes): arena (out of arena: a resource limit), fault (a memory fault),
 * database (a commit's outcome is unknown, or the copy could not catch up), steps (a flow over --max-steps) */
static const char *hst_why(int sig) { return sig == SIGILL || sig == SIGTRAP ? "arena" : sig == SIGSEGV || sig == SIGBUS ? "fault" : sig == -1 ? "database" : sig == -2 ? "steps" : "signal"; }
/* the peer's address as text: a v4 address (v4-mapped v6 included) dotted, a v6 one as inet_ntop writes it */
static void hst_peer(int fd, char *o, size_t n) {
    struct sockaddr_storage a; socklen_t l = sizeof a; o[0] = 0; if (getpeername(fd, (struct sockaddr *)&a, &l)) return;
    if (a.ss_family == AF_INET) inet_ntop(AF_INET, &((struct sockaddr_in *)&a)->sin_addr, o, n);
    else if (a.ss_family == AF_INET6) { struct in6_addr *p = &((struct sockaddr_in6 *)&a)->sin6_addr;
        if (IN6_IS_ADDR_V4MAPPED(p)) inet_ntop(AF_INET, p->s6_addr + 12, o, n); else inet_ntop(AF_INET6, p, o, n); }
}
