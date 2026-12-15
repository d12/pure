/* Operations for `pure serve` (#included by host.c before the event loop; docs/deploy.md): what a server needs to run
 * unattended, none of it about a protocol.
 *   - Stopping: SIGTERM stops accepting, answers every message already received (and waits for its commit to be durable),
 *     closes idle connections, then exits; --drain-ms N is the longest that takes (default 10000).  The first worker
 *     forwards the signal, waits for the others and writes the one checkpoint, so a restart replays nothing.
 *   - Supervision: workers share the database's heap and locks, so a worker that dies (a fault outside a call, an OOM
 *     kill) may have died holding them.  Nothing in that heap is trusted afterwards: the first worker stops every worker
 *     and exits 70, and the service manager starts the server again, which recovers from the file as after any crash.
 *     Workers die with the first worker (PR_SET_PDEATHSIG), so no orphan keeps serving an abandoned heap.
 *   - Limits: --max-conns N per worker (default: what RLIMIT_NOFILE leaves after a reserve); running out of
 *     descriptors pauses accepting for 100 ms instead of spinning on a listener that stays readable; --idle-ms N closes a
 *     connection with nothing in flight after N ms without a byte (default 60000; connections holding live state or
 *     topics are exempt: the program owns their liveness); --read-ms N closes a connection whose message has not
 *     arrived whole N ms after its first byte, or that stalls N ms while its body is spooled (default 30000), so
 *     trickling clients cannot hold every slot.
 *   - Takeover: --takeover starts a server beside a running one (SO_REUSEPORT on the same ports), tells the old one to
 *     stop (the pid in --pid-file, by default DIR/serve.pid), waits for the database lock and serves; the old one's
 *     queued connections move to the new listeners (net.ipv4.tcp_migrate_req=1) or are accepted before it closes.
 *     The command returns once the new server answers, so `systemctl reload` is a restart without refused connections.
 *   - Health and metrics: workers publish their counters in shared memory; the health port reports the server's totals
 *     and --metrics FILE is rewritten every 5 s in the Prometheus text format (for node_exporter's textfile collector or
 *     any agent that reads files), so the core serves no metrics protocol of its own. */
#include <sys/resource.h>
#include <sys/wait.h>
#if defined(__linux__)
#include <sys/prctl.h>
#include <sys/un.h>
#endif
typedef struct { u64 calls, traps, accepted, open, idle_closed, slow_closed, paused, answers, lat[32]; double beat; pid_t pid; int stopping; u64 ver, vbad, code, heap, swaps, cache, pad[2]; } HstStat; /* ver: the first 8 bytes of the live version; vbad: the files on disk were refused (--swap); code, heap: bytes (once a second) */
static HstStat *hst_stats, hst_stat1; static int hst_nw = 1;
static HstStat *hst_me(void) { return hst_stats ? &hst_stats[dbs_w] : &hst_stat1; }
static Conn *hst_conns; static int hst_nconns, hst_max_conns = -1, hst_idle_ms = 60000, hst_read_ms = 30000, hst_drain_ms = 10000;
static int hst_draining, hst_acc_off, hst_acc_fds, hst_ls = -1; static double hst_drain_end, hst_acc_at, hst_sweep_t, hst_tnow, hst_fd_said, hst_met_t, hst_mem_t;
static pid_t *hst_pids; static volatile sig_atomic_t hst_chld; static const char *hst_pidfile, *hst_metrics; static char hst_pidbuf[4200]; static int hst_takeover;
static void hst_chld_sig(int sig) { (void)sig; hst_chld = 1; }
static void hst_link(Conn *c) { c->nx = hst_conns; c->pv = 0; if (hst_conns) hst_conns->pv = c; hst_conns = c; hst_nconns++; hst_me()->open = hst_nconns; }
static void hst_unlink(Conn *c) { if (c->pv) c->pv->nx = c->nx; else if (hst_conns == c) hst_conns = c->nx; else return; if (c->nx) c->nx->pv = c->pv; c->nx = c->pv = 0; hst_nconns--; hst_me()->open = hst_nconns; }
/* an answer left: the time from its message's first byte, durable wait included, in a power-of-two microsecond bucket */
static void hst_answered(Conn *c) { if (!c->at0) return; double us = (hst_tnow - c->at0) * 1e6; c->at0 = 0; int b = 0; while (b < 31 && us >= (double)(2ULL << b)) b++; HstStat *s = hst_me(); s->lat[b]++; s->answers++; }
static void hst_acc_pause(int ep, int fds) {
    if (!hst_acc_off && hst_ls >= 0) { ev_mod(ep, hst_ls, 0, 0); hst_acc_off = 1; hst_me()->paused++; } hst_acc_fds = fds; hst_acc_at = hst_tnow + (fds ? 0.1 : 0);
    if (fds && hst_tnow - hst_fd_said > 10) { hst_fd_said = hst_tnow; fprintf(stderr, "pure serve: worker %d is out of file descriptors at %d connections; accepting again in 100 ms (raise LimitNOFILE or lower --max-conns)\n", dbs_w, hst_nconns); } }
static void hst_acc_resume(int ep) { if (!hst_acc_off || hst_draining || hst_ls < 0 || hst_tnow < hst_acc_at || (hst_max_conns > 0 && hst_nconns >= hst_max_conns)) return; ev_mod(ep, hst_ls, OS_IN, 0); hst_acc_off = 0; }
static void hst_accept(int ep, int ls) {
    for (;;) { if (hst_max_conns > 0 && hst_nconns >= hst_max_conns) { hst_acc_pause(ep, 0); return; }
        int fd = os_accept(ls); if (fd < 0) { if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) hst_acc_pause(ep, 1); return; }
        int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        Conn *c = xcalloc(1, sizeof *c); c->fd = fd; c->last = hst_tnow; hst_peer(fd, c->peer, sizeof c->peer); ev_add(ep, fd, OS_IN, c); hst_link(c); hst_me()->accepted++; }
}
static int hst_busy(Conn *c) { return c->rdy || c->flow || c->dnwait || c->parked || c->nout || c->ntl; }
/* once a second, and every turn while stopping: close what is idle too long, slow, or (stopping) idle at all */
static void hst_sweep(int ep) {
    if (!hst_draining && hst_tnow - hst_sweep_t < 1) return; hst_sweep_t = hst_tnow; HstStat *s = hst_me();
    for (Conn *c = hst_conns, *n; c; c = n) { n = c->nx; if (hst_busy(c)) continue;
        if (c->nin || c->sp) { if (hst_read_ms > 0 && (hst_tnow - (c->sp ? c->last : c->t0 ? c->t0 : c->last)) * 1e3 > hst_read_ms) { s->slow_closed++; conn_free(ep, c); } continue; }
        if (hst_draining && (c->served || hst_tnow - c->last > 1)) { conn_free(ep, c); continue; } /* a connection accepted just now has a second to send its message */
        if (hst_idle_ms > 0 && !c->nsub && !c->st && (hst_tnow - c->last) * 1e3 > hst_idle_ms) { s->idle_closed++; conn_free(ep, c); } }
}
static void hst_pid_write(void) { if (!hst_pidfile) return; char t[4300]; snprintf(t, sizeof t, "%s.new", hst_pidfile); FILE *f = fopen(t, "w"); if (!f) { fprintf(stderr, "pure serve: cannot write %s\n", t); return; }
    fprintf(f, "%d\n", getpid()); fclose(f); if (rename(t, hst_pidfile)) fprintf(stderr, "pure serve: cannot write %s\n", hst_pidfile); }
static pid_t hst_pid_read(void) { if (!hst_pidfile) return 0; FILE *f = fopen(hst_pidfile, "r"); if (!f) return 0; int p = 0; if (fscanf(f, "%d", &p) != 1) p = 0; fclose(f); return p > 1 ? p : 0; }
/* systemd's readiness protocol (Type=notify): one datagram to $NOTIFY_SOCKET; MAINPID moves the service to a takeover */
static void hst_notify(const char *msg) {
#if defined(__linux__)
    const char *e = getenv("NOTIFY_SOCKET"); if (!e || !*e || strlen(e) >= sizeof(((struct sockaddr_un *)0)->sun_path)) return;
    struct sockaddr_un a = { .sun_family = AF_UNIX }; memcpy(a.sun_path, e, strlen(e)); if (a.sun_path[0] == '@') a.sun_path[0] = 0;
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0); if (fd < 0) return;
    if (sendto(fd, msg, strlen(msg), MSG_NOSIGNAL, (struct sockaddr *)&a, offsetof(struct sockaddr_un, sun_path) + strlen(e)) < 0) fprintf(stderr, "pure serve: cannot notify the service manager\n"); close(fd);
#else
    (void)msg;
#endif
}
static void hst_kill_all(int sig) { for (int w = 1; w < hst_nw; w++) if (hst_pids[w] > 0) kill(hst_pids[w], sig); if (dn_fpid > 0) kill(dn_fpid, sig); }
/* the first worker: a worker (or the copy's follower) that exits while nothing asked it to stop takes the server down */
static void hst_reap(void) {
    if (dbs_w || !hst_pids) return; hst_chld = 0;
    for (int w = 0; w <= hst_nw; w++) { pid_t p = w == hst_nw ? dn_fpid : w ? hst_pids[w] : 0; if (p <= 0) continue; int st; if (waitpid(p, &st, WNOHANG) != p) continue;
        if (w == hst_nw) dn_fpid = 0; else hst_pids[w] = 0; if (hst_draining) continue;
        char why[64]; if (WIFSIGNALED(st)) snprintf(why, sizeof why, "was killed by signal %d", WTERMSIG(st)); else snprintf(why, sizeof why, "exited with status %d", WEXITSTATUS(st));
        fprintf(stderr, "pure serve: %s %d %s; the database heap it shared cannot be trusted, so every worker stops and the server exits 70 to be restarted (recovery replays the file)\n", w == hst_nw ? "the copy's follower" : "worker", (int)p, why);
        hst_kill_all(SIGKILL); _exit(70); }
}
static void hst_finish(int cut) {
    if (cut) fprintf(stderr, "pure serve: worker %d cut %d connections at the end of --drain-ms\n", dbs_w, cut);
    lg_turn();
    if (dbs_w == 0 && hst_pids) { double end = now() + 5; for (;;) { int left = 0; for (int w = 1; w < hst_nw; w++) if (hst_pids[w] > 0) { if (waitpid(hst_pids[w], 0, WNOHANG) == hst_pids[w]) hst_pids[w] = 0; else left++; }
            if (!left) break; if (now() > end) { fprintf(stderr, "pure serve: %d workers did not stop: killed\n", left); hst_kill_all(SIGKILL); break; } usleep(5000); } }
    if ((hst_dbon || tk_on()) && !dn_paddr && dbs_w == 0) dbs_shutdown(); /* after every worker stopped committing: one checkpoint, and a restart replays nothing */
    if (dbs_w == 0 && hst_pidfile && hst_pid_read() == getpid()) unlink(hst_pidfile);
    _exit(0);
}
static void hst_drain_begin(int ep) {
    hst_draining = 1; hst_drain_end = hst_tnow + hst_drain_ms / 1e3; hst_me()->stopping = 1;
    if (hst_ls >= 0) { if (!hst_acc_off) hst_accept(ep, hst_ls); ev_del(ep, hst_ls); close(hst_ls); hst_ls = -1; } /* what the kernel queued for this socket is served; later connections go to the other listeners */
    if (hst_health >= 0) { ev_del(ep, hst_health); close(hst_health); hst_health = -1; }
    if (dbs_w == 0 && hst_pids) hst_kill_all(SIGTERM);
    fprintf(stderr, "pure serve: worker %d (pid %d) stopping: %d connections, up to %d ms\n", dbs_w, getpid(), hst_nconns, hst_drain_ms);
}
/* each turn while stopping: done once no connection has anything in flight and no tick runs */
static void hst_drain_turn(int ep) {
    hst_sweep(ep); if (!hst_conns && !tk_live) hst_finish(0);
    if (hst_tnow > hst_drain_end) { int n = 0; for (Conn *c = hst_conns, *x; c; c = x) { x = c->nx; conn_free(ep, c); n++; } hst_finish(n); }
}
static void hst_metrics_write(void);
/* --swap (docs/deploy-aws.md): the deploy points the files' paths at a new release and sends SIGHUP to the server; the
 * first worker passes it on, and each worker, between two calls, applies the files exactly as a --reload save (only
 * changed forms parsed, changed definitions installed all or none, slots patched).  No polling, no file events, and no
 * request can make it look.  Its live version (or a rejection) goes into its shared stats, so the health port can say
 * when every worker is at the new version.  --files directories under the release are looked at again once the code is in. */
static void fs_rescan_now(void);
static void rl_swap_turn(void) {
    if (rl_on != 2 || !rl_hup) return; rl_hup = 0;
    if (dbs_w == 0 && hst_pids) for (int w = 1; w < hst_nw; w++) if (hst_pids[w] > 0) kill(hst_pids[w], SIGHUP);
    rl_check(1); /* worker 0 logs "reloaded VERSION" or "rejected VERSION (why)" */
    if (!rl_bad) fs_rescan_now(); /* the release's --files (a front end) move with its code, never ahead of it; old entries stay findable by hash */
}
static void hst_turn(int ep) {
    HstStat *s = hst_me(); s->beat = hst_tnow; s->calls = hst_calls; s->traps = hst_traps;
    if (hst_chld) hst_reap();
    if (!hst_draining) rl_swap_turn(); s->ver = rl_live.a; s->vbad = rl_bad; s->swaps = rl_reloads;
    if (hst_tnow - hst_mem_t >= 1) { hst_mem_t = hst_tnow; s->code = code_used; s->heap = os_heap_bytes(); s->cache = memo_bytes; } /* code only grows (a swap appends): the metrics show by how much */
    if (hst_stop && !hst_draining) hst_drain_begin(ep);
    if (hst_draining) { hst_drain_turn(ep); return; }
    hst_acc_resume(ep); hst_sweep(ep);
    if (hst_metrics && dbs_w == 0 && hst_tnow - hst_met_t >= 5) { hst_met_t = hst_tnow; hst_metrics_write(); }
}
static int hst_wait_cap(int ms) { int cap = hst_draining ? 20 : hst_acc_off && hst_acc_fds ? 100 : 1000; return ms < 0 || ms > cap ? cap : ms; }
/* the server's totals over its workers, for the health port and the metrics file */
static HstStat hst_total(int *alive, int *stuck) {
    HstStat t = { 0 }; *alive = *stuck = 0; double tn = now();
    for (int w = 0; w < (hst_stats ? hst_nw : 1); w++) { HstStat *s = hst_stats ? &hst_stats[w] : &hst_stat1; if (!s->pid || (w && hst_stats && kill(s->pid, 0))) continue; (*alive)++; if (tn - s->beat > 5) (*stuck)++;
        t.calls += s->calls; t.traps += s->traps; t.accepted += s->accepted; t.open += s->open; t.idle_closed += s->idle_closed; t.slow_closed += s->slow_closed; t.paused += s->paused; t.answers += s->answers;
        t.code += s->code; t.heap += s->heap; t.cache += s->cache; if (s->swaps > t.swaps) t.swaps = s->swaps;
        for (int b = 0; b < 32; b++) t.lat[b] += s->lat[b]; }
    return t;
}
static double hst_quantile(HstStat *t, double q) { if (!t->answers) return 0; u64 k = (u64)(q * t->answers), a = 0; for (int b = 0; b < 32; b++) { a += t->lat[b]; if (a > k) return (double)(2ULL << b); } return (double)(2ULL << 31); }
static const char *hst_swap_state(void) { int pend = 0; u64 v = rl_live.a; double tn = now(); /* --swap: whether every live worker is at this worker's version */
    for (int w = 0; w < (hst_stats ? hst_nw : 1); w++) { HstStat *s = hst_stats ? &hst_stats[w] : &hst_stat1; if (!s->pid || (w && hst_stats && kill(s->pid, 0)) || tn - s->beat > 5) continue;
        if (s->vbad) return "rejected"; if (s->ver != v) pend = 1; }
    return rl_hup ? "pending" : pend ? "pending" : "ok"; }
static int hst_health_head(char *b, int cap) { int alive, stuck; HstStat t = hst_total(&alive, &stuck);
    return snprintf(b, cap, "%s pid %d workers %d/%d stuck %d connections %llu served %llu answered %llu p50-us %.0f p99-us %.0f idle-closed %llu slow-closed %llu accept-paused %llu", alive == hst_nw && !stuck ? "ok" : "degraded", getpid(), alive, hst_nw, stuck,
        (unsigned long long)t.open, (unsigned long long)t.calls, (unsigned long long)t.answers, hst_quantile(&t, .5), hst_quantile(&t, .99), (unsigned long long)t.idle_closed, (unsigned long long)t.slow_closed, (unsigned long long)t.paused); }
static void hst_metrics_write(void) {
    int alive, stuck; HstStat t = hst_total(&alive, &stuck); static Buf m; m.n = 0; char l[512]; int n;
#define MET(name, type, help, fmt, ...) do { n = snprintf(l, sizeof l, "# HELP pure_" name " " help "\n# TYPE pure_" name " " type "\npure_" name " " fmt "\n", __VA_ARGS__); bput(&m, l, n); } while (0)
    MET("workers", "gauge", "Workers running.", "%d", alive); MET("workers_stuck", "gauge", "Workers whose event loop has not turned for 5 s.", "%d", stuck);
    MET("connections", "gauge", "Open connections.", "%llu", (unsigned long long)t.open); MET("accepted_total", "counter", "Connections accepted.", "%llu", (unsigned long long)t.accepted);
    MET("calls_total", "counter", "Calls of the entry.", "%llu", (unsigned long long)t.calls); MET("traps_total", "counter", "Calls that trapped.", "%llu", (unsigned long long)t.traps);
    MET("closed_idle_total", "counter", "Connections closed after --idle-ms.", "%llu", (unsigned long long)t.idle_closed); MET("closed_slow_total", "counter", "Connections closed after --read-ms.", "%llu", (unsigned long long)t.slow_closed);
    MET("accept_paused_total", "counter", "Times accepting paused (--max-conns or out of descriptors).", "%llu", (unsigned long long)t.paused);
    MET("code_bytes", "gauge", "Machine code installed, summed over the workers (only grows: each swap appends what it compiled).", "%llu", (unsigned long long)t.code);
    MET("heap_bytes", "gauge", "malloc'd bytes in use, summed over the workers (0 where the C library cannot say).", "%llu", (unsigned long long)t.heap);
    MET("cache_bytes", "gauge", "Bytes held by cached functions, summed over the workers (part of heap_bytes; at most --cache-mb per worker).", "%llu", (unsigned long long)t.cache);
    MET("swaps_total", "counter", "Releases swapped in since the server started (--swap).", "%llu", (unsigned long long)t.swaps);
    MET("log_dropped_total", "counter", "Log lines dropped by --log-rate (this worker).", "%llu", (unsigned long long)lg_dropped);
    if (hst_dbon) { DbSnap v = dbs_snap(); dbs_unpin(); MET("db_commit", "gauge", "Latest commit.", "%llu", (unsigned long long)v.seq); MET("db_durable", "gauge", "Latest durable commit.", "%llu", (unsigned long long)__atomic_load_n(&dbs->durable, __ATOMIC_ACQUIRE));
        if (dbs_file) { struct stat st; MET("db_file_bytes", "gauge", "Database file length.", "%llu", (unsigned long long)dbs->end); MET("db_disk_bytes", "gauge", "Database file blocks on disk.", "%llu", (unsigned long long)(fstat(dbsf.fd, &st) ? 0 : st.st_blocks * 512)); MET("db_live_bytes", "gauge", "Live bytes in the database file.", "%llu", (unsigned long long)dbs->live); } }
#undef MET
    n = snprintf(l, sizeof l, "# HELP pure_answer_seconds From a message's first byte to its answer leaving, durable wait included.\n# TYPE pure_answer_seconds histogram\n"); bput(&m, l, n);
    u64 a = 0; for (int b = 0; b < 32; b++) { a += t.lat[b]; n = snprintf(l, sizeof l, "pure_answer_seconds_bucket{le=\"%g\"} %llu\n", (double)(2ULL << b) * 1e-6, (unsigned long long)a); bput(&m, l, n); }
    n = snprintf(l, sizeof l, "pure_answer_seconds_bucket{le=\"+Inf\"} %llu\npure_answer_seconds_count %llu\n", (unsigned long long)t.answers, (unsigned long long)t.answers); bput(&m, l, n);
    char tmp[4300]; snprintf(tmp, sizeof tmp, "%s.new", hst_metrics); int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, m.p, m.n) != (ssize_t)m.n || rename(tmp, hst_metrics)) { static double said; if (hst_tnow - said > 60) { said = hst_tnow; fprintf(stderr, "pure serve: cannot write %s\n", hst_metrics); } }
    if (fd >= 0) close(fd);
}
/* before the fork: the shared counters, the listeners (one per worker), the descriptor budget and signals */
static int *hst_lss, *hst_hss; static int srv_listen(int port);
static void hst_ops_setup(int workers, int port, int hport) {
    hst_nw = workers; hst_stats = mmap(NULL, workers * sizeof(HstStat), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0); if (hst_stats == MAP_FAILED) die("serve: mmap");
    hst_pids = xcalloc(workers, sizeof(pid_t)); hst_pids[0] = getpid();
    if (hst_max_conns < 0) { struct rlimit r; if (!getrlimit(RLIMIT_NOFILE, &r) && r.rlim_cur != RLIM_INFINITY && r.rlim_cur > 256) { if (r.rlim_cur < r.rlim_max && r.rlim_max != RLIM_INFINITY) { r.rlim_cur = r.rlim_max; setrlimit(RLIMIT_NOFILE, &r); getrlimit(RLIMIT_NOFILE, &r); }
            hst_max_conns = (int)(r.rlim_cur > 1 << 30 ? 1 << 30 : r.rlim_cur) - 128 - 2 * workers; } else hst_max_conns = 0; } /* the rest of the descriptors: database, blobs, logs, outgoing calls */
    struct sigaction sc = { 0 }; sc.sa_handler = hst_chld_sig; sigaction(SIGCHLD, &sc, 0); /* no SA_RESTART: the wait returns EINTR */
#if defined(__APPLE__)
    int n = 1;
#else
    int n = workers;
#endif
    hst_lss = xcalloc(n, sizeof(int)); hst_hss = xcalloc(n, sizeof(int)); for (int w = 0; w < n; w++) { hst_lss[w] = srv_listen(port); hst_hss[w] = hport ? srv_listen(hport) : -1; }
}
/* after the fork: this worker keeps its own listeners only, so a worker that dies takes its queue out of the group */
static void hst_ops_forked(void) {
#if defined(__APPLE__)
    hst_ls = hst_lss[0]; hst_health = hst_hss[0]; /* BSD SO_REUSEPORT hands every connection to one socket: the workers share this one */
#else
    for (int w = 0; w < hst_nw; w++) if (w != dbs_w) { close(hst_lss[w]); if (hst_hss[w] >= 0) close(hst_hss[w]); }
    hst_ls = hst_lss[dbs_w]; hst_health = hst_hss[dbs_w];
    if (dbs_w) { prctl(PR_SET_PDEATHSIG, SIGKILL); if (getppid() != hst_pids[0]) _exit(0); } /* the first worker is gone: so is the heap's keeper */
#endif
    hst_me()->pid = getpid(); hst_me()->beat = now();
}
/* --takeover: the old server stops once this one is listening; this process returns when the new server answers (or failed) */
static int hst_ready_fd = -1;
static void hst_takeover_fork(void) {
    int p[2]; if (pipe(p)) die("serve: pipe"); pid_t k = fork(); if (k < 0) die("serve: fork");
    if (k) { close(p[1]); char c = 0; int told = 0; for (;;) { ssize_t r = read(p[0], &c, 1); if (r < 0 && errno == EINTR) continue; if (r == 1 && c == 'R') _exit(0); if (r == 1) { told = 1; continue; } break; }
        fprintf(stderr, "pure serve: the new server did not start; the old one %s\n", told ? "was told to stop" : "keeps serving"); _exit(1); }
    close(p[0]); hst_ready_fd = p[1]; setsid();
}
static void hst_takeover_stop_old(void) {
    pid_t old = hst_pid_read(); if (old && old != getpid() && !kill(old, SIGTERM)) { fprintf(stderr, "pure serve: taking over from pid %d\n", (int)old); if (hst_ready_fd >= 0 && write(hst_ready_fd, "S", 1)) {} }
    else fprintf(stderr, "pure serve: --takeover found no running server%s%s\n", hst_pidfile ? " in " : "", hst_pidfile ? hst_pidfile : "");
}
static void hst_ready(void) {
    hst_pid_write(); char m[64]; snprintf(m, sizeof m, "MAINPID=%d\nREADY=1\n", getpid()); hst_notify(m);
    if (hst_ready_fd >= 0) { if (write(hst_ready_fd, "R", 1)) {} close(hst_ready_fd); hst_ready_fd = -1; }
}
