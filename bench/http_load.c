/* Keep-alive HTTP/1.1 load generator (no wrk/ab in the sandbox): C connections, one thread each,
 * one request in flight per connection, for S seconds.  Prints requests/s and latency percentiles.
 * cc -O2 -pthread -o build/http_load bench/http_load.c && build/http_load PORT PATH CONNS SECS */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
static int port, secs; static const char *path; static volatile int stop;
typedef struct { long n, bad, reconnects; double *lat; long cap; } R;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void *run(void *arg) {
    R *r = arg; int fd = -1, one = 1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) }; inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
again: /* servers may close a keep-alive connection after some requests (Puma does after 1000): reconnect */
    if (fd >= 0) { close(fd); r->reconnects++; }
    fd = socket(AF_INET, SOCK_STREAM, 0); setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (connect(fd, (void *)&a, sizeof a)) { perror("connect"); exit(1); }
    const char *m = getenv("METHOD"), *body = getenv("BODY"), *hd = getenv("HEADER"); if (!body) body = ""; /* METHOD=POST BODY=x: a write load; HEADER="name: value" */
    char req[2048], buf[65536]; int rl = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: localhost\r\n%s%scontent-length: %zu\r\n\r\n%s", m ? m : "GET", path, hd ? hd : "", hd ? "\r\n" : "", strlen(body), body);
    while (!stop) {
        double t0 = now(); if (write(fd, req, rl) != rl) goto again;
        int n = 0; long need = -1;
        for (;;) { int k = read(fd, buf + n, sizeof buf - n); if (k <= 0) { if (n) r->bad++; goto again; } n += k; buf[n] = 0;
            char *e = memmem(buf, n, "\r\n\r\n", 4); if (!e) continue;
            if (need < 0) { char *cl = strcasestr(buf, "content-length:"); need = (e + 4 - buf) + (cl ? atol(cl + 15) : 0); }
            if (n >= need) break; }
        if (strncmp(buf + 9, "200", 3)) r->bad++;
        if (r->n == r->cap) { r->cap = r->cap ? r->cap * 2 : 1 << 16; r->lat = realloc(r->lat, r->cap * sizeof(double)); }
        r->lat[r->n++] = now() - t0;
        if (strcasestr(buf, "connection: close")) goto again;
    }
    close(fd); return 0;
}
static int dcmp(const void *a, const void *b) { double x = *(double *)a, y = *(double *)b; return (x > y) - (x < y); }
int main(int argc, char **argv) {
    if (argc < 5) { fprintf(stderr, "usage: http_load PORT PATH CONNS SECS\n"); return 1; }
    port = atoi(argv[1]); path = argv[2]; int c = atoi(argv[3]); secs = atoi(argv[4]);
    pthread_t *t = calloc(c, sizeof *t); R *r = calloc(c, sizeof *r);
    double t0 = now(); for (int i = 0; i < c; i++) pthread_create(&t[i], 0, run, &r[i]);
    sleep(secs); stop = 1; for (int i = 0; i < c; i++) pthread_join(t[i], 0); double el = now() - t0;
    long n = 0, bad = 0, rc = 0; for (int i = 0; i < c; i++) n += r[i].n, bad += r[i].bad, rc += r[i].reconnects;
    double *all = malloc((n + 1) * sizeof(double)); long k = 0; for (int i = 0; i < c; i++) { memcpy(all + k, r[i].lat, r[i].n * sizeof(double)); k += r[i].n; }
    qsort(all, n, sizeof(double), dcmp);
    printf("%s: %ld requests in %.2f s = %.0f req/s, non-200 %ld, reconnects %ld, latency p50 %.1f us p99 %.1f us\n", path, n, el, n / el, bad, rc, n ? all[n / 2] * 1e6 : 0, n ? all[n * 99 / 100] * 1e6 : 0);
    return 0;
}
