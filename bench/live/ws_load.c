/* WebSocket fan-out load: N subscribers over T topics on bench/live/app.pure (or any app with /sub/K and /pub/K).
 *   ws_load PORT N T PUBS MODE      MODE lat: publish, wait until every subscriber of the topic has the value, repeat
 *                                        tput: keep up to 64 publishes in flight, count frames until all are up to date
 * cc -O2 -o build/ws_load bench/live/ws_load.c */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
typedef struct { int fd, topic; long last; char buf[4096]; int n; } C;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static int dial(int port) { int fd = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) }; a.sin_addr.s_addr = htonl(0x7f000001);
    if (connect(fd, (struct sockaddr *)&a, sizeof a)) { perror("connect"); exit(1); } int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one); return fd; }
static int cmpd(const void *a, const void *b) { double x = *(double *)a, y = *(double *)b; return x < y ? -1 : x > y; }
int main(int argc, char **argv) {
    if (argc < 6) { fprintf(stderr, "ws_load PORT N T PUBS lat|tput\n"); return 2; }
    int port = atoi(argv[1]), n = atoi(argv[2]), nt = atoi(argv[3]), pubs = atoi(argv[4]), lat = !strcmp(argv[5], "lat");
    C *cs = calloc(n, sizeof *cs); double t0 = now();
    for (int i = 0; i < n; i++) { C *c = &cs[i]; c->fd = dial(port); c->topic = i % nt; char rq[512];
        int k = snprintf(rq, sizeof rq, "GET /sub/%d HTTP/1.1\r\nhost: x\r\nupgrade: websocket\r\nconnection: Upgrade\r\nsec-websocket-version: 13\r\nsec-websocket-key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n", c->topic);
        if (write(c->fd, rq, k) != k) { perror("write"); return 1; } }
    for (int i = 0; i < n; i++) { C *c = &cs[i]; int m = 0; char b[1024]; /* the 101 */
        while (!(m >= 4 && strstr(b, "\r\n\r\n"))) { int r = read(c->fd, b + m, sizeof b - 1 - m); if (r <= 0) { fprintf(stderr, "handshake %d failed\n", i); return 1; } m += r; b[m] = 0; }
        if (strncmp(b, "HTTP/1.1 101", 12)) { fprintf(stderr, "no 101: %.40s\n", b); return 1; }
        fcntl(c->fd, F_SETFL, O_NONBLOCK); }
    printf("connected %d WebSockets in %.2f s\n", n, now() - t0); fflush(stdout);
    if (getenv("HOLD")) { sleep(atoi(getenv("HOLD"))); }
    int ep = epoll_create1(0); for (int i = 0; i < n; i++) { struct epoll_event e = { .events = EPOLLIN, .data.u32 = i }; epoll_ctl(ep, EPOLL_CTL_ADD, cs[i].fd, &e); }
    int pf = dial(port); fcntl(pf, F_SETFL, O_NONBLOCK); struct epoll_event pe = { .events = EPOLLIN, .data.u32 = 0xffffffff }; epoll_ctl(ep, EPOLL_CTL_ADD, pf, &pe);
    long *want = calloc(nt, sizeof *want); int *behind = calloc(nt, sizeof *behind); /* behind[t]: subscribers of t not yet at want[t] */
    double *lats = calloc(pubs, sizeof *lats); int *qt = calloc(pubs, sizeof *qt); /* want[t]: the counter a publish to t answered; set when its answer arrives */ long frames = 0; int sent = 0, acked = 0, inflight = 0; double ts = now(), tp = 0; char pbuf[65536]; int pn = 0;
    #define PUB() do { int t = sent % nt; char q[128]; int k = snprintf(q, sizeof q, "POST /pub/%d HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\n\r\n", t); if (write(pf, q, k) != k) { perror("pub"); return 1; } \
        qt[sent] = t; sent++; inflight++; tp = now(); } while (0)
    PUB(); int done = 0; struct epoll_event ev[512];
    while (!done) {
        int k = epoll_wait(ep, ev, 512, 5000); if (k == 0) { int lo = 0; for (int i = 0; i < n; i++) if (cs[i].last < want[cs[i].topic]) lo++; fprintf(stderr, "stalled: %d of %d publishes acked, frames %ld, %d subscribers behind\n", acked, sent, frames, lo); return 1; }
        for (int e = 0; e < k; e++) { unsigned id = ev[e].data.u32;
            if (id == 0xffffffff) { int r; while ((r = read(pf, pbuf + pn, sizeof pbuf - pn)) > 0) pn += r;
                char *p; while ((p = memmem(pbuf, pn, "\r\n\r\n", 4))) { char *cl = memmem(pbuf, p - pbuf, "content-length: ", 16); int bl = cl ? atoi(cl + 16) : 0; int used = p + 4 - pbuf + bl; if (used > pn) break;
                    int t = qt[acked]; long v = atol(p + 4); if (v > want[t]) { want[t] = v; behind[t] = 0; for (int i = t; i < n; i += nt) behind[t] += cs[i].last < v; }
                    memmove(pbuf, pbuf + used, pn - used); pn -= used; acked++; inflight--; }
                continue; }
            C *c = &cs[id]; int r; while ((r = read(c->fd, c->buf + c->n, sizeof c->buf - c->n)) > 0) c->n += r;
            int off = 0; while (c->n - off >= 2) { int l = c->buf[off + 1] & 127, h = 2; if (l == 126) { l = (unsigned char)c->buf[off + 2] << 8 | (unsigned char)c->buf[off + 3]; h = 4; } if (c->n - off < h + l) break;
                char v[32]; int vl = l < 31 ? l : 31; memcpy(v, c->buf + off + h, vl); v[vl] = 0; long x = atol(v); frames++;
                if (want[c->topic] && x >= want[c->topic] && c->last < want[c->topic]) behind[c->topic]--; if (x > c->last) c->last = x; off += h + l; }
            memmove(c->buf, c->buf + off, c->n - off); c->n -= off; }
        if (lat) { int t = (sent - 1) % nt; if (!behind[t] && acked == sent) { lats[sent - 1] = now() - tp; if (sent == pubs) done = 1; else PUB(); } }
        else { while (sent < pubs && inflight < 64) PUB(); if (sent == pubs && acked == sent) { int all = 1; for (int t = 0; t < nt; t++) if (behind[t]) all = 0; done = all; } }
    }
    double el = now() - ts;
    if (lat) { qsort(lats, pubs, 8, cmpd); printf("fan-out to %d subscribers per publish: p50 %.2f ms, p99 %.2f ms, max %.2f ms over %d publishes; %ld frames, %.0f frames/s\n", n / nt, lats[pubs / 2] * 1e3, lats[pubs * 99 / 100] * 1e3, lats[pubs - 1] * 1e3, pubs, frames, frames / el); }
    else printf("%d publishes over %d topics to %d subscribers: all up to date in %.3f s; %ld frames (%.0f/s), %.0f publishes/s\n", pubs, nt, n, el, frames, frames / el, pubs / el);
    return 0;
}
