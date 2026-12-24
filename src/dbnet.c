/* ------------------------------------------------------------ the database over the network (docs/db-server.md)
 * `pure db serve --db DIR` runs one database as a server: the single writer, the primary.  `pure db replica --db
 * DIR --follow HOST:PORT` keeps a copy of it, and `pure serve ... --db DIR --primary HOST:PORT` runs an application
 * on a copy of its own.  `#include`d by src/host.c (it shares the host's trap and round counter).
 *
 * Handlers stay pure functions of (db, input) because every reader runs on a local copy: a replica is the same
 * dbstore (src/dbstore.c) as a single-node database, and it changes only by replaying the primary's TXN records in
 * order, through the same commit path, so it holds exactly the primary's versions, under the same sequence numbers,
 * with identical TXN payloads.  An application worker runs its handler on its replica's newest version with no
 * network round trip for reads.  A handler that wrote ships its commit to the primary: the snapshot's sequence
 * number, the read log (the key intervals the handler observed, the same log the single-node server rebases with)
 * and the write set.  The primary checks the commits since that snapshot against the read log under its commit
 * lock: if none wrote a key the handler observed, the handler computes the same result on the current version, so
 * its write set is applied there and committed (serializable); otherwise the answer is CONFLICT and the worker
 * reruns the handler on a newer local version.  Purity is what makes the rerun free of side effects.
 *
 * Nothing leaves the primary before it is durable: commits are answered after the group fdatasync that covers
 * them, and replicas are only sent records up to the durable sequence number, so a replica never holds a version a
 * crash of the primary could take back.  A worker answers a request that committed only once its replica has
 * replayed that commit (read your writes), and by default every loop turn first asks the primary for its durable
 * sequence number and waits for the replica to reach it (linearizable reads: a request sees every commit
 * acknowledged before it arrived); `--stale-reads` skips that round trip.
 *
 * The wire format is frames: a 24-byte header [len u32][type u8][pad][a u64][b u64] and len payload bytes (a
 * multiple of 8).  The server opens with CHAL (32 random bytes); the client answers AUTH with HMAC-SHA256 under the
 * shared --key, and the server checks it unless it has no key (then it listens on loopback only).  Keys and values
 * travel in the TXN payload layout ([len][bytes] padded to 8, a value of length -1 is a deletion).
 *
 * Hot keys.  Optimistic commits starve the slowest copy when every transaction writes one key (a counter): its
 * snapshot is always a little older, so it always loses.  A worker whose commit conflicted twice asks for the
 * commit lock (LOCK): the primary answers with its current commit once no other connection holds it, and holds
 * every other connection's commits until the holder commits, unlocks, disconnects or takes longer than 100 ms.  The
 * holder reruns on its copy at that commit, which nothing can overtake, so its commit validates at once. */
#include <poll.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
enum { DN_CHAL = 1, DN_AUTH, DN_OK, DN_ERR, DN_COMMIT, DN_DONE, DN_CONFLICT, DN_SEQ, DN_SUB, DN_REC, DN_SNAP, DN_KV, DN_SNAPEND, DN_BEHIND, DN_LOCK, DN_LOCKED, DN_UNLOCK, DN_CODE, DN_HB, DN_ACK, DN_VOTE, DN_VOTED };
typedef struct { u32 len; u8 type, pad[3]; u64 a, b; } DnHdr;
#define DN_VER 1
#define DN_MAXF (256u << 20)
#define DN_RING (1 << 16)
static u8 dn_key[256]; static int dn_keyn, dn_haskey; static volatile sig_atomic_t dn_stop;
static const char *dn_paddr, *dn_faddr; static int dn_linear = 1; static u64 hst_round, dn_rv_round = ~0ULL;
static char **dn_argv; /* the command line, for the re-exec after a resync */
/* a cluster (pure db serve --cluster A,B,C --self B): the state that elections need, kept in DIR/cluster */
static char *dn_cl[16]; static int dn_ncl, dn_self = -1, dn_syncn; static double dn_fail_s = 2.0, dn_heard, dn_lease, dn_jit;
static u64 dn_term, dn_voted, dn_cp, dn_tstart; static u64 dn_tl[64][2]; static int dn_ntl; static int dn_conn_ms = 3000; static u64 dn_ok_b;
static pid_t *dn_pids; /* the server's workers, which a follower that fell behind stops (shared, written after the fork) */
static int dn_stale(void) { return dn_pids && dn_pids[DBS_MAXW]; } /* the follower saw a migration move one of this program's tables */
static void dn_stop_all(void) { for (int i = 0; dn_pids && i < DBS_MAXW; i++) if (dn_pids[i] > 0) kill(dn_pids[i], SIGTERM); }
static void dn_load_key(const char *path) { size_t n; char *s = read_file(path, &n); while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ')) n--;
    if (!n || n > sizeof dn_key) die("db: --key %s must hold 1 to 256 bytes", path); memcpy(dn_key, s, n); dn_keyn = (int)n; dn_haskey = 1; free(s); }
/* DIR/cluster: "term voted" then one "term first-seq" line per term this copy's history went through (a timeline) */
static void dn_cl_save(void) {
    char p[4200], q[4200]; dbs_path(p, sizeof p, "cluster.new"); dbs_path(q, sizeof q, "cluster"); FILE *f = fopen(p, "w"); if (!f) die("db: cannot write %s", p);
    fprintf(f, "%llu %llu\n", (unsigned long long)dn_term, (unsigned long long)dn_voted); for (int i = 0; i < dn_ntl; i++) fprintf(f, "%llu %llu\n", (unsigned long long)dn_tl[i][0], (unsigned long long)dn_tl[i][1]);
    if (fflush(f) || fsync(fileno(f))) die("db: cannot write %s", p); fclose(f); if (rename(p, q)) die("db: cannot write %s", q); /* a vote is a promise: on disk before it is given */
}
static void dn_cl_load(void) {
    char p[4200]; dbs_path(p, sizeof p, "cluster"); FILE *f = fopen(p, "r"); if (!f) return; unsigned long long a, b;
    if (fscanf(f, "%llu %llu", &a, &b) == 2) { dn_term = a; dn_voted = b; } while (dn_ntl < 64 && fscanf(f, "%llu %llu", &a, &b) == 2) { dn_tl[dn_ntl][0] = a; dn_tl[dn_ntl][1] = b; dn_ntl++; } fclose(f);
}
static u64 dn_last_term(void) { u64 t = 0; for (int i = 0; i < dn_ntl; i++) if (dn_tl[i][1] <= dbs->seq && dn_tl[i][0] > t) t = dn_tl[i][0]; return t; } /* the term that wrote this copy's last record */
static void dn_cl_drop_up(void); static void dn_cl_term(u64 t) { if (t > dn_term) { dn_term = t; dn_voted = 0; dn_cl_save(); dn_cl_drop_up(); } } /* a newer term: whatever this member followed is not its primary any more */
static void dn_cl_adopt(u64 t, const u8 *p, u32 n) { /* the primary's term and timeline, from its SUB answer */
    int k = (int)(n / 16); if (k > 64) k = 64; int ch = k != dn_ntl || memcmp(dn_tl, p, 16 * k); if (ch) { memcpy(dn_tl, p, 16 * k); dn_ntl = k; }
    if (t > dn_term) { dn_term = t; dn_voted = 0; ch = 1; } if (ch) dn_cl_save();
}
/* every database socket goes through these: TLS (src/foreign_tls.c, AWS-LC) when --tls-cert/--tls-ca turned it on */
#define DN_MAXFD 65536
static void *dn_ssl[DN_MAXFD]; static int dn_wantrd;
static ssize_t dn_io(int fd, void *p, size_t n, int wr) { if (fd < DN_MAXFD && dn_ssl[fd]) { dn_wantrd = 0; return dbtls_io(dn_ssl[fd], p, n > (1u << 30) ? 1 << 30 : (int)n, wr, &dn_wantrd); } return wr ? write(fd, p, n) : read(fd, p, n); }
static void dn_close(int fd) { if (fd < 0) return; if (fd < DN_MAXFD && dn_ssl[fd]) { dbtls_free(dn_ssl[fd]); dn_ssl[fd] = 0; } close(fd); } /* no close_notify: a forked copy-writer may own the session */
static int dn_pending(int fd) { return fd >= 0 && fd < DN_MAXFD && dn_ssl[fd] && dbtls_pending(dn_ssl[fd]); }
static int dn_gone(int fd) { char b; ssize_t r = recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT); return r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR); } /* closed by the peer while idle */
static int dn_wall(int fd, const void *p, size_t n) { const u8 *q = p; while (n) { ssize_t w = dn_io(fd, (void *)q, n, 1); if (w < 0 && errno == EINTR) continue; if (w <= 0) return -1; q += w; n -= w; } return 0; }
static int dn_rall(int fd, void *p, size_t n) { u8 *q = p; while (n) { ssize_t r = dn_io(fd, q, n, 0); if (r < 0 && errno == EINTR && !dn_stop) continue; if (r <= 0) return -1; q += r; n -= r; } return 0; }
static void dn_hdr(Buf *b, int type, u64 a, u64 c, u32 n) { DnHdr h = { n, (u8)type, { 0 }, a, c }; bput(b, &h, sizeof h); }
static void dn_pad(Buf *b) { while (b->n & 7) bput(b, "", 1); }
static int dn_send(int fd, int type, u64 a, u64 c, const void *p, u32 n) { static Buf b; b.n = 0; dn_hdr(&b, type, a, c, n); if (n) bput(&b, p, n); return dn_wall(fd, b.p, b.n); }
static int dn_recv(int fd, DnHdr *h, Buf *b) { if (dn_rall(fd, h, sizeof *h) || h->len > DN_MAXF) return -1; b->n = 0; bgrow(b, h->len + 8); if (h->len && dn_rall(fd, b->p, h->len)) return -1; b->n = h->len; return 0; }
static int dn_eq(const u8 *a, const u8 *b, int n) { u8 d = 0; for (int i = 0; i < n; i++) d |= a[i] ^ b[i]; return !d; }
/* TXN-layout ops [len][key] then [len][value] or -1, each padded to 8: well formed from p to e */
static int dn_ops_ok(const u8 *p, const u8 *e) {
    while (p < e) { if (e - p < 16) return 0; i64 kl = *(i64 *)p; if (kl < 0 || (u64)kl > (u64)(e - p) - 16) return 0; p += (8 + kl + 7) & ~7UL;
        if (e - p < 8) return 0; i64 vl = *(i64 *)p; if (vl < -1 || (vl >= 0 && (u64)vl > (u64)(e - p) - 8)) return 0; p += vl < 0 ? 8 : (8 + vl + 7) & ~7UL; }
    return p == e;
}
static const u8 *dn_op(const u8 *p, i64 *k, i64 *v) { *k = (i64)p; p += (8 + *(i64 *)p + 7) & ~7UL; i64 vl = *(i64 *)p; *v = vl < 0 ? 0 : (i64)p; return p + (vl < 0 ? 8 : (8 + vl + 7) & ~7UL); }
/* ops applied to root in the arena: keys and values are copied there first, because db_keep copies only arena blocks
 * into the counted heap (anything else is taken for an immutable literal and shared uncounted) */
static i64 dn_apply_ops(i64 x, const u8 *p, const u8 *e, DbWs *w) {
    w->n = 0;
    while (p < e) { i64 k, v; p = dn_op(p, &k, &v); i64 *kc = db_alloc(8 + *(i64 *)k); memcpy(kc, (void *)k, 8 + *(i64 *)k); i64 vc = 0;
        if (v) { i64 *q = db_alloc(8 + *(i64 *)v); memcpy(q, (void *)v, 8 + *(i64 *)v); vc = (i64)q; }
        x = vc ? db_put(x, (i64)kc, vc) : db_del(x, (i64)kc); dbs_ws_v(w, (i64)kc, vc); }
    return x;
}
/* ---- where the TXN record of commit s is: a ring filled as commits happen, else a walk from the older
 * superblock's checkpoint, whose log recovery keeps whole (docs/db.md, Segments); NULL once it is gone */
static u64 dn_ring[DN_RING], dn_rgen = ~0ULL;
static void dn_note(u64 s) { if (dbs->gen != dn_rgen) { memset(dn_ring, 0, sizeof dn_ring); dn_rgen = dbs->gen; } dn_ring[s & (DN_RING - 1)] = dbs->roff[s & 1023]; }
static DbRec *dn_find(u64 s) {
    if (dbs->gen != dn_rgen) { memset(dn_ring, 0, sizeof dn_ring); dn_rgen = dbs->gen; }
    u64 o = dn_ring[s & (DN_RING - 1)]; DbRec *r;
    if (o && (r = dbs_rec(o, dbs->end, NULL)) && r->seq == s && r->kind == REC_TXN) return r;
    u64 from = dbs->end; for (int i = 0; i < 2; i++) { DbSuper *b = (DbSuper *)(dbsf.map + 1024 + 64 * i);
        if (b->magic == DBS_SUPM && heq(hbytes((u8 *)b + 16, sizeof *b - 16), b->hash) && b->ckpt < from) from = b->ckpt; }
    if (from == dbs->end) from = DBS_HDR;
    for (u64 off = from; (r = dbs_rec(off, dbs->end, NULL)); off += sizeof *r + r->len) {
        if (r->kind != REC_TXN) continue; dn_ring[r->seq & (DN_RING - 1)] = off; if (r->seq == s) return r; if (r->seq > s) break; }
    return NULL;
}
static H dn_rec_hash(DbRec *r) { return hbytes((u8 *)(r + 1), r->len - r->pad); }
/* ---- transactions the primary can run itself.  `pure db serve --app FILES` loads the application's code; when its
 * fingerprint (the files' version, the --config files' bytes, the --key material) equals a worker's, the worker's
 * commits carry the entry's name and its input record, and a commit that conflicts is rerun on the primary under its
 * lock, as the single-node server reruns, instead of going back to the worker: a hot key (a counter, a table's id
 * sequence) then costs one round trip and joins the group commit.  The answer carries the rerun's output record,
 * which is what the worker would compute on the version the primary ran it on, because the entry is a pure function
 * of (db, input, config) and both sides run the same code with the same config and keys. */
static H rl_live; /* src/reload.c: the live app version */
static H *rl_dfh; static char **rl_dtxt; static size_t *rl_dlen; static u8 *rl_bnd; static char rl_err[480]; static u64 rl_parsed; static int rl_apply(int *nchanged, int *nremoved, int *nrebuilt);
static H dn_fp; static int dn_fp_ok, dn_app; static H dn_fp_srv; /* ours; whether the server's (from the handshake) is ours */
static H dn_fingerprint(H files) {
    Buf b = { 0 }; bput(&b, &files, sizeof files);
    for (int i = 0; i < cf_n; i++) { size_t n; char *t = read_file(cf_files[i], &n); H h = hbytes(t, n); free(t); bput(&b, &h, sizeof h); }
    for (int i = 0; i < mac_nkeys; i++) { bput(&b, mac_keys[i].name, strlen(mac_keys[i].name) + 1); bput(&b, &mac_keys[i].n, sizeof mac_keys[i].n); bput(&b, mac_keys[i].key, mac_keys[i].n); }
    H h = hbytes(b.p, b.n); free(b.p); return h;
}
/* a value of type t as words: int and float as one, bytes as [len][bytes] padded to 8, an array as [n] and its
 * elements, a record as its fields, a sum as [tag] and its variant's fields, a db as 0 */
static int dn_enc(Buf *b, i64 v, int t, int depth) {
    if (depth > 64) return -1; int k = tkind[t]; i64 z = 0;
    if (k == 0) { bput(b, &v, 8); return 0; } if (k == 4) { bput(b, &z, 8); return 0; }
    if (k == 1) { bput(b, (void *)v, 8 + *(i64 *)v); dn_pad(b); return 0; }
    i64 *w = (i64 *)v;
    if (k == 2) { bput(b, w, 8); for (i64 i = 0; i < w[0]; i++) if (dn_enc(b, w[1 + i], telem[t], depth + 1)) return -1; return 0; }
    Def *r = defs[telem[t]];
    if (r->nv) { i64 tag = w[1]; bput(b, &tag, 8); for (int i = 0; i < r->vnf[tag]; i++) if (dn_enc(b, w[2 + i], r->vfty[tag][i], depth + 1)) return -1; return 0; }
    for (int i = 0; i < r->nf; i++) if (dn_enc(b, w[1 + i], r->fty[i], depth + 1)) return -1;
    return 0;
}
static int dn_dec(const u8 **p, const u8 *e, int t, i64 *out, int depth) { /* into the arena; -1 if malformed */
    if (depth > 64 || e - *p < 8) return -1; int k = tkind[t]; i64 x = *(i64 *)*p;
    if (k == 0 || k == 4) { *out = k ? 0 : x; *p += 8; return 0; }
    if (k == 1) { if (x < 0 || (u64)x > (u64)(e - *p) - 8) return -1; i64 *q = db_alloc(8 + ((x + 7) & ~7)); memcpy(q, *p, 8 + ((x + 7) & ~7)); *p += 8 + ((x + 7) & ~7); *out = (i64)q; return 0; }
    *p += 8;
    if (k == 2) { if (x < 0 || (u64)x > (u64)(e - *p) / 8 + 1) return -1; i64 *q = db_alloc(8 + 8 * x); q[0] = x; for (i64 i = 0; i < x; i++) if (dn_dec(p, e, telem[t], &q[1 + i], depth + 1)) return -1; *out = (i64)q; return 0; }
    Def *r = defs[telem[t]];
    if (r->nv) { if (x < 0 || x >= r->nv) return -1; i64 *q = db_alloc(16 + 8 * r->vnf[x]); q[0] = 1 + r->vnf[x]; q[1] = x;
        for (int i = 0; i < r->vnf[x]; i++) if (dn_dec(p, e, r->vfty[x][i], &q[2 + i], depth + 1)) return -1; *out = (i64)q; return 0; }
    *p -= 8; i64 *q = db_alloc(8 + 8 * r->nf); q[0] = r->nf; for (int i = 0; i < r->nf; i++) if (dn_dec(p, e, r->fty[i], &q[1 + i], depth + 1)) return -1;
    *out = (i64)q; return 0;
}
/* an entry the primary can rerun: (def E ((d db) (x I) [config]) O ...) with O a record holding one db field */
static int dn_dbfield(Def *d) {
    if (!d || d->kind != D_FN || d->np < 2 || d->np > 3 || d->pty[0] != T_DB || tkind[d->rty] != 3) return -1; Def *r = defs[telem[d->rty]]; if (r->nv) return -1;
    int f = -1; for (int i = 0; i < r->nf; i++) if (r->fty[i] == T_DB) { if (f >= 0) return -1; f = i; } return f;
}
static Def *dn_ents[8]; static int dn_nents;
static void dn_entry_add(Def *d) { if (d && dn_nents < 8 && dn_dbfield(d) >= 0) dn_ents[dn_nents++] = d; }
static Def *dn_entry(void *code) { for (int i = 0; i < dn_nents; i++) if (dn_ents[i]->code[0] == code) return dn_ents[i]; return NULL; }
/* ---- the client side: one blocking connection, the handshake */
/* a cluster member that --bind names an address dials the others from it too, so firewall rules (and partitions) can name members by address */
static struct sockaddr_in dn_src; static int dn_src_on;
static void dn_src_bind(int fd, int fam) { if (dn_src_on && fam == AF_INET && bind(fd, (struct sockaddr *)&dn_src, sizeof dn_src)) {} }
static int dn_dial1(const char *addr, char *err, size_t en) {
    char host[256]; const char *c = strrchr(addr, ':'); if (!c || c == addr || c - addr >= 255) { snprintf(err, en, "%s: expected HOST:PORT", addr); return -1; }
    memcpy(host, addr, c - addr); host[c - addr] = 0;
    struct addrinfo hi = { 0 }, *ai; hi.ai_family = AF_UNSPEC; hi.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, c + 1, &hi, &ai)) { snprintf(err, en, "%s: cannot resolve %s", addr, host); return -1; }
    int fd = -1, e = 0; for (struct addrinfo *p = ai; p && fd < 0; p = p->ai_next) { fd = socket(p->ai_family, p->ai_socktype, 0); if (fd < 0) continue; os_nonblock(fd); if (dn_self >= 0) dn_src_bind(fd, p->ai_family);
        if (connect(fd, p->ai_addr, p->ai_addrlen) && errno != EINPROGRESS) { e = errno; close(fd); fd = -1; continue; }
        struct pollfd pf = { fd, POLLOUT, 0 }; int so = 0; socklen_t sl = sizeof so; /* a host that is down answers nothing: give up after dn_conn_ms */
        if (poll(&pf, 1, dn_conn_ms) != 1 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &so, &sl) || so) { e = so ? so : ETIMEDOUT; close(fd); fd = -1; continue; }
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK); }
    freeaddrinfo(ai); if (fd < 0) { snprintf(err, en, "%s: %s", addr, strerror(e)); return -1; }
    int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one); os_nosigpipe(fd);
    struct timeval tv = { dn_conn_ms >= 3000 ? 10 : 1, 0 }; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv); /* a peer speaking the other mode (TLS or not) waits forever otherwise */
    if (fd >= DN_MAXFD) { close(fd); snprintf(err, en, "%s: too many descriptors", addr); return -1; }
    if (dbtls_on_client() && !(dn_ssl[fd] = dbtls_connect(fd, host, err, en))) { char t[300]; snprintf(t, sizeof t, "%s", err); snprintf(err, en, "%s: %s", addr, t); close(fd); return -1; }
    DnHdr h; Buf b = { 0 }; u8 mac[32];
    if (dn_recv(fd, &h, &b) || h.type != DN_CHAL || b.n != 32) { snprintf(err, en, "%s: not a pure database server%s", addr, dbtls_on_client() ? "" : " (one with --tls-cert wants --db-ca / --tls-ca here)"); goto bad; }
    hmac256(dn_key, dn_keyn, b.p, 32, mac);
    if (dn_send(fd, DN_AUTH, DN_VER, 0, mac, 32) || dn_recv(fd, &h, &b)) { snprintf(err, en, "%s: connection lost in the handshake", addr); goto bad; }
    if (h.type != DN_OK) { snprintf(err, en, "%s: %.*s", addr, h.type == DN_ERR ? (int)strnlen(b.p, b.n) : 7, h.type == DN_ERR ? b.p : "refused"); goto bad; }
    tv.tv_sec = 0; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    if (b.n == 16) memcpy(&dn_fp_srv, b.p, 16); else dn_fp_srv = (H){ 0, 0 }; dn_ok_b = h.b; /* b: term << 1 | 1 on a primary */
    free(b.p); return fd;
bad: free(b.p); dn_close(fd); return -1;
}
/* HOST:PORT, or a cluster's list A,B,C: then the member that says it is the primary, the newest term if two do */
static int dn_dial(const char *addr, char *err, size_t en) {
    if (!strchr(addr, ',')) return dn_dial1(addr, err, en);
    char l[1024], e1[600]; snprintf(l, sizeof l, "%s", addr); int best = -1; u64 bb = 0; H bfp = { 0, 0 }; int sv = dn_conn_ms; if (dn_conn_ms > 500) dn_conn_ms = 500;
    for (char *t = strtok(l, ","); t; t = strtok(0, ",")) { if (dn_self >= 0 && !strcmp(t, dn_cl[dn_self])) continue; int fd = dn_dial1(t, e1, sizeof e1); if (fd < 0) continue;
        if (!(dn_ok_b & 1) || (best >= 0 && dn_ok_b <= bb)) { dn_close(fd); continue; } if (best >= 0) dn_close(best); best = fd; bb = dn_ok_b; bfp = dn_fp_srv; }
    dn_conn_ms = sv; if (best < 0) { snprintf(err, en, "no primary among %s", addr); return -1; } dn_fp_srv = bfp; dn_ok_b = bb; return best;
}
/* ---- a replica's start: a copy of the whole database (SNAP), then the log from its sequence number (SUB) */
static void dn_bootstrap(const char *addr, const char *dir) {
    char err[600], p[4200], q[4200]; int fd = dn_dial(addr, err, sizeof err); if (fd < 0) die("db: %s", err);
    double t0 = now(); if (dn_send(fd, DN_SNAP, 0, 0, 0, 0)) die("db: %s: connection lost", addr);
    Buf *fr = 0; int nfr = 0; i64 *kv = 0; u64 n = 0, cap = 0, bytes = 0; BkState st = { 0, { 0, 0 } }; DnHdr h;
    for (;;) { fr = realloc(fr, (nfr + 1) * sizeof *fr); fr[nfr] = (Buf){ 0 }; Buf *b = &fr[nfr++];
        if (dn_recv(fd, &h, b)) die("db: %s: the copy broke off after %llu keys", addr, (unsigned long long)n);
        if (h.type == DN_ERR) die("db: %s: %.*s", addr, (int)strnlen(b->p, b->n), b->p);
        if (h.type == DN_SNAPEND) break;
        if (h.type != DN_KV || !dn_ops_ok((u8 *)b->p, (u8 *)b->p + b->n)) die("db: %s: a malformed copy", addr); bytes += b->n;
        for (const u8 *o = (u8 *)b->p, *e = o + b->n; o < e;) { i64 k, v; o = dn_op(o, &k, &v); if (!v) die("db: %s: a deletion in a copy", addr);
            if (n == cap) { cap = cap ? 2 * cap : 1 << 16; kv = realloc(kv, 16 * cap); } kv[2 * n] = k; kv[2 * n + 1] = v; n++; bk_stb(&st, k, v, 1); } }
    if (h.len != sizeof st || h.b != n || st.count != n || !heq(st.sum, ((BkState *)fr[nfr - 1].p)->sum)) die("db: %s: the copy does not match its state sum", addr);
    dn_close(fd); arena_reset(); snprintf(p, sizeof p, "%s/boot", dir); snprintf(q, sizeof q, "%s/boot/data", dir); mkdir(dir, 0755); unlink(q); rmdir(p);
    dbs_build(p, h.a, kv, n); arena_reset(); char d[4200]; snprintf(d, sizeof d, "%s/data", dir); if (rename(q, d)) die("db: cannot move %s to %s", q, d); rmdir(p);
    { int dfd = open(dir, O_RDONLY); if (dfd >= 0) { fsync(dfd); close(dfd); } }
    fprintf(stderr, "pure db: copied %llu keys (%.1f MB) at commit %llu from %s in %.2f s\n", (unsigned long long)n, bytes / 1048576.0, (unsigned long long)h.a, addr, now() - t0);
    for (int i = 0; i < nfr; i++) free(fr[i].p); free(fr); free(kv);
}
/* subscribe from the local commit: the fd (records follow), -2 if the upstream's log no longer reaches back that far */
static int dn_subscribe(const char *addr, char *err, size_t en) {
    int fd = dn_dial(addr, err, en); if (fd < 0) return -1;
    DbRec *r = dbs->seq ? dn_find(dbs->seq) : NULL; H x = r ? dn_rec_hash(r) : (H){ 0, 0 }; DnHdr h; Buf b = { 0 };
    if (dn_send(fd, DN_SUB, dbs->seq, dn_ncl ? dn_term << 1 | 1 : 0, &x, r ? 16 : 0) || dn_recv(fd, &h, &b)) { snprintf(err, en, "%s: connection lost", addr); dn_close(fd); free(b.p); return -1; }
    if (h.type == DN_OK) { if (dn_ncl) dn_cl_adopt(h.b, (u8 *)b.p, (u32)b.n); free(b.p); return fd; } /* a member: it acknowledges what it holds (DN_ACK) */
    if (dn_ncl && h.type == DN_ERR && strstr(b.p, "another one")) { snprintf(err, en, "%s: %.*s", addr, (int)strnlen(b.p, b.n), b.p); dn_close(fd); free(b.p); return -2; } /* history this copy has and the primary has not: never acknowledged, copied afresh */
    if (h.type == DN_BEHIND) { snprintf(err, en, "%s keeps commits from %llu on; this copy is at %llu", addr, (unsigned long long)h.a, (unsigned long long)dbs->seq); }
    else snprintf(err, en, "%s: %.*s", addr, h.type == DN_ERR ? (int)strnlen(b.p, b.n) : 7, h.type == DN_ERR ? b.p : "refused");
    dn_close(fd); free(b.p); return h.type == DN_BEHIND ? -2 : -1;
}
/* the local copy is too old to follow: keep it aside and start again, which copies the database afresh */
static void dn_resync(const char *dir, const char *why) {
    char a[4200], b[4300]; snprintf(a, sizeof a, "%s/data", dir); snprintf(b, sizeof b, "%s/data.stale", dir);
    fprintf(stderr, "pure db: %s; moving %s aside and copying the database again\n", why, a);
    if (rename(a, b)) die("db: cannot move %s aside", a); char exe[4096]; if (os_self_exe(exe, sizeof exe)) die("db: cannot find this executable");
    for (int fd = 3; fd < 65536; fd++) fcntl(fd, F_SETFD, FD_CLOEXEC); /* the listening socket, the database's lock, the members' connections: the new image opens its own */
    execv(exe, dn_argv); die("db: cannot restart %s", exe);
}
/* the program's tables' layout keys and layouts: a record that moves one (pure migrate through the primary) makes this program out of date */
#define DN_MAXLK 256
static Buf dn_lk[DN_MAXLK]; static u8 dn_lv[DN_MAXLK][16]; static int dn_nlk; static char dn_stale_t[128];
static void dn_layouts(void) { /* each table's stamp on an empty database is exactly its layout key and layout */
    static DbWs w; for (int i = 0; i < ntbls && dn_nlk < DN_MAXLK; i++) { Table *t = &tbls[i]; if (t->retired) continue; arena_reset();
        dbs_ws(&w, 0, mg_call1(mg_fn(sym_name[t->sym], ".stamp"), 0)); if (w.n != 1 || !w.p[1] || *(i64 *)w.p[1] != 16) continue;
        Buf *b = &dn_lk[dn_nlk]; *b = (Buf){ 0 }; bput(b, (void *)w.p[0], 8 + *(i64 *)w.p[0]); memcpy(dn_lv[dn_nlk++], (u8 *)w.p[1] + 8, 16); }
    arena_reset();
}
static void dn_layout_check(const u8 *p, const u8 *e) {
    for (const u8 *o = p; o < e;) { i64 k, v; o = dn_op(o, &k, &v);
        for (int i = 0; i < dn_nlk; i++) if ((size_t)(8 + *(i64 *)k) == dn_lk[i].n && !memcmp((void *)k, dn_lk[i].p, dn_lk[i].n) && (!v || *(i64 *)v != 16 || memcmp((u8 *)v + 8, dn_lv[i], 16))) {
            if (dn_pids) dn_pids[DBS_MAXW] = 1; snprintf(dn_stale_t, sizeof dn_stale_t, "%.*s", (int)*(i64 *)k, (char *)k + 8); } }
}
/* one TXN record from upstream, replayed through the commit path under the next sequence number */
static void dn_apply(u64 seq, const u8 *p, u32 n) {
    if (!dn_ops_ok(p, p + n)) die("db: a malformed commit %llu from upstream", (unsigned long long)seq);
    if (dn_nlk) dn_layout_check(p, p + n); /* before the copy holds it: a worker that reruns on it will not commit */
    static DbWs w; dbs_lock(); DbSnap cur = dbs_cur(); if (seq != cur.seq + 1) die("db: commit %llu arrived after %llu", (unsigned long long)seq, (unsigned long long)cur.seq);
    u64 mark = arena_ctl[0]; i64 x = dn_apply_ops(cur.root, p, p + n, &w); u64 s = n ? dbs_commit_ws(cur.root, x, &w) : dbs_commit_mark();
    if (s == DBS_FULL) die("db: disk full: this copy cannot hold commit %llu (free space, then restart: it copies or catches up again)", (unsigned long long)seq);
    if (s != seq) die("db: commit %llu changed nothing here: this copy has diverged", (unsigned long long)seq);
    dn_note(s); if (!dn_ncl) __atomic_store_n(&dbs->durable, s, __ATOMIC_RELEASE); /* durable on the primary, which is what an answer waits for; a cluster member syncs before it acknowledges */
    dbs_unlock(); arena_ctl[0] = mark; if (dbs_shared) os_wake32((u32 *)&dbs->seq);
}
/* ---- an application's follower: a process of its own that replays the stream into the shared store */
static void dn_stop_sig(int s) { (void)s; dn_stop = 1; }
static void dn_follower(int fd, const char *dir) {
    struct sigaction st = { 0 }; st.sa_handler = dn_stop_sig; sigaction(SIGTERM, &st, 0); sigaction(SIGINT, &st, 0);
    pid_t parent = getppid(); /* the server's first worker: the follower goes when it goes (Linux tells it; elsewhere it notices within a second) */
#ifdef __linux__
    prctl(PR_SET_PDEATHSIG, SIGTERM); if (getppid() != parent) _exit(0);
#endif
    DnHdr h; Buf b = { 0 }; char err[600]; int quiet = 0;
    for (;;) { if (dn_stop || getppid() != parent) _exit(0);
        if (fd < 0) { fd = dn_subscribe(dn_faddr, err, sizeof err);
            if (fd == -2) { fprintf(stderr, "pure db: %s; stopping so that a restart copies the database again\n", err); dn_stop_all(); _exit(75); }
            if (fd < 0) { if (!quiet++) fprintf(stderr, "pure db: %s; retrying\n", err); usleep(200000); continue; }
            if (quiet) fprintf(stderr, "pure db: following %s again from commit %llu\n", dn_faddr, (unsigned long long)dbs->seq); quiet = 0; }
        if (!dn_pending(fd)) { struct pollfd pf = { fd, POLLIN, 0 }; if (poll(&pf, 1, 1000) <= 0) continue; } /* EINTR: the stop signal */ /* idle: look at the parent again */
        if (dn_recv(fd, &h, &b)) { dn_close(fd); fd = -1; if (!dn_stop) fprintf(stderr, "pure db: lost %s at commit %llu\n", dn_faddr, (unsigned long long)dbs->seq); continue; }
        if (h.type == DN_REC) { arena_reset(); dn_apply(h.a, (u8 *)b.p, b.n);
            if (dn_stale()) { fprintf(stderr, "pure db: commit %llu moved a table of this program to another layout (pure migrate, key %s): this program is out of date; stopping its workers, start the migrated program\n", (unsigned long long)h.a, dn_stale_t); dn_stop_all(); _exit(76); } }
        else if (h.type == DN_BEHIND) { fprintf(stderr, "pure db: fell behind %s's log; stopping so that a restart copies the database again\n", dn_faddr); dn_stop_all(); _exit(75); }
        else if (h.type == DN_ERR) { fprintf(stderr, "pure db: %s: %.*s\n", dn_faddr, (int)strnlen(b.p, b.n), b.p); dn_close(fd); fd = -1; usleep(200000); } }
    (void)dir;
}
/* ---- an application worker's side: a connection to the primary (one per worker: the pool), commits, read versions */
static int dn_fd = -1; static Buf dn_cb, dn_rb;
static int dn_rpc(int type, u64 a, u64 b, const void *p, u32 n, DnHdr *h) { /* 0, or -1: not sent, -2: the outcome is unknown */
    if (dn_fd >= 0 && dn_gone(dn_fd)) { dn_close(dn_fd); dn_fd = -1; } /* the primary went away while idle: nothing is in flight, so dial again */
    for (int i = 0; dn_fd < 0; i++) { char err[600]; dn_fd = dn_dial(dn_paddr, err, sizeof err); if (dn_fd >= 0) break;
        if (i == 25) { fprintf(stderr, "pure db: %s\n", err); return -1; } usleep(200000); }
    if (dn_send(dn_fd, type, a, b, p, n) || dn_recv(dn_fd, h, &dn_rb)) { dn_close(dn_fd); dn_fd = -1; fprintf(stderr, "pure db: lost the primary %s\n", dn_paddr);
        return type == DN_SEQ && !dn_stop ? dn_rpc(type, a, b, p, n, h) : -2; } /* a read version may be asked again; a commit's outcome is unknown */
    if (h->type == DN_ERR) { fprintf(stderr, "pure db: %s: %.*s\n", dn_paddr, (int)strnlen(dn_rb.p, dn_rb.n), dn_rb.p); dn_close(dn_fd); dn_fd = -1; return -2; }
    return 0;
}
static int dn_wait(u64 s) { /* until the local copy holds commit s: the follower wakes the futex on the low word of seq */
    double t0 = 0;
    for (;;) { u64 c = __atomic_load_n(&dbs->seq, __ATOMIC_ACQUIRE); if (c >= s) return 0; if (!t0) t0 = now(); else if (now() - t0 > 10) break;
        os_wait32((u32 *)&dbs->seq, (u32)c, 10000); }
    fprintf(stderr, "pure db: the local copy did not reach commit %llu in 10 s\n", (unsigned long long)s); return -1;
}
/* the read log and the write set as a COMMIT payload: [n] n x ([lo][hi], a bound being a key block or -1 for none), then ops */
#define DN_WLOG (1 << 14) /* the most intervals a commit carries: a longer log is sent as a full one */
static void dn_bound(Buf *b, i64 k) { if (!k) { i64 t = -1; bput(b, &t, 8); return; } bput(b, (void *)k, 8 + *(i64 *)k); dn_pad(b); }
static int dn_body(Buf *b, DbWs *w, Def *ent, i64 x) { /* 2 when the commit carries what the primary needs to rerun it */
    b->n = 0; int rr = 0;
    if (ent && dn_fp_ok) { u64 z = 0; bput(b, &z, 8); bput(b, &dn_fp, 16); const char *nm = sym_name[ent->sym]; i64 l = (i64)strlen(nm); bput(b, &l, 8); bput(b, nm, l); dn_pad(b);
        if (!dn_enc(b, x, ent->pty[1], 0)) { *(u64 *)b->p = b->n - 8; rr = 2; } else b->n = 0; }
    if (!rr) { u64 z = 0; bput(b, &z, 8); }
    if (db_wlog_n > DN_WLOG) db_wl_sort(); if (db_wlog_n > DN_WLOG) db_wlog_full = 1;
    u64 n = db_wlog_full ? 0 : (u64)db_wlog_n; bput(b, &n, 8);
    for (u64 i = 0; i < n; i++) { dn_bound(b, db_wlog[2 * i]); dn_bound(b, db_wlog[2 * i + 1]); }
    for (int i = 0; i < w->n; i++) dbs_op(b, w->p[2 * i], w->p[2 * i + 1]);
    return rr;
}
/* the commit of a handler that wrote: DONE n (then the copy holds n), CONFLICT n (rerun once it holds n), or -1 */
static i64 dn_out; /* the output record of a rerun on the primary, decoded into the arena, or 0 */
static int dn_commit(u64 snap, DbWs *w, u64 *seq, Def *ent, i64 x) {
    if (dn_stale()) return -1; /* never write rows in a layout the database left */
    if (dn_fd < 0 || ent) { DnHdr h0; if (dn_fd < 0 && dn_rpc(DN_SEQ, 0, 0, 0, 0, &h0)) return -1; } /* dialled: the handshake says whether the primary can rerun */
    if (ent && !dn_fp.a && !dn_fp.b) dn_fp = dn_fingerprint(rl_live); dn_fp_ok = ent && heq(dn_fp, dn_fp_srv);
    int rr = dn_body(&dn_cb, w, ent, x); DnHdr h; dn_out = 0; if (dn_rpc(DN_COMMIT, snap, db_wlog_full | rr, dn_cb.p, (u32)dn_cb.n, &h)) return -1;
    if (h.type != DN_DONE && h.type != DN_CONFLICT) return -1; *seq = h.a; if (h.type == DN_CONFLICT && dn_rb.n == 16) memcpy(&dn_fp_srv, dn_rb.p, 16);
    if (h.type == DN_DONE && (h.b & 1)) { const u8 *p = (u8 *)dn_rb.p; if (dn_dec(&p, p + dn_rb.n, ent->rty, &dn_out, 0)) return -1; }
    return h.type == DN_DONE;
}
static int dn_lock_ms(u64 *seq, u64 ms) { DnHdr h; if (dn_rpc(DN_LOCK, ms, 0, 0, 0, &h) || h.type != DN_LOCKED) return -1; *seq = h.a; return 0; }
static int dn_lock(u64 *seq) { return dn_lock_ms(seq, 0); }
static void dn_unlock(void) { DnHdr h; dn_rpc(DN_UNLOCK, 0, 0, 0, 0, &h); }
/* pipelined: send the commit and return; dn_collect reads the answer at the end of the turn.  Only when the primary
 * can rerun it (so the answer never needs this worker to rerun mid-turn); 0 means use the blocking path */
#define DN_NP 256
typedef struct { struct Conn *c; Buf enc; } DnP; static DnP dn_pq[DN_NP]; static int dn_np, dn_pipe, dn_pend_new;
static int dn_send_commit(u64 snap, Def *ent, i64 x, i64 a, i64 b) {
    if (dn_stale()) return 0;
    if (dn_fd < 0) { DnHdr h0; if (dn_rpc(DN_SEQ, 0, 0, 0, 0, &h0)) return 0; }
    if (!dn_fp.a && !dn_fp.b) dn_fp = dn_fingerprint(rl_live); dn_fp_ok = heq(dn_fp, dn_fp_srv); if (!dn_fp_ok) return 0;
    static DbWs w; dbs_ws_keys(&w, a, b); int rr = dn_body(&dn_cb, &w, ent, x); if (!rr) return 0;
    if (dn_send(dn_fd, DN_COMMIT, snap, db_wlog_full | rr, dn_cb.p, (u32)dn_cb.n)) { dn_close(dn_fd); dn_fd = -1; return 0; } /* nothing was sent whole: the blocking path dials again */
    return 1;
}
/* once per loop turn, and only for a transaction that turns out to read only: every commit acknowledged before the
 * turn's requests arrived.  A transaction that writes needs none: its commit is validated on the primary against
 * every commit since its snapshot, so it is as if it ran at its commit, which comes after it arrived.  With
 * linearizable reads a worker answers a commit before its copy holds it; dn_floor makes a later read of the same
 * turn wait for it */
static u64 dn_floor, dn_rv_val;
static int dn_read_seq(u64 *rv) {
    if (dn_rv_round != hst_round) { /* on a connection of its own: pipelined commits of this turn may be waiting for answers on dn_fd */
        static int qfd = -1; int cfd = dn_fd; dn_fd = qfd; DnHdr h; int r = dn_rpc(DN_SEQ, 0, 0, 0, 0, &h); qfd = dn_fd; dn_fd = cfd;
        if (r || h.type != DN_SEQ) return -1; dn_rv_val = h.a; dn_rv_round = hst_round; }
    *rv = dn_rv_val > dn_floor ? dn_rv_val : dn_floor; return 0;
}
/* pure serve --primary: copy or open the local database, catch it up, start the follower; before the workers fork */
static int dn_sfd = -1;
static void dn_open(const char *dir) {
    if (!dn_faddr) dn_faddr = dn_paddr; char p[4200], err[600]; snprintf(p, sizeof p, "%s/data", dir); struct stat sb;
    if (stat(p, &sb)) dn_bootstrap(dn_faddr, dir);
    dbstore_open(dir, 1, 1, 0, 0); signal(SIGPIPE, SIG_IGN);
    dn_pids = mmap(NULL, (DBS_MAXW + 1) * sizeof(pid_t), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0); if (dn_pids == MAP_FAILED) die("db: mmap"); dn_pids[0] = getpid();
    dn_sfd = dn_subscribe(dn_faddr, err, sizeof err); if (dn_sfd == -2) dn_resync(dir, err); if (dn_sfd < 0) die("db: %s", err);
}
/* once the program is compiled (the follower checks records against its tables' layouts) */
static pid_t dn_fpid; /* the follower, watched by pure serve's first worker (src/hostops.c) */
static void dn_follow_start(void) {
    dn_layouts(); pid_t pid = fork(); if (pid < 0) die("db: fork"); dn_fpid = pid; if (!pid) { dbs_w = DBS_MAXW - 1; dn_follower(dn_sfd, 0); _exit(0); }
    dn_close(dn_sfd); dn_sfd = -1;
}
/* the tables' layout stamps, written through the primary like any transaction (pure serve checks them at start) */
static void dn_tables(void) {
    for (int t = 0; t < 100; t++) { arena_reset(); DbSnap v = dbs_cur(); i64 nd = 0; int r = tables_sync(v.root, 0, 1, &nd);
        if (r < 0) die("serve: the database does not match the program's tables (docs/tables.md)"); if (r == 0 || nd == v.root) return;
        static DbWs w; dbs_ws(&w, v.root, nd); db_wlog_full = 1; u64 s; int c = dn_commit(v.seq, &w, &s, 0, 0); db_wlog_full = 0;
        if (c < 0 || dn_wait(s)) die("serve: cannot write the tables' layout through the primary"); if (c) return; }
    die("serve: the tables' layout kept conflicting");
}
/* pure migrate FILES --db DIR --primary HOST:PORT: DIR is a local copy (made or caught up here).  The migration runs on the
 * copy at the version where it holds the primary's commit lock, so nothing commits between the version it read and its
 * own commit; it is still sent with a full read log, so a lock that expired (--lock-s) makes it conflict, not commit */
/* a local copy of the primary caught up to the version at which its commit lock was granted (held lock_s seconds):
 * what pure migrate and pure query --write compute their one transaction on.  who names the tool in messages */
static u64 dn_hold(const char *dir, int lock_s, const char *who) {
    dn_faddr = dn_paddr; char p[4200], err[600]; snprintf(p, sizeof p, "%s/data", dir); struct stat sb; signal(SIGPIPE, SIG_IGN);
    if (stat(p, &sb)) dn_bootstrap(dn_paddr, dir);
    dbstore_open(dir, 0, 1, 0, 0); int fd = dn_subscribe(dn_paddr, err, sizeof err); if (fd == -2) dn_resync(dir, err); if (fd < 0) die("%s: %s", who, err);
    u64 ls; if (dn_lock_ms(&ls, (u64)lock_s * 1000)) die("%s: %s: cannot take the commit lock", who, dn_paddr);
    fprintf(stderr, "%s: holding %s's commit lock at commit %llu (writes wait up to %d s)\n", who, dn_paddr, (unsigned long long)ls, lock_s);
    DnHdr h; Buf b = { 0 };
    while (dbs->seq < ls) { if (dn_recv(fd, &h, &b)) die("%s: lost %s at commit %llu", who, dn_paddr, (unsigned long long)dbs->seq);
        if (h.type == DN_REC) { arena_reset(); dn_apply(h.a, (u8 *)b.p, b.n); } else if (h.type == DN_ERR || h.type == DN_BEHIND) die("%s: %s refused the log", who, dn_paddr); }
    dn_close(fd); free(b.p); return ls;
}
/* commit root -> nd (computed on the held version ls) through the primary; the sequence number it committed as */
static u64 dn_put(u64 ls, i64 root, i64 nd, int lock_s, const char *who, int *nkeys) {
    static DbWs w; dbs_ws(&w, root, nd); db_wlog_full = 1; u64 s; int c = dn_commit(ls, &w, &s, 0, 0); db_wlog_full = 0; if (nkeys) *nkeys = w.n;
    if (c < 0) die("%s: the connection to %s broke during the commit: run %s again (it finds the change made or not)", who, dn_paddr, who);
    if (!c) die("%s: writes reached %s after the lock expired (%d s): nothing was committed; run again with a larger --lock-s", who, dn_paddr, lock_s);
    return s;
}
static int dn_migrate(const char *dir, int check, int lock_s) {
    double t0 = now(); u64 ls = dn_hold(dir, lock_s, "migrate");
    arena_reset(); DbSnap v = dbs_cur(); i64 nd = 0; int r = tables_sync(v.root, 1, 0, &nd);
    if (r <= 0 || check) { dn_unlock(); if (r > 0) fprintf(stderr, "migrate: --check: the changes above were not committed\n"); else if (r == 0) fprintf(stderr, "migrate: every table is at its declared layout\n"); return r < 0; }
    int nk; u64 s = dn_put(ls, v.root, nd, lock_s, "migrate", &nk);
    fprintf(stderr, "migrate: committed as %llu on %s (%d keys written, %.1f s under the lock)\n", (unsigned long long)s, dn_paddr, nk, now() - t0); return 0;
}
/* ---- the server: the primary (commits) or a replica (follows its upstream); both send copies and logs */
typedef struct { int fd, auth, sub, dead, wout, up, wlock, held, member, leasew, peer, pst, conning; double hold, lw_at; u64 acked, hbk; u8 *in; size_t nin, cap; Buf out; size_t sent; u64 need, next; u8 chal[32]; } DnC;
static DnC **dn_cs; static int dn_nc, dn_ep, dn_ls, dn_rep; static DnC *dn_upc; static u64 dn_ncommit, dn_nconflict;
static void *dn_holder; static double dn_held_at, dn_hold_lim; /* the connection holding the commit lock, since when */
static u64 dn_top(void) { /* what copies may hold and answers may wait for: in a cluster, what enough members hold (the commit point) */
    if (dn_ncl) return dn_rep ? (dn_cp < dbs->seq ? dn_cp : dbs->seq) : dn_cp;
    return dn_rep ? dbs->seq : __atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE); }
static void dn_answer(DnC *c, int type, u64 a, u64 b, const void *p, u32 n) { dn_hdr(&c->out, type, a, b, (n + 7) & ~7u); if (n) bput(&c->out, p, n); dn_pad(&c->out); }
static void dn_err(DnC *c, const char *m) { dn_answer(c, DN_ERR, 0, 0, m, (u32)strlen(m) + 1); c->dead = 2; } /* 2: close once the answer is out */
static int dn_flush(DnC *c) {
    if (c->conning) return 1; /* still connecting: OUT means connected (src/dbnet.c, dn_dial_async) */
    while (c->sent < c->out.n) { ssize_t w = dn_io(c->fd, c->out.p + c->sent, c->out.n - c->sent, 1); if (w < 0 && errno == EINTR) continue;
        if (w < 0 && errno == EAGAIN && dn_wantrd) return 1; /* TLS waits for the peer (a handshake): the turn's flush tries again */
        if (w < 0 && errno == EAGAIN) { if (!c->wout) { ev_mod(dn_ep, c->fd, OS_IN | OS_OUT, c); c->wout = 1; } return 1; } if (w <= 0) return -1; c->sent += w; }
    c->out.n = c->sent = 0; if (c->wout) { ev_mod(dn_ep, c->fd, OS_IN, c); c->wout = 0; } return 0;
}
static int dn_bnd(const u8 **q, const u8 *e, i64 *k) { /* a bound of the read log: a key block, or -1 for none (0) */
    if (e - *q < 8) return -1; i64 l = *(i64 *)*q; if (l == -1) { *k = 0; *q += 8; return 0; }
    if (l < 0 || (u64)l > (u64)(e - *q) - 8) return -1; *k = (i64)*q; *q += (8 + l + 7) & ~7UL; return 0;
}
/* does a commit in (from, to] write a key the read log covers (or is one gone from the log) */
static int dn_meets(u64 from, u64 to) {
    for (u64 j = from + 1; j <= to; j++) { DbRec *r = dn_find(j); if (!r) return 1; const u8 *q = (u8 *)(r + 1), *e = q + r->len - r->pad;
        while (q < e) { i64 k, v; q = dn_op(q, &k, &v); if (db_wlog_meets(k)) return 1; } }
    return 0;
}
static sigjmp_buf dn_jmp; static volatile sig_atomic_t dn_in_run; static u64 dn_nrerun;
static void dn_trap_sig(int sig) { if (dn_in_run) siglongjmp(dn_jmp, sig); _exit(3); }
/* under the commit lock, on the current version: the entry run on the worker's input; 0 if it cannot be (then CONFLICT) */
static int dn_rerun(DnC *c, const u8 *p, const u8 *e, DbSnap cur) {
    arena_reset(); if (e - p < 24 || !heq(*(H *)p, dn_fp)) return 0; p += 16; i64 l = *(i64 *)p; /* the same code, config and keys */ if (l <= 0 || l > 200 || (u64)l > (u64)(e - p) - 8) return 0;
    int sym = intern((const char *)p + 8, l); p += (8 + l + 7) & ~7UL; Def *d = defs[sym]; int f = dn_dbfield(d); if (f < 0) return 0;
    i64 x; if (dn_dec(&p, e, d->pty[1], &x, 0) || p != e) return 0;
    if (d->np == 3) { if (!is_cfg(d->pty[2])) return 0; if (!hst_cfr) cf_bind(d->pty[2], sym_name[d->sym]); else if (hst_cfr != defs[telem[d->pty[2]]]) return 0; }
    if (sigsetjmp(dn_jmp, 0)) { dn_in_run = 0; arena_reset(); return 0; } /* a trap: the worker reruns it, and traps there too */
    dn_in_run = 1; i64 rs = ((i64(*)(i64, i64, i64))d->code[0])(cur.root, x, hst_cfg); dn_in_run = 0; i64 nd = FLD(rs, f);
    static DbWs w; dbs_ws(&w, cur.root, nd); u64 s = dbs_commit_ws(cur.root, nd, &w); if (s == DBS_FULL) { arena_reset(); dn_err(c, "disk full: commit refused"); return 1; }
    if (s) { dn_note(s); dn_ncommit++; }
    static Buf ob; ob.n = 0; if (dn_enc(&ob, rs, d->rty, 0)) return 0; /* cannot fail after the commit: the types are the program's */
    u64 at = s ? s : cur.seq; dn_nrerun++; dn_answer(c, DN_DONE, at, 1, ob.p, (u32)ob.n); if (at > c->need) c->need = at; arena_reset(); return 1;
}
/* pure db deploy: the application's files, in --app order, applied as one reload (src/reload.c: only changed forms are
 * parsed, only changed definitions compiled, all or nothing), then written over the --app files so a restart loads the
 * same.  From the next commit on, workers running these files (same fingerprint) get conflicts rerun here again */
static void dn_deploy(DnC *c, const u8 *p, u32 n) {
    if (!dn_app || dn_rep) { dn_err(c, "this server runs no application code (pure db serve --app FILES)"); return; }
    const u8 *e = p + n; if (n < 8 || *(u64 *)p != (u64)ld_n) { char m[200]; snprintf(m, sizeof m, "the primary runs %d files; a deploy sends the same files in the same order (restart the primary for another set)", ld_n); dn_err(c, m); return; }
    if (!rl_dfh) { rl_dfh = xmalloc(ld_n * sizeof(H)); rl_dtxt = xcalloc(ld_n, sizeof(char *)); rl_dlen = xcalloc(ld_n, sizeof(size_t)); rl_bnd = xcalloc(MAXSYM, 1); }
    memcpy(rl_dfh, ld_fh, ld_n * sizeof(H)); char **raw = xcalloc(ld_n, sizeof(char *)); size_t *rawn = xcalloc(ld_n, sizeof(size_t)); p += 8;
    for (int i = 0; i < ld_n; i++) { if (e - p < 8 || *(u64 *)p > (u64)(e - p) - 8) { dn_err(c, "a malformed deploy"); goto out; }
        size_t m = *(u64 *)p; char *t = xmalloc(m + 1); memcpy(t, p + 8, m); t[m] = 0; p += 8 + ((m + 7) & ~7UL);
        raw[i] = xmalloc(m + 1); memcpy(raw[i], t, m + 1); rawn[i] = m; H h = hbytes(t, m);
        char *m0 = 0; size_t mn = m; t = mod_rewrite(t, &mn, &m0); if ((m0 == 0) != (ld_mod[i] == 0) || (m0 && strcmp(m0, ld_mod[i]))) { free(ld_mod[i]); ld_mod[i] = m0; } else free(m0);
        if (rl_dtxt[i] && rl_dtxt[i] != ld_file[i].t) free(rl_dtxt[i]); /* a refused deploy's text */
        rl_dfh[i] = h; if (!heq(h, ld_fh[i])) { rl_dtxt[i] = t; rl_dlen[i] = mn; } else { free(t); rl_dtxt[i] = 0; } }
    H v = files_version(rl_dfh, ld_n); char hex[33]; hex_h(v, hex); double t0 = now(); int nc = 0, nr = 0, nb = 0;
    if (heq(v, rl_live)) { dn_answer(c, DN_OK, 0, 0, &dn_fp, 16); fprintf(stderr, "pure db: deploy of %.12s: already running it\n", hex); goto out; }
    if (!rl_apply(&nc, &nr, &nb)) { char m[600]; snprintf(m, sizeof m, "rejected %.12s: %s", hex, rl_err); dn_err(c, m); fprintf(stderr, "pure db: deploy %s; still running %s\n", m, "the previous files"); goto out; }
    memcpy(ld_fh, rl_dfh, ld_n * sizeof(H)); rl_live = v; hst_cfr = 0; dn_fp = dn_fingerprint(v); /* the config record is bound again at the next rerun */
    for (int i = 0; i < ld_n; i++) { char q[4200]; snprintf(q, sizeof q, "%s.deploy", ld_paths[i]); FILE *f = fopen(q, "wb");
        if (!f || fwrite(raw[i], 1, rawn[i], f) != rawn[i] || fflush(f) || fsync(fileno(f))) fprintf(stderr, "pure db: cannot write %s: a restart loads the old files\n", q); if (f) fclose(f); if (rename(q, ld_paths[i])) unlink(q); }
    fprintf(stderr, "pure db: deployed %.12s: %llu forms parsed, %d definitions changed, %d removed, %d inlining callers rebuilt, in %.1f ms\n", hex, (unsigned long long)rl_parsed, nc, nr, nb, (now() - t0) * 1e3);
    dn_answer(c, DN_OK, (u64)nc, 1, &dn_fp, 16);
out: for (int i = 0; i < ld_n; i++) free(raw[i]); free(raw); free(rawn);
}
static void dn_commit_srv(DnC *c, DnHdr *h, const u8 *p) {
    if (dn_rep) { dn_err(c, "this is a replica: send commits to the primary"); return; }
    const u8 *q = p, *e = p + h->len; u64 snap = h->a; if (e - q < 8) { dn_err(c, "malformed commit"); return; }
    u64 rl = *(u64 *)q; q += 8; if (rl > (u64)(e - q)) { dn_err(c, "malformed commit"); return; } const u8 *rq = q, *re = q + rl; q = re;
    if (e - q < 8) { dn_err(c, "malformed commit"); return; }
    u64 nr = *(u64 *)q; q += 8; db_wlog_n = db_wlog_sorted = 0; db_wlog_full = (h->b & 1) || nr > DN_WLOG;
    for (u64 i = 0; i < nr; i++) { i64 lo, hi; if (dn_bnd(&q, e, &lo) || dn_bnd(&q, e, &hi)) { dn_err(c, "malformed commit"); return; }
        if (!db_wlog_full) { db_wlog[2 * db_wlog_n] = lo; db_wlog[2 * db_wlog_n + 1] = hi; db_wlog_n++; } }
    if (!dn_ops_ok(q, e)) { dn_err(c, "malformed commit"); return; }
    dbs_lock(); DbSnap cur = dbs_cur();
    if (snap > cur.seq) { dbs_unlock(); dn_err(c, "a commit from a version this database never had"); return; }
    /* serializable: no commit since the snapshot wrote what the handler read or wrote, so it would compute the same here */
    if (snap != cur.seq && (db_wlog_full || cur.seq - snap > DN_RING || dn_meets(snap, cur.seq))) {
        if ((h->b & 2) && dn_app && dn_rerun(c, rq, re, cur)) { dbs_unlock(); return; }
        dbs_unlock(); dn_nconflict++; dn_answer(c, DN_CONFLICT, cur.seq, 0, dn_app ? &dn_fp : 0, dn_app ? 16 : 0); return; } /* the fingerprint: a deploy since the worker's handshake shows here */
    if (snap != cur.seq) dbs->rebases++;
    static DbWs w; arena_reset(); i64 x = dn_apply_ops(cur.root, q, e, &w); u64 s = dbs_commit_ws(cur.root, x, &w);
    if (s == DBS_FULL) { dbs_unlock(); arena_reset(); dn_err(c, "disk full: commit refused"); return; } /* nothing written: the client's commit fails, its reads go on */
    if (s) { dn_note(s); dn_ncommit++; }
    dbs_unlock(); arena_reset(); u64 at = s ? s : cur.seq; dn_answer(c, DN_DONE, at, 0, 0, 0); if (at > c->need) c->need = at;
}
/* a copy of the current version for a new replica, written by a grandchild from its copy-on-write image of the heap
 * and its own mapping of the file; the shared lock on DIR/readers (taken before the fork) keeps segments it reads
 * from being punched meanwhile, as for a backup */
static void dn_snap(DnC *c) {
    char rp[4200]; dbs_path(rp, sizeof rp, "readers"); int rfd = open(rp, O_RDWR | O_CREAT, 0644); if (rfd >= 0) flock(rfd, LOCK_SH);
    DbSnap v = dbs_cur(); if (!dn_rep) dbs_sync(v.seq); v = (DbSnap){ v.root, v.seq, 0 };
    pid_t pid = fork();
    if (!pid) { if (fork()) _exit(0); close(dn_ls); close(dn_ep); int fl = fcntl(c->fd, F_GETFL); fcntl(c->fd, F_SETFL, fl & ~O_NONBLOCK);
        if (c->out.n > c->sent && dn_wall(c->fd, c->out.p + c->sent, c->out.n - c->sent)) _exit(1);
        Buf b = { 0 }, ks = { 0 }, vs = { 0 }; BkState st = { 0, { 0, 0 } }; u64 n = 0; DbIt t; it_init(&t, v.root);
        for (; t.h; it_next(&t)) { DN *x = t.n[t.h - 1]; int i = t.i[t.h - 1]; i64 k = dks(x, i, &ks), val = dvs(x, i, &vs); dbs_op(&b, k, val); bk_stb(&st, k, val, 1); n++;
            if (b.n >= (1 << 20)) { if (dn_send(c->fd, DN_KV, 0, 0, b.p, (u32)b.n)) _exit(1); b.n = 0; } }
        if ((b.n && dn_send(c->fd, DN_KV, 0, 0, b.p, (u32)b.n)) || dn_send(c->fd, DN_SNAPEND, v.seq, n, &st, sizeof st)) _exit(1);
        _exit(0); }
    if (pid > 0) waitpid(pid, 0, 0); if (rfd >= 0) close(rfd);
    if (pid < 0) dn_err(c, "cannot fork the copy"); else { c->out.n = c->sent = 0; c->dead = 1; }
}
/* ---- a cluster: heartbeats, acknowledgements, the commit point, the lease, votes.  A commit is answered once the
 * primary and dn_syncn members hold it on disk (the commit point); a member that hears nothing from a primary for
 * --failover-ms asks the others for votes, first without changing anything (a pre-vote, so that a member cut off alone
 * cannot raise terms), then for real, and becomes the primary with dn_ncl - dn_syncn votes: every such set shares a member
 * with every set that acknowledged a commit, and votes go only to a copy whose (last term, last commit) is not older, so
 * the new primary holds every answered commit.  The old primary answers read versions only under a lease, the send
 * time of a heartbeat dn_syncn members acknowledged plus 0.9 x --failover-ms: no member that acknowledged it votes before
 * that has passed, so no read on the old primary misses a commit the new one answered */
static DnC *dn_add(int fd); static void dn_vote_srv(DnC *c, DnHdr *h, const u8 *p); static void dn_step_down(const char *why);
static u64 dn_hbk, dn_hbn, dn_ack_sent, dn_hbk_sent; static double dn_hbt[256], dn_hb_at, dn_look_at, dn_tl_at; static int dn_votes_needed(void) { int v = dn_ncl - dn_syncn, m = dn_ncl / 2 + 1; return v > m ? v : m; }
static void dn_step_down(const char *why) {
    if (dn_rep) return; fprintf(stderr, "pure db: no longer the primary (%s, term %llu)\n", why, (unsigned long long)dn_term);
    dn_rep = 1; dn_holder = 0; dn_heard = now(); for (int i = 0; i < dn_nc; i++) if (!dn_cs[i]->up) dn_cs[i]->dead = 1; /* clients find the new primary; their unanswered commits are unknown, as after any loss of the primary */
}
static void dn_become_primary(void) {
    dbs_sync(dbs->seq); dbs_lock(); u64 s = dbs_commit_mark(); dbs_unlock(); dbs_sync(s); dn_tstart = s;
    if (dn_ntl == 64) { memmove(dn_tl, dn_tl + 1, 63 * 16); dn_ntl--; } dn_tl[dn_ntl][0] = dn_term; dn_tl[dn_ntl][1] = s; dn_ntl++; dn_cl_save();
    if (dn_upc) dn_upc->dead = 1; dn_rep = 0; dn_lease = 0; dn_hb_at = 0; dn_tl_at = now();
    fprintf(stderr, "pure db: %s is the primary at term %llu from commit %llu\n", dn_cl[dn_self], (unsigned long long)dn_term, (unsigned long long)s);
}
/* connections this member opens to the others, driven by the event loop like any other (two members dialling each other
 * at once would wait on each other otherwise): peer 1 looks for the primary to follow, peer 2 asks for a vote */
static int dn_vround = -1, dn_votes; static double dn_vend;
static DnC *dn_dial_async(const char *addr, int kind) {
    char host[256]; const char *c = strrchr(addr, ':'); if (!c || c == addr || c - addr >= 255) return 0; memcpy(host, addr, c - addr); host[c - addr] = 0;
    struct addrinfo hi = { 0 }, *ai; hi.ai_family = AF_UNSPEC; hi.ai_socktype = SOCK_STREAM; if (getaddrinfo(host, c + 1, &hi, &ai)) return 0;
    int fd = socket(ai->ai_family, ai->ai_socktype, 0); if (fd < 0 || fd >= DN_MAXFD) { if (fd >= 0) close(fd); freeaddrinfo(ai); return 0; }
    os_nonblock(fd); int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one); os_nosigpipe(fd); dn_src_bind(fd, ai->ai_family);
    if (connect(fd, ai->ai_addr, ai->ai_addrlen) && errno != EINPROGRESS) { close(fd); freeaddrinfo(ai); return 0; } freeaddrinfo(ai);
    if (dbtls_on_client()) dn_ssl[fd] = dbtls_connect_nb(fd, host);
    DnC *n = dn_add(fd); n->peer = kind; n->auth = 1; n->conning = 1; ev_mod(dn_ep, fd, OS_IN | OS_OUT, n); n->wout = 1; return n;
}
static void dn_cl_drop_up(void) { if (dn_upc && dn_rep) dn_upc->dead = 1; }
static void dn_peers(int kind) { for (int i = 0; i < dn_ncl; i++) if (i != dn_self) dn_dial_async(dn_cl[i], kind); }
static void dn_peers_drop(int kind) { for (int i = 0; i < dn_nc; i++) if (dn_cs[i]->peer == kind) dn_cs[i]->dead = 1; }
static void dn_vote_round(int pre) {
    if (!pre) { dn_term++; dn_voted = dn_self + 1; dn_cl_save(); } dn_vround = pre; dn_votes = 1; dn_vend = now() + 0.5; dn_peers_drop(2); dn_peers(2);
}
static void dn_peer_frame(DnC *c, DnHdr *h, const u8 *p) {
    if (h->type == DN_CHAL && h->len == 32) { u8 mac[32]; hmac256(dn_key, dn_keyn, p, 32, mac); dn_answer(c, DN_AUTH, DN_VER, 0, mac, 32); return; }
    if (h->type == DN_OK && c->pst == 0) { c->pst = 1;
        if (c->peer == 2) { u64 q[3] = { dn_last_term(), (u64)dn_self, (u64)dn_vround }; dn_answer(c, DN_VOTE, dn_term + dn_vround, dbs->seq, q, sizeof q); return; }
        if (!(h->b & 1) || dn_upc || !dn_rep) { c->dead = 1; return; } /* not a primary (or one was found meanwhile) */
        DbRec *r = dbs->seq ? dn_find(dbs->seq) : NULL; H x = r ? dn_rec_hash(r) : (H){ 0, 0 }; dn_answer(c, DN_SUB, dbs->seq, dn_term << 1 | 1, &x, r ? 16 : 0); return; }
    if (c->peer == 2) { c->dead = 1; if (h->type != DN_VOTED || dn_vround < 0) return;
        if (h->a > dn_term + dn_vround) { dn_cl_term(h->a); dn_vround = -1; dn_peers_drop(2); dn_heard = now(); return; }
        if (h->b && ++dn_votes >= dn_votes_needed()) { if (dn_vround) dn_vote_round(0); else { dn_vround = -1; dn_peers_drop(2); dn_become_primary(); } } return; }
    if (h->type == DN_OK && c->pst == 1 && dn_rep && !dn_upc) { dn_cl_adopt(h->b, p, h->len); c->peer = 0; c->up = 1; dn_upc = c; dn_heard = now(); dn_ack_sent = 0; dn_hbk_sent = ~0ULL; dn_peers_drop(1);
        fprintf(stderr, "pure db: %s follows the primary at term %llu from commit %llu\n", dn_cl[dn_self], (unsigned long long)dn_term, (unsigned long long)dbs->seq); return; }
    if (h->type == DN_BEHIND) dn_resync(dbs_dir, "fell behind the primary's log");
    if (h->type == DN_ERR && strstr((char *)p, "another one")) { char m[300]; snprintf(m, sizeof m, "the primary: %.*s", (int)strnlen((char *)p, h->len), p); dn_resync(dbs_dir, m); }
    c->dead = 1;
}
static void dn_vote_srv(DnC *c, DnHdr *h, const u8 *p) {
    if (!dn_ncl || h->len != 24) { dn_err(c, "not a cluster member"); return; } const u64 *q = (const u64 *)p; u64 t = h->a; int pre = q[2] != 0;
    int alive = dn_rep ? dn_upc && !dn_upc->dead && now() - dn_heard < dn_fail_s : (!dn_syncn || now() < dn_lease); /* a primary this member still hears from (or is): no vote */
    if (t < dn_term || alive) { dn_answer(c, DN_VOTED, dn_term, 0, 0, 0); c->dead = 2; return; }
    if (!pre && t > dn_term) { dn_cl_term(t); dn_step_down("a member asked for votes at a newer term"); }
    u64 mt = dn_last_term(); int ok = (q[0] > mt || (q[0] == mt && h->b >= dbs->seq)) && (pre || !dn_voted || dn_voted == q[1] + 1);
    if (ok && !pre) { dn_voted = q[1] + 1; dn_cl_save(); dn_heard = now(); dn_cl_drop_up(); }
    dn_answer(c, DN_VOTED, dn_term, ok, 0, 0); c->dead = 2;
}
/* once per loop turn in a cluster */
static void dn_cl_turn(void) {
    double t = now();
    if (!dn_rep) {
        if (t - dn_hb_at >= 0.05) { dn_hb_at = t; dn_hbn++; dn_hbt[dn_hbn & 255] = t; for (int i = 0; i < dn_nc; i++) if (dn_cs[i]->member && !dn_cs[i]->dead) dn_answer(dn_cs[i], DN_HB, dn_cp, dn_term, &dn_hbn, 8); }
        u64 ac[16], hk[16]; int nm = 0; for (int i = 0; i < dn_nc && nm < 16; i++) { DnC *c = dn_cs[i]; if (!c->member || c->dead) continue; int j = nm++; while (j && ac[j - 1] < c->acked) { ac[j] = ac[j - 1]; j--; } ac[j] = c->acked;
            j = nm - 1; while (j && hk[j - 1] < c->hbk) { hk[j] = hk[j - 1]; j--; } hk[j] = c->hbk; }
        u64 d = __atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE), cand = !dn_syncn ? d : nm >= dn_syncn ? (ac[dn_syncn - 1] < d ? ac[dn_syncn - 1] : d) : 0;
        if (cand >= dn_tstart && cand > dn_cp) dn_cp = cand;
        if (dn_syncn && nm >= dn_syncn && hk[dn_syncn - 1] && dn_hbn - hk[dn_syncn - 1] < 256) { double l = dn_hbt[hk[dn_syncn - 1] & 255] + 0.9 * dn_fail_s; if (l > dn_lease) dn_lease = l; }
        if (dn_syncn && t - (dn_lease > dn_tl_at ? dn_lease : dn_tl_at) > dn_fail_s) { dn_step_down("no lease from the members"); return; } /* cut off: the others may have elected another */
        for (int i = 0; i < dn_nc; i++) { DnC *c = dn_cs[i]; if (!c->leasew) continue;
            if (t < dn_lease) { c->leasew = 0; dn_answer(c, DN_SEQ, dn_top(), 0, 0, 0); } else if (t - c->lw_at > dn_fail_s) { c->leasew = 0; dn_err(c, "this primary cannot reach enough members"); } }
        return; }
    if (dn_upc && !dn_upc->dead && t - dn_heard > dn_fail_s) { dn_upc->dead = 1; return; } /* a primary that went quiet (stopped, cut off) */
    if (dn_upc && !dn_upc->dead) { if (dbs->seq > __atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE)) dbs_sync(dbs->seq); u64 d = __atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE);
        if (d > dn_ack_sent || dn_hbk != dn_hbk_sent) { dn_ack_sent = d; dn_hbk_sent = dn_hbk; dn_answer(dn_upc, DN_ACK, d, dn_hbk, 0, 0); } }
    if (dn_vround >= 0 && t > dn_vend) { dn_vround = -1; dn_peers_drop(2); dn_heard = t; } /* no quorum in time: wait another timeout */
    if (dn_vround < 0 && t - dn_heard > dn_fail_s + dn_jit) { dn_jit = (rand() % 1000) * dn_fail_s / 2000.0; dn_vote_round(1); }
}
static void dn_upstream_cl(void) { /* a member without a primary: ask the others now and then */
    double t = now(); if (t - dn_look_at < 0.2) return; dn_look_at = t; dn_peers_drop(1); dn_peers(1);
}
static void dn_grant(DnC *c) { DbSnap v = dbs_cur(); dn_holder = c; dn_held_at = now(); dn_hold_lim = c->hold; c->wlock = 0; dn_answer(c, DN_LOCKED, v.seq, 0, 0, 0); if (v.seq > c->need) c->need = v.seq; }
static void dn_release(void *c) { if (dn_holder == c) dn_holder = 0; }
static void dn_frame(DnC *c, DnHdr *h, const u8 *p) {
    if (!c->auth) { u8 m[32]; hmac256(dn_key, dn_keyn, c->chal, 32, m);
        if (h->type != DN_AUTH || h->len != 32 || h->a != DN_VER) { dn_err(c, "handshake: another protocol or version"); return; }
        if (dn_haskey && !dn_eq(m, p, 32)) { dn_err(c, "authentication failed (--key)"); return; }
        c->auth = 1; dn_answer(c, DN_OK, dbs->seq, dn_term << 1 | !dn_rep, dn_app ? &dn_fp : 0, dn_app ? 16 : 0); return; }
    switch (h->type) {
    case DN_COMMIT: dn_commit_srv(c, h, p); dn_release(c); return;
    case DN_LOCK: if (dn_rep) { dn_err(c, "this is a replica: send commits to the primary"); return; } c->hold = h->a ? (h->a > 3600000 ? 3600 : h->a / 1e3) : 0.1; /* a: how long the holder may stay quiet, in ms (pure migrate) */
        if (!dn_holder) dn_grant(c); else c->wlock = 1; return;
    case DN_CODE: dn_deploy(c, p, h->len); return;
    case DN_UNLOCK: dn_release(c); dn_answer(c, DN_OK, 0, 0, 0, 0); return;
    case DN_SEQ: if (dn_ncl && (dn_rep || (dn_syncn && now() >= dn_lease))) { if (dn_rep) { dn_err(c, "this is a replica: ask the primary"); return; } c->leasew = 1; c->lw_at = now(); return; } /* answered once enough members confirm this is still the primary */
        dn_answer(c, DN_SEQ, dn_top(), 0, 0, 0); if (!c->need && dn_flush(c) < 0) c->dead = 1; return; /* at once: a read version waits for nothing else in the turn */
    case DN_ACK: if (c->member) { if (h->a > c->acked) c->acked = h->a; c->hbk = h->b; } return;
    case DN_VOTE: dn_vote_srv(c, h, p); return;
    case DN_SNAP: dn_snap(c); return;
    case DN_SUB: { u64 from = h->a; DbRec *r;
        if (h->b & 1) { if (!dn_ncl || dn_rep) { dn_err(c, "not the primary"); return; } if (h->b >> 1 > dn_term) { dn_cl_term(h->b >> 1); dn_step_down("a member has a newer term"); return; } c->member = 1; }
        if (from > dbs->seq) { dn_err(c, "the copy is ahead of this database: it belongs to another one"); return; }
        if (from < dbs->seq && !dn_find(from + 1)) { dn_answer(c, DN_BEHIND, dbs->seq, 0, 0, 0); c->dead = 2; return; }
        if (h->len == 16 && from && (r = dn_find(from))) { H x = dn_rec_hash(r); if (!heq(x, *(H *)p)) { dn_err(c, "the copy's last commit differs from this database's: it belongs to another one"); return; } }
        c->sub = 1; c->next = from + 1; dn_answer(c, DN_OK, dbs->seq, dn_term, dn_ncl ? dn_tl : 0, dn_ncl ? 16 * dn_ntl : 0); return; }
    default: dn_err(c, "unexpected message"); }
}
static void dn_feed(DnC *c) { /* records up to what may be shipped, about 1 MB a turn per subscriber */
    u64 top = c->member ? __atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE) : dn_top();
    while (c->next <= top && c->out.n - c->sent < (1 << 20)) { DbRec *r = dn_find(c->next);
        if (!r) { dn_answer(c, DN_BEHIND, dbs->seq, 0, 0, 0); c->sub = 0; c->dead = 2; return; }
        u32 n = (u32)(r->len - r->pad); dn_hdr(&c->out, DN_REC, r->seq, 0, n); bput(&c->out, r + 1, n); c->next++; }
}
static int dn_read(DnC *c) { /* -1: closed */
    for (;;) { if (c->cap - c->nin < 65536) { c->cap = c->cap ? 2 * c->cap : 1 << 17; c->in = realloc(c->in, c->cap); }
        ssize_t r = dn_io(c->fd, c->in + c->nin, c->cap - c->nin, 0); if (r > 0) { c->nin += r; continue; }
        if (r == 0) return -1; if (errno == EINTR) continue; return errno == EAGAIN ? 0 : -1; }
}
static void dn_frames(DnC *c) {
    size_t o = 0;
    while (c->nin - o >= sizeof(DnHdr) && !c->dead) { DnHdr *h = (DnHdr *)(c->in + o); if (h->len > DN_MAXF) { c->dead = 1; break; }
        if (c->nin - o < sizeof *h + h->len) break; const u8 *p = c->in + o + sizeof *h;
        if (c->wlock || (dn_holder && dn_holder != c && h->type == DN_COMMIT)) { c->held = 1; break; } /* waits for the commit lock */
        c->held = 0;
        if (c->peer) dn_peer_frame(c, h, p);
        else if (c->up) { dn_heard = now();
            if (h->type == DN_REC) dn_apply(h->a, p, h->len); else if (h->type == DN_BEHIND) dn_resync(dbs_dir, "fell behind the upstream's log");
            else if (h->type == DN_HB && h->len == 8) { if (h->b < dn_term) { c->dead = 1; break; } dn_cl_term(h->b); if (h->a > dn_cp) dn_cp = h->a; dn_hbk = *(u64 *)p; }
            else if (h->type == DN_ERR && dn_ncl) { fprintf(stderr, "pure db: the primary: %.*s\n", (int)strnlen((char *)p, h->len), p); c->dead = 1; break; }
            else if (h->type == DN_ERR) die("db: %s: %.*s", dn_faddr, (int)strnlen((char *)p, h->len), p); }
        else dn_frame(c, h, p);
        o += sizeof *h + h->len; }
    if (o) { memmove(c->in, c->in + o, c->nin - o); c->nin -= o; }
}
static DnC *dn_add(int fd) { DnC *c = xcalloc(1, sizeof *c); c->fd = fd; dn_cs = realloc(dn_cs, (dn_nc + 1) * sizeof *dn_cs); dn_cs[dn_nc++] = c; ev_add(dn_ep, fd, OS_IN, c); return c; }
static void dn_free(DnC *c) { dn_release(c); ev_del(dn_ep, c->fd); dn_close(c->fd); free(c->in); free(c->out.p); free(c); }
static void dn_upstream(void) { /* (re)connect a replica to what it follows */
    char err[600]; for (int i = 0;; i++) { if (dn_stop) return; int fd = dn_subscribe(dn_faddr, err, sizeof err); if (fd == -2) dn_resync(dbs_dir, err);
        if (fd >= 0) { os_nonblock(fd); dn_upc = dn_add(fd); dn_upc->up = dn_upc->auth = 1; if (i) fprintf(stderr, "pure db: following %s again from commit %llu\n", dn_faddr, (unsigned long long)dbs->seq); return; }
        if (!i) fprintf(stderr, "pure db: %s; retrying\n", err); usleep(200000); }
}
/* group commit off the event loop, as src/host.c does it: with no sync in flight the turn syncs inline (lowest latency
 * for a lone commit); with one in flight the thread takes the rest and the loop goes on reading and validating
 * commits, which join the next sync */
static pthread_mutex_t dn_sm = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t dn_scv = PTHREAD_COND_INITIALIZER; static u64 dn_swant, dn_sdone; static int dn_spipe[2] = { -1, -1 };
static void *dn_sync_main(void *a) { (void)a;
    for (;;) { pthread_mutex_lock(&dn_sm); while (dn_swant <= dn_sdone) pthread_cond_wait(&dn_scv, &dn_sm); u64 t = dn_swant; pthread_mutex_unlock(&dn_sm);
        dbs_sync_bg(t); pthread_mutex_lock(&dn_sm); dn_sdone = t; pthread_mutex_unlock(&dn_sm); char one = 1; if (write(dn_spipe[1], &one, 1)) {} }
    return 0;
}
static const char *dn_tcert, *dn_tkey;
static void dn_tls_ca(const char *path) { const char *e = dbtls_client(path); if (e) die("db: TLS: %s: %s", path, e); }
static void dn_usage(void) { die("usage: pure db serve --db DIR [--port P] [--bind ADDR] [--key FILE] [--tls-cert FILE --tls-key FILE] [--tls-ca FILE] [--app FILES... [--config FILE]... [--app-key NAME=FILE]...] [--cluster A,B,C --self B [--sync N] [--failover-ms MS]] | pure db deploy FILES --primary HOST:PORT [--key FILE] [--tls-ca FILE] | pure db replica --db DIR --follow HOST:PORT [--port P] [--bind ADDR] [--key FILE]"); }
/* pure db deploy FILES --primary HOST:PORT [--key FILE] [--tls-ca FILE] */
static int dn_deploy_main(int argc, char **argv) {
    Buf b = { 0 }; u64 n = 0; bput(&b, &n, 8);
    for (int i = 3; i < argc; i++) { if (!strncmp(argv[i], "--", 2) && i + 1 < argc) { if (!strcmp(argv[i], "--primary")) dn_paddr = argv[i + 1]; else if (!strcmp(argv[i], "--key")) dn_load_key(argv[i + 1]); else if (!strcmp(argv[i], "--tls-ca")) dn_tls_ca(argv[i + 1]); else dn_usage(); i++; continue; }
        size_t m; char *t = read_file(argv[i], &m); u64 l = m; bput(&b, &l, 8); bput(&b, t, m); dn_pad(&b); free(t); n++; }
    if (!dn_paddr || !n) dn_usage(); *(u64 *)b.p = n; signal(SIGPIPE, SIG_IGN);
    char err[600]; int fd = dn_dial(dn_paddr, err, sizeof err); if (fd < 0) die("deploy: %s", err); DnHdr h; Buf r = { 0 };
    if (dn_send(fd, DN_CODE, 0, 0, b.p, (u32)b.n) || dn_recv(fd, &h, &r)) die("deploy: %s: connection lost (run it again: a deploy applies whole or not at all)", dn_paddr);
    if (h.type == DN_ERR) die("deploy: %s: %.*s", dn_paddr, (int)strnlen(r.p, r.n), r.p);
    char fx[33]; hex_h(*(H *)r.p, fx);
    if (h.b) fprintf(stderr, "deploy: %s runs the new files: %llu definitions changed; fingerprint %.12s\n", dn_paddr, (unsigned long long)h.a, fx);
    else fprintf(stderr, "deploy: %s already runs these files; fingerprint %.12s\n", dn_paddr, fx);
    dn_close(fd); return 0;
}
static int dbnet_main(int argc, char **argv) {
    if (argc >= 3 && !strcmp(argv[2], "deploy")) return dn_deploy_main(argc, argv);
    if (argc < 3) dn_usage(); int rep = !strcmp(argv[2], "replica"); if (!rep && strcmp(argv[2], "serve")) dn_usage();
    const char *dir = 0, *bind_a = 0, *cl_self = 0; int port = 5433, cl_sync = -1, port_set = 0; char *app[64]; int napp = 0;
    { int k = 3; for (int i = 3; i < argc; i++) { if (!strcmp(argv[i], "--app")) { while (i + 1 < argc && strncmp(argv[i + 1], "--", 2) && napp < 64) app[napp++] = argv[++i]; } else argv[k++] = argv[i]; } argc = k; }
    for (int i = 3; i + 1 < argc; i += 2) { if (!strcmp(argv[i], "--config")) { if (cf_n == 16) die("at most 16 --config files"); cf_files[cf_n++] = argv[i + 1]; continue; }
        if (!strcmp(argv[i], "--app-key")) { mac_add_key(argv[i + 1]); continue; }
        if (!strcmp(argv[i], "--cluster")) { char *l = strdup(argv[i + 1]); for (char *t = strtok(l, ","); t && dn_ncl < 16; t = strtok(0, ",")) dn_cl[dn_ncl++] = t; continue; }
        if (!strcmp(argv[i], "--self")) { cl_self = argv[i + 1]; continue; } if (!strcmp(argv[i], "--sync")) { cl_sync = atoi(argv[i + 1]); continue; }
        if (!strcmp(argv[i], "--failover-ms")) { dn_fail_s = atoi(argv[i + 1]) / 1e3; if (dn_fail_s < 0.2) dn_fail_s = 0.2; continue; }
        if (!strcmp(argv[i], "--tls-cert")) { dn_tcert = argv[i + 1]; continue; } if (!strcmp(argv[i], "--tls-key")) { dn_tkey = argv[i + 1]; continue; }
        if (!strcmp(argv[i], "--tls-ca")) { dn_tls_ca(argv[i + 1]); continue; } if (!strcmp(argv[i], "--db")) dir = argv[i + 1]; else if (!strcmp(argv[i], "--port")) { port = atoi(argv[i + 1]); port_set = 1; }
        else if (!strcmp(argv[i], "--bind")) bind_a = argv[i + 1]; else if (!strcmp(argv[i], "--key")) dn_load_key(argv[i + 1]); else if (!strcmp(argv[i], "--follow")) dn_faddr = argv[i + 1]; else dn_usage(); }
    if (dn_ncl) { if (rep || dn_faddr || !cl_self) die("db: --cluster A,B,C needs --self (one of them) and pure db serve, not --follow");
        for (int i = 0; i < dn_ncl; i++) if (!strcmp(dn_cl[i], cl_self)) dn_self = i; if (dn_self < 0) die("db: --self %s is not in --cluster", cl_self);
        dn_syncn = cl_sync >= 0 ? cl_sync : dn_ncl / 2; if (dn_syncn > dn_ncl - 1) die("db: --sync %d: a cluster of %d has %d other members", dn_syncn, dn_ncl, dn_ncl - 1);
        if (!port_set) { const char *c = strrchr(cl_self, ':'); if (c) port = atoi(c + 1); } dn_faddr = "the primary"; rep = 1; }
    if (!dir || (rep && !dn_faddr) || (rep && napp && !dn_ncl)) dn_usage(); dn_rep = rep;
    if (napp) { load_files(app, napp); double tc; compile_all(0, &tc); pack_flush(); mac_serving = 1; dn_app = 1; dn_fp = dn_fingerprint(files_version(ld_fh, ld_n));
        struct sigaction sa = { 0 }; sa.sa_handler = dn_trap_sig; sa.sa_flags = SA_NODEFER; sigaction(SIGILL, &sa, 0); sigaction(SIGTRAP, &sa, 0); sigaction(SIGSEGV, &sa, 0);
        fprintf(stderr, "pure db: runs conflicting transactions of %d files itself (%d defs compiled in %.1f ms)\n", napp, nall, tc * 1e3); }
    if (!dn_tcert != !dn_tkey) die("db: --tls-cert and --tls-key go together");
    if (dn_tcert) { const char *e = dbtls_server(dn_tcert, dn_tkey); if (e) die("db: TLS: %s", e); }
    if (!bind_a) bind_a = dn_haskey ? "0.0.0.0" : "127.0.0.1";
    struct in_addr ba; if (inet_pton(AF_INET, bind_a, &ba) != 1) die("db: --bind %s: an IPv4 address", bind_a);
    if (!dn_haskey && (ntohl(ba.s_addr) >> 24) != 127) die("db: listening beyond loopback needs --key FILE (a shared secret every client presents)");
    if (dn_ncl && ba.s_addr != htonl(INADDR_ANY)) { dn_src.sin_family = AF_INET; dn_src.sin_addr = ba; dn_src_on = 1; }
    signal(SIGPIPE, SIG_IGN); struct sigaction st = { 0 }; st.sa_handler = dn_stop_sig; sigaction(SIGTERM, &st, 0); sigaction(SIGINT, &st, 0);
    if (rep && !dn_ncl) { char p[4200]; struct stat sb; snprintf(p, sizeof p, "%s/data", dir); if (stat(p, &sb)) dn_bootstrap(dn_faddr, dir); }
    if (dn_ncl) { char p[4200], q[4200], l[1024] = "", err[600]; size_t o = 0; struct stat sb; snprintf(p, sizeof p, "%s/data", dir); snprintf(q, sizeof q, "%s/data.stale", dir);
        for (int i = 0; i < dn_ncl; i++) if (i != dn_self) o += snprintf(l + o, sizeof l - o, "%s%s", o ? "," : "", dn_cl[i]); if (!strchr(l, ',')) strcat(l, ",");
        /* no copy yet: one from the primary; a fresh cluster (no primary, nothing set aside) starts empty and elects one */
        for (int i = 0; stat(p, &sb); i++) { dn_conn_ms = 500; int fd = dn_dial(l, err, sizeof err); dn_conn_ms = 3000; if (fd >= 0) { dn_close(fd); dn_bootstrap(l, dir); break; }
            if (i >= 4 && stat(q, &sb)) break; if (i == 4) fprintf(stderr, "pure db: %s was set aside; waiting for a primary to copy from\n", q); usleep(500000); } }
    dbstore_open(dir, 0, 1, 0, 0); dn_ep = ev_open();
    if (dn_ncl) { dn_cl_load(); dn_heard = now(); srand((unsigned)getpid() ^ (unsigned)(now() * 1e6)); dn_jit = (rand() % 1000) * dn_fail_s / 2000.0; }
    dn_ls = os_listen_socket(); int one = 1; setsockopt(dn_ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr = ba };
    if (bind(dn_ls, (struct sockaddr *)&a, sizeof a) || listen(dn_ls, 1024)) die("db: cannot listen on %s:%d", bind_a, port);
    ev_add(dn_ep, dn_ls, OS_IN, 0);
    if (rep && !dn_ncl) dn_upstream();
    static DnC dn_sc; if (!rep || dn_ncl) { if (pipe(dn_spipe)) die("db: pipe"); os_nonblock(dn_spipe[0]); ev_add(dn_ep, dn_spipe[0], OS_IN, &dn_sc);
        sigset_t all, old; sigfillset(&all); pthread_sigmask(SIG_BLOCK, &all, &old); pthread_t t; if (pthread_create(&t, 0, dn_sync_main, 0)) die("db: cannot start the sync thread"); pthread_sigmask(SIG_SETMASK, &old, 0); }
    if (dn_ncl) fprintf(stderr, "pure db: member %s of %d (commits wait for %d more, %d votes elect) on %s:%d at commit %llu, term %llu%s%s\n", dn_cl[dn_self], dn_ncl, dn_syncn, dn_votes_needed(), bind_a, port, (unsigned long long)dbs->seq, (unsigned long long)dn_term, dn_haskey ? ", clients authenticate with --key" : "", dbtls_on_server() ? ", TLS 1.3" : ""); else
    fprintf(stderr, "pure db: %s %s on %s:%d at commit %llu%s%s\n", rep ? "replica of" : "primary", rep ? dn_faddr : dir, bind_a, port, (unsigned long long)dbs->seq, dn_haskey ? ", clients authenticate with --key" : "", dbtls_on_server() ? ", TLS 1.3" : "");
    OsEvent evs[256];
    for (;;) { if (dn_stop) { dbs_shutdown(); fprintf(stderr, "pure db: stopped at commit %llu (%llu commits, %llu conflicts, %llu rerun here)\n", (unsigned long long)dbs->seq, (unsigned long long)dn_ncommit, (unsigned long long)dn_nconflict, (unsigned long long)dn_nrerun); return 0; }
        int k = ev_wait_ms(dn_ep, evs, 256, dn_ncl ? 20 : dn_holder ? 10 : -1); if (k < 0) { if (errno == EINTR) continue; die("db: waiting for events"); }
        for (int i = 0; i < k; i++) { DnC *c = ev_ptr(&evs[i]);
            if (c == &dn_sc) { char b[256]; while (read(dn_spipe[0], b, sizeof b) > 0) {} continue; } /* a sync finished: its answers go below */
            if (!c) { for (;;) { int fd = os_accept(dn_ls); if (fd < 0) break; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one); os_nosigpipe(fd);
                    if (fd >= DN_MAXFD) { close(fd); continue; } if (dbtls_on_server()) dn_ssl[fd] = dbtls_accept(fd);
                    DnC *n = dn_add(fd); rand_bytes(n->chal, 32); dn_answer(n, DN_CHAL, DN_VER, 0, n->chal, 32); } continue; }
            if (c->dead) continue;
            if (c->conning && ev_out(&evs[i])) { c->conning = 0; int so = 0; socklen_t sl = sizeof so; if (getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &so, &sl) || so) { c->dead = 1; continue; }
                if (dn_ssl[c->fd]) dbtls_kick(dn_ssl[c->fd]); if (c->out.n == c->sent) { ev_mod(dn_ep, c->fd, OS_IN, c); c->wout = 0; } }
            else if (ev_out(&evs[i]) && dn_flush(c) < 0) { c->dead = 1; continue; }
            if (!(ev_bits(&evs[i]) & (EV_IN | EV_HUP))) continue;
            int r = dn_read(c); dn_frames(c); if (r < 0 && !c->dead) c->dead = 1; }
        if (dn_holder && now() - dn_held_at > dn_hold_lim) dn_holder = 0; /* a holder that went quiet */
        for (int pass = 0; pass < 2 && !dn_holder; pass++) for (int i = 0; i < dn_nc && !dn_holder; i++) { DnC *c = dn_cs[i]; /* waiters in order, then held commits */
            if (c->dead) continue; if (!pass && c->wlock) { dn_grant(c); dn_frames(c); } else if (pass && c->held) dn_frames(c); }
        if (dn_ncl) dn_cl_turn();
        /* group commit: one fdatasync for every commit this turn answers, before any answer leaves */
        u64 mx = 0; for (int i = 0; i < dn_nc; i++) if (dn_cs[i]->need > mx) mx = dn_cs[i]->need;
        if (!dn_rep && mx > __atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE)) { pthread_mutex_lock(&dn_sm); int idle = dn_swant <= dn_sdone; if (!idle && mx > dn_swant) { dn_swant = mx; pthread_cond_signal(&dn_scv); } pthread_mutex_unlock(&dn_sm);
            if (idle) dbs_sync(mx); }
        u64 top = dn_top(); int j = 0;
        for (int i = 0; i < dn_nc; i++) { DnC *c = dn_cs[i];
            if (c->sub && !c->dead) dn_feed(c);
            if (c->dead != 1 && c->need <= top) { c->need = 0; if (dn_flush(c) < 0) c->dead = 1; }
            if (c->dead == 2 && c->out.n == c->sent) c->dead = 1;
            if (c->dead == 1) { if (c == dn_upc) { dn_upc = 0; fprintf(stderr, "pure db: lost %s at commit %llu\n", dn_faddr, (unsigned long long)dbs->seq); } dn_free(c); continue; }
            dn_cs[j++] = c; }
        dn_nc = j; if (dn_rep && !dn_upc) { if (dn_ncl) dn_upstream_cl(); else dn_upstream(); } }
}
