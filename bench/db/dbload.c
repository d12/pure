/* bench/db load driver: one web-app workload against Pure (`pure serve bench/db/app.pure`), Postgres and
 * MySQL, with the same data, the same operations and byte-identical answers (`check`).  See README.md.
 *
 *   dbload load  BACKEND USERS                     create the data set (USERS users, 10 posts and 20 follows each)
 *   dbload kv    pure USERS                        the same data set as Pure entries on stdout, for `pure backup import - -o DIR`
 *   dbload check BACKEND USERS [N]                 N deterministic operations, one connection; prints every answer's digest
 *   dbload run   BACKEND USERS MIX CONNS SECS      closed loop: CONNS connections, one operation in flight each
 *
 * BACKEND: pure[:PORT] | pg:SOCKETDIR | my:SOCKET.  MIX: read | write | an op name | op=weight,...
 * Ops: auth (session token -> user), user (by id), email (unique secondary key), posts (an author's 20 newest),
 * feed (20 newest posts by anyone the user follows), post (insert a post, bump a counter), follow (insert an
 * edge unless present, bump two counters), login (insert a session, bump a counter).  Every write is one
 * transaction and one round trip: a single statement in Postgres (data-modifying CTEs), a stored procedure in
 * MySQL, a handler call in Pure.  Reads are one statement (Postgres prepared, MySQL text protocol as Rails'
 * mysql2 uses it).  Durability is whatever the server is configured for; NOSYNC=1 turns commit fsync off
 * (Postgres per session: synchronous_commit=off; MySQL globally: innodb_flush_log_at_trx_commit=2).
 * cc -O2 -pthread -o build/dbload bench/db/dbload.c -I/usr/include/postgresql -lpq $(mysql_config --cflags --libs) */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <libpq-fe.h>
#include <mysql.h>
typedef uint64_t u64;
enum { AUTH, USER, EMAIL, POSTS, FEED, POST, FOLLOW, LOGIN, NOPS };
static const char *opname[NOPS] = { "auth", "user", "email", "posts", "feed", "post", "follow", "login" };
static int mix[NOPS], mixtot; static long U; static int kind; static const char *addr; static int port = 8090; static volatile int stop;
static volatile u64 login_ctr;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void die(const char *m, const char *x) { fprintf(stderr, "dbload: %s %s\n", m, x ? x : ""); exit(1); }
/* the data set: the same functions as bench/db/app.pure */
static void token(u64 i, char *o) { sprintf(o, "%016llx", (unsigned long long)(i * 0x9E3779B97F4A7C15ULL)); }
static long fol(long i, long k) { return ((i - 1) + 1 + k * (U / 21)) % U + 1; }
static void body_of(long pid, char *o) { for (int j = 0; j < 100; j++) o[j] = 'a' + (pid + j) % 26; o[100] = 0; }
static u64 rnd(u64 *s) { u64 x = *s; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return *s = x; }

/* ------------------------------------------------------------ connections */
typedef struct { PGconn *pg; MYSQL *my; int fd; char *buf; size_t cap; } C;
static const char *pgsql[NOPS] = {
    "select u.id, u.posts from sessions s join users u on u.id = s.user_id where s.token = $1",
    "select id, posts, followers, following, logins, name from users where id = $1",
    "select id from users where email = $1",
    "select id, body from posts where author = $1 order by id desc limit 20",
    "select p.id, p.body from follows f join posts p on p.author = f.followee where f.follower = $1 order by p.id desc limit 20",
    "with p as (insert into posts (id, author, body) values (nextval('post_ids'), $1, $2) returning id), "
    "u as (update users set posts = posts + 1 where id = $1) select id from p",
    "with f as (insert into follows values ($1, $2) on conflict do nothing returning 1), "
    "a as (update users set following = following + 1 where id = $1 and exists (select 1 from f)), "
    "b as (update users set followers = followers + 1 where id = $2 and exists (select 1 from f)) select count(*) from f",
    "with s as (insert into sessions values ($2, $1)), u as (update users set logins = logins + 1 where id = $1) select 1" };
static void cconnect(C *c) {
    memset(c, 0, sizeof *c);
    if (kind == 1) { char ci[512]; snprintf(ci, sizeof ci, "host=%s user=postgres dbname=bench", addr); c->pg = PQconnectdb(ci);
        if (PQstatus(c->pg) != CONNECTION_OK) die("pg:", PQerrorMessage(c->pg));
        if (getenv("NOSYNC")) PQclear(PQexec(c->pg, "set synchronous_commit = off"));
        for (int i = 0; i < NOPS; i++) { char n[8]; sprintf(n, "s%d", i); PGresult *r = PQprepare(c->pg, n, pgsql[i], 0, NULL);
            if (PQresultStatus(r) != PGRES_COMMAND_OK) die("prepare:", PQerrorMessage(c->pg)); PQclear(r); } }
    else if (kind == 2) { c->my = mysql_init(NULL); if (!mysql_real_connect(c->my, NULL, "root", NULL, "bench", 0, addr, CLIENT_MULTI_RESULTS)) die("mysql:", mysql_error(c->my)); }
    else { struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) }; int one = 1; inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        c->fd = socket(AF_INET, SOCK_STREAM, 0); setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        if (connect(c->fd, (void *)&a, sizeof a)) die("connect to pure serve", addr); c->cap = 1 << 20; c->buf = malloc(c->cap); }
}
/* the answer as text: rows reduced exactly as app.pure reduces them ("n sum-of-ids sum-of-first-body-bytes") */
static void fold(int op, int n, int nf, const char *(*cell)(void *, int, int), void *r, char *out) {
    if (op == POSTS || op == FEED) { long s = 0, b = 0; for (int i = 0; i < n; i++) { s += atol(cell(r, i, 0)); b += (unsigned char)cell(r, i, 1)[0]; } sprintf(out, "%d %ld %ld", n, s, b); return; }
    if (!n) { strcpy(out, "404"); return; }
    out[0] = 0; for (int j = 0; j < nf; j++) { if (j) strcat(out, " "); strcat(out, cell(r, 0, j)); }
}
static const char *pgcell(void *r, int i, int j) { return PQgetvalue(r, i, j); }
static const char *mycell(void *r, int i, int j) { MYSQL_RES *m = r; mysql_data_seek(m, i); MYSQL_ROW row = mysql_fetch_row(m); return row[j] ? row[j] : ""; }
static long fails;
static int http(C *c, const char *req, int rl, char *out);
/* one operation; a[] are its arguments as text.  Returns 0 on success. */
static int exec_op(C *c, int op, const char *a0, const char *a1, char *out) {
    if (kind == 1) {
        char n[8]; sprintf(n, "s%d", op); const char *p[2] = { a0, a1 };
        PGresult *r = PQexecPrepared(c->pg, n, op >= POST ? 2 : 1, p, NULL, NULL, 0);
        if (PQresultStatus(r) != PGRES_TUPLES_OK) { snprintf(out, 200, "error %s", PQresultErrorMessage(r)); PQclear(r); return 1; }
        fold(op, PQntuples(r), PQnfields(r), pgcell, r, out); PQclear(r); return 0;
    }
    if (kind == 2) {
        char q[512];
        switch (op) {
        case AUTH: snprintf(q, sizeof q, "select u.id, u.posts from sessions s join users u on u.id = s.user_id where s.token = '%s'", a0); break;
        case USER: snprintf(q, sizeof q, "select id, posts, followers, following, logins, name from users where id = %s", a0); break;
        case EMAIL: snprintf(q, sizeof q, "select id from users where email = '%s'", a0); break;
        case POSTS: snprintf(q, sizeof q, "select id, body from posts where author = %s order by id desc limit 20", a0); break;
        case FEED: snprintf(q, sizeof q, "select p.id, p.body from follows f join posts p on p.author = f.followee where f.follower = %s order by p.id desc limit 20", a0); break;
        case POST: snprintf(q, sizeof q, "call new_post(%s, '%s')", a0, a1); break;
        case FOLLOW: snprintf(q, sizeof q, "call follow(%s, %s)", a0, a1); break;
        default: snprintf(q, sizeof q, "call login(%s, '%s')", a0, a1); break; }
        for (int tries = 0;; tries++) {
            if (mysql_real_query(c->my, q, strlen(q))) { if (mysql_errno(c->my) == 1213 && tries < 5) continue; snprintf(out, 200, "error %s", mysql_error(c->my)); return 1; }
            int got = 0;
            do { MYSQL_RES *r = mysql_store_result(c->my); if (r) { if (!got) { fold(op, mysql_num_rows(r), mysql_num_fields(r), mycell, r, out); got = 1; } mysql_free_result(r); } }
            while (!mysql_next_result(c->my));
            if (mysql_errno(c->my)) { if (mysql_errno(c->my) == 1213 && tries < 5) continue; snprintf(out, 200, "error %s", mysql_error(c->my)); return 1; }
            if (!got) strcpy(out, "?"); return 0;
        }
    }
    char req[512]; int rl;
    switch (op) {
    case AUTH: case USER: case EMAIL: case POSTS: case FEED:
        rl = snprintf(req, sizeof req, "GET /%c/%s HTTP/1.1\r\nhost: x\r\n\r\n", "auepf"[op], a0); break;
    case POST: rl = snprintf(req, sizeof req, "POST /n/%s HTTP/1.1\r\nhost: x\r\ncontent-length: %zu\r\n\r\n%s", a0, strlen(a1), a1); break;
    case FOLLOW: rl = snprintf(req, sizeof req, "POST /o/%s/%s HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\n\r\n", a0, a1); break;
    default: rl = snprintf(req, sizeof req, "POST /l/%s/%s HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\n\r\n", a0, a1); break; }
    return http(c, req, rl, out);
}

static int http(C *c, const char *req, int rl, char *out) {
    if (write(c->fd, req, rl) != rl) die("write", "");
    size_t n = 0; long need = -1; char *e = NULL;
    for (;;) { ssize_t k = read(c->fd, c->buf + n, c->cap - 1 - n); if (k <= 0) die("pure serve closed the connection", ""); n += k; c->buf[n] = 0;
        if (!e && (e = memmem(c->buf, n, "\r\n\r\n", 4))) { char *cl = strcasestr(c->buf, "content-length:"); need = (e + 4 - c->buf) + (cl ? atol(cl + 15) : 0); }
        if (e && (long)n >= need) break; }
    int st = atoi(c->buf + 9); char *b = e + 4; size_t bl = need - (b - c->buf); if (bl && b[bl - 1] == '\n') bl--;
    if (st == 404) { strcpy(out, "404"); return 0; }
    if (st != 200) { snprintf(out, 200, "error status %d", st); return 1; }
    memcpy(out, b, bl < 4000 ? bl : 4000); out[bl < 4000 ? bl : 4000] = 0; return 0;
}
/* one random operation's arguments */
static int pick(u64 *s, char *a0, char *a1) {
    int w = rnd(s) % mixtot, op = 0; while (w >= mix[op]) w -= mix[op++];
    long uid = rnd(s) % U + 1;
    switch (op) {
    case AUTH: token(uid, a0); break;
    case EMAIL: sprintf(a0, "u%ld@example.com", uid); break;
    case POST: sprintf(a0, "%ld", uid); body_of(rnd(s) % 1000000, a1); break;
    case FOLLOW: { long b = rnd(s) % (U - 1) + 1; if (b >= uid) b++; sprintf(a0, "%ld", uid); sprintf(a1, "%ld", b); break; }
    case LOGIN: sprintf(a0, "%ld", uid); token(__sync_fetch_and_add(&login_ctr, 1), a1); break;
    default: sprintf(a0, "%ld", uid); }
    return op;
}
static void setmix(const char *m) {
    memset(mix, 0, sizeof mix);
    if (!strcmp(m, "read")) m = "auth=35,user=20,email=5,posts=15,feed=15,post=4,follow=3,login=3";      /* 90% reads */
    else if (!strcmp(m, "write")) m = "auth=20,user=10,posts=10,feed=10,post=25,follow=15,login=10";    /* 50% writes */
    char *d = strdup(m), *t, *sv;
    for (t = strtok_r(d, ",", &sv); t; t = strtok_r(NULL, ",", &sv)) { char *eq = strchr(t, '='); if (eq) *eq = 0; int i;
        for (i = 0; i < NOPS && strcmp(opname[i], t); i++); if (i == NOPS) die("unknown op", t); mix[i] = eq ? atoi(eq + 1) : 1; }
    mixtot = 0; for (int i = 0; i < NOPS; i++) mixtot += mix[i];
}
/* ------------------------------------------------------------ load */
static void q(C *c, const char *sql) {
    if (kind == 1) { PGresult *r = PQexec(c->pg, sql); int st = PQresultStatus(r); if (st != PGRES_COMMAND_OK && st != PGRES_TUPLES_OK) die(sql, PQerrorMessage(c->pg)); PQclear(r); }
    else { if (mysql_query(c->my, sql)) die(sql, mysql_error(c->my)); do { MYSQL_RES *r = mysql_store_result(c->my); if (r) mysql_free_result(r); } while (!mysql_next_result(c->my)); }
}
typedef struct { C *c; FILE *f; char *b; size_t n, cap; } Out; /* rows to a COPY stream (pg) or a file (mysql) */
static void put(Out *o, const char *fmt, ...) {
    char l[512]; va_list ap; va_start(ap, fmt); int n = vsnprintf(l, sizeof l, fmt, ap); va_end(ap);
    if (o->f) { fwrite(l, 1, n, o->f); return; }
    if (o->n + n > o->cap) { if (PQputCopyData(o->c->pg, o->b, o->n) != 1) die("copy", ""); o->n = 0; } memcpy(o->b + o->n, l, n); o->n += n;
}
static void table(C *c, const char *name, const char *dir, void (*rows)(Out *)) {
    Out o = { c }; char sql[600];
    if (kind == 1) { snprintf(sql, sizeof sql, "copy %s from stdin", name); PGresult *r = PQexec(c->pg, sql); if (PQresultStatus(r) != PGRES_COPY_IN) die("copy", PQerrorMessage(c->pg)); PQclear(r);
        o.cap = 1 << 20; o.b = malloc(o.cap); rows(&o); if (o.n) PQputCopyData(c->pg, o.b, o.n); PQputCopyEnd(c->pg, NULL);
        r = PQgetResult(c->pg); if (PQresultStatus(r) != PGRES_COMMAND_OK) die("copy", PQerrorMessage(c->pg)); PQclear(r); free(o.b); return; }
    char path[512]; snprintf(path, sizeof path, "%s/%s.tsv", dir, name); o.f = fopen(path, "w"); if (!o.f) die("open", path); rows(&o); fclose(o.f);
    snprintf(sql, sizeof sql, "load data infile '%s' into table %s", path, name); q(c, sql); unlink(path);
}
static void r_users(Out *o) { for (long i = 1; i <= U; i++) put(o, "%ld\tu%ld@example.com\tuser%ld\t10\t20\t20\t0\n", i, i, i); }
static void r_sessions(Out *o) { char t[20]; for (long i = 1; i <= U; i++) { token(i, t); put(o, "%s\t%ld\n", t, i); } }
static void r_posts(Out *o) { char b[101]; for (long k = 0; k < 10; k++) for (long i = 1; i <= U; i++) { long pid = k * U + i; body_of(pid, b); put(o, "%ld\t%ld\t%s\n", pid, i, b); } }
static void r_follows(Out *o) { for (long i = 1; i <= U; i++) for (long k = 0; k < 20; k++) put(o, "%ld\t%ld\n", i, fol(i, k)); }
static void load(void) {
    C c; double t0 = now();
    if (kind == 0) { cconnect(&c); char out[4096];
        for (long i = 1; i <= U; i += 200) { char req[256]; long n = U - i + 1 < 200 ? U - i + 1 : 200;
            int rl = snprintf(req, sizeof req, "POST /L/%ld/%ld/%ld HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\n\r\n", i, n, U); if (http(&c, req, rl, out)) die("load", out); }
        printf("loaded %ld users into pure in %.1f s\n", U, now() - t0); return; }
    if (kind == 1) { char ci[512]; snprintf(ci, sizeof ci, "host=%s user=postgres dbname=postgres", addr); PGconn *p = PQconnectdb(ci); if (PQstatus(p) != CONNECTION_OK) die("pg", PQerrorMessage(p));
        PQclear(PQexec(p, "drop database if exists bench")); PQclear(PQexec(p, "create database bench")); PQfinish(p);
        c.pg = NULL; { char ci2[512]; snprintf(ci2, sizeof ci2, "host=%s user=postgres dbname=bench", addr); memset(&c, 0, sizeof c); c.pg = PQconnectdb(ci2); }
        q(&c, "create table users (id bigint primary key, email text not null, name text not null, posts bigint not null, followers bigint not null, following bigint not null, logins bigint not null)");
        q(&c, "create table sessions (token text primary key, user_id bigint not null)");
        q(&c, "create table posts (id bigint primary key, author bigint not null, body text not null)");
        q(&c, "create table follows (follower bigint not null, followee bigint not null, primary key (follower, followee))");
        table(&c, "users", NULL, r_users); table(&c, "sessions", NULL, r_sessions); table(&c, "posts", NULL, r_posts); table(&c, "follows", NULL, r_follows);
        q(&c, "create unique index users_email on users (email)"); q(&c, "create index posts_author on posts (author, id desc)"); q(&c, "create index follows_rev on follows (followee, follower)");
        char sql[200]; snprintf(sql, sizeof sql, "create sequence post_ids start %ld", 10 * U + 1); q(&c, sql);
        q(&c, "vacuum analyze"); q(&c, "checkpoint");
    } else { const char *dir = getenv("MYFILES"); if (!dir) die("set MYFILES to the server's secure-file-priv directory", "");
        c.my = mysql_init(NULL); if (!mysql_real_connect(c.my, NULL, "root", NULL, NULL, 0, addr, CLIENT_MULTI_RESULTS)) die("mysql", mysql_error(c.my));
        q(&c, "drop database if exists bench"); q(&c, "create database bench"); q(&c, "use bench");
        q(&c, "create table users (id bigint primary key, email varbinary(255) not null, name varbinary(255) not null, posts bigint not null, followers bigint not null, following bigint not null, logins bigint not null)");
        q(&c, "create table sessions (token varbinary(64) primary key, user_id bigint not null)");
        q(&c, "create table posts (id bigint primary key auto_increment, author bigint not null, body varbinary(1024) not null)");
        q(&c, "create table follows (follower bigint not null, followee bigint not null, primary key (follower, followee))");
        table(&c, "users", dir, r_users); table(&c, "sessions", dir, r_sessions); table(&c, "posts", dir, r_posts); table(&c, "follows", dir, r_follows);
        q(&c, "alter table users add unique index users_email (email)"); q(&c, "alter table posts add index posts_author (author, id desc)"); q(&c, "alter table follows add index follows_rev (followee, follower)");
        q(&c, "create procedure new_post(a bigint, b varbinary(1024)) begin start transaction; insert into posts (author, body) values (a, b); update users set posts = posts + 1 where id = a; commit; select last_insert_id(); end");
        q(&c, "create procedure follow(a bigint, b bigint) begin declare n int; start transaction; insert ignore into follows values (a, b); set n = row_count(); "
              "if n > 0 then update users set following = following + 1 where id = a; update users set followers = followers + 1 where id = b; end if; commit; select n; end");
        q(&c, "create procedure login(a bigint, t varbinary(64)) begin start transaction; insert into sessions values (t, a); update users set logins = logins + 1 where id = a; commit; select 1; end");
        q(&c, "analyze table users, sessions, posts, follows");
    }
    printf("loaded %ld users into %s in %.1f s\n", U, kind == 1 ? "postgres" : "mysql", now() - t0);
}
/* ------------------------------------------------------------ check and run */
static u64 fnv(const char *s, u64 h) { for (; *s; s++) h = (h ^ (unsigned char)*s) * 1099511628211ULL; return (h ^ '\n') * 1099511628211ULL; }
static void check(long n) {
    C c; cconnect(&c); u64 s = 42, h = 14695981039346656037ULL; char a0[256], a1[256], out[4096]; long errs = 0, ops[NOPS] = { 0 };
    login_ctr = U + 1; setmix("auth=3,user=2,email=1,posts=2,feed=2,post=2,follow=2,login=1");
    for (long i = 0; i < n; i++) { int op = pick(&s, a0, a1); errs += exec_op(&c, op, a0, a1, out); ops[op]++; h = fnv(out, h);
        if (i < 16 || getenv("VERBOSE")) printf("%-6s %-20.20s -> %s\n", opname[op], a0, out); }
    printf("%ld ops (", n); for (int i = 0; i < NOPS; i++) printf("%s%s %ld", i ? ", " : "", opname[i], ops[i]); printf("), %ld errors, digest %016llx\n", errs, (unsigned long long)h);
}
typedef struct { C c; u64 seed; long n[NOPS], err; double *lat[NOPS]; long cap[NOPS]; char lasterr[256]; } T;
static void *worker(void *arg) {
    T *t = arg; char a0[256], a1[256], out[4096];
    while (!stop) { int op = pick(&t->seed, a0, a1); double t0 = now();
        if (exec_op(&t->c, op, a0, a1, out)) { t->err++; strncpy(t->lasterr, out, 255); continue; }
        double dt = now() - t0;
        if (t->n[op] == t->cap[op]) { t->cap[op] = t->cap[op] ? 2 * t->cap[op] : 1 << 14; t->lat[op] = realloc(t->lat[op], t->cap[op] * sizeof(double)); }
        t->lat[op][t->n[op]++] = dt; }
    return NULL;
}
static int dcmp(const void *a, const void *b) { double x = *(double *)a, y = *(double *)b; return (x > y) - (x < y); }
static void run(const char *m, int conns, double secs) {
    setmix(m); login_ctr = (u64)time(NULL) << 24; /* fresh session tokens on every run */
    T *t = calloc(conns, sizeof(T)); pthread_t *th = calloc(conns, sizeof(pthread_t));
    for (int i = 0; i < conns; i++) { cconnect(&t[i].c); t[i].seed = 0x9E3779B97F4A7C15ULL * (i + 1) ^ (u64)time(NULL); }
    double t0 = now(); for (int i = 0; i < conns; i++) pthread_create(&th[i], NULL, worker, &t[i]);
    usleep(secs * 1e6); stop = 1; for (int i = 0; i < conns; i++) pthread_join(th[i], NULL); double el = now() - t0;
    long all = 0, err = 0; double *L = NULL; long nl = 0;
    printf("%-7s %10s %10s %9s %9s %9s\n", "op", "count", "ops/s", "p50 us", "p99 us", "p99.9 us");
    for (int op = 0; op <= NOPS; op++) {
        long n = 0; for (int i = 0; i < conns; i++) n += op < NOPS ? t[i].n[op] : 0;
        if (op < NOPS) { if (!n) continue; double *l = malloc(n * sizeof(double)); long k = 0;
            for (int i = 0; i < conns; i++) { memcpy(l + k, t[i].lat[op], t[i].n[op] * sizeof(double)); k += t[i].n[op]; }
            L = realloc(L, (nl + n) * sizeof(double)); memcpy(L + nl, l, n * sizeof(double)); nl += n; all += n;
            qsort(l, n, sizeof(double), dcmp); printf("%-7s %10ld %10.0f %9.0f %9.0f %9.0f\n", opname[op], n, n / el, l[n / 2] * 1e6, l[(long)(n * .99)] * 1e6, l[(long)(n * .999)] * 1e6); free(l); }
        else { qsort(L, nl, sizeof(double), dcmp); printf("%-7s %10ld %10.0f %9.0f %9.0f %9.0f\n", "all", nl, nl / el, L[nl / 2] * 1e6, L[(long)(nl * .99)] * 1e6, L[(long)(nl * .999)] * 1e6); }
    }
    for (int i = 0; i < conns; i++) err += t[i].err;
    if (err) { printf("errors: %ld (last: %s)\n", err, t[0].lasterr[0] ? t[0].lasterr : "see other connections"); for (int i = 0; i < conns; i++) if (t[i].lasterr[0]) { printf("  %s\n", t[i].lasterr); break; } }
    printf("RESULT backend=%s mix=%s conns=%d secs=%.1f ops=%ld ops_per_s=%.0f p50_us=%.0f p99_us=%.0f errors=%ld\n", kind == 0 ? "pure" : kind == 1 ? "postgres" : "mysql", m, conns, el, all, all / el, L[nl / 2] * 1e6, L[(long)(nl * .99)] * 1e6, err);
}
/* the data set as Pure keys and values (app.pure's bulk route, entry for entry) for `pure backup import`, the
 * counterpart of COPY: [len][key][len][value] to stdout, 8-byte lengths, blocks padded to 8, in load order */
static unsigned char kvb[1 << 20]; static size_t kvn;
static void kvblk(const void *p, long n) { if (kvn + n + 16 > sizeof kvb) { fwrite(kvb, 1, kvn, stdout); kvn = 0; }
    int64_t l = n; memcpy(kvb + kvn, &l, 8); memcpy(kvb + kvn + 8, p, n); kvn += 8 + n; while (kvn & 7) kvb[kvn++] = 0; }
static void kvput(const void *k, long kl, const void *v, long vl) { kvblk(k, kl); kvblk(v, vl); }
static void be(unsigned char *o, u64 x) { for (int i = 0; i < 8; i++) o[i] = x >> (8 * (7 - i)); }
static void k1(unsigned char *o, int c, u64 a) { o[0] = c; be(o + 1, a); }
static void k2(unsigned char *o, int c, u64 a, u64 b) { o[0] = c; be(o + 1, a); be(o + 9, b); }
static void kv(void) {
    unsigned char k[64], v[256]; char name[32], em[64], t[20];
    for (long i = 1; i <= U; i++) {
        int nl = sprintf(name, "user%ld", i), el = sprintf(em, "u%ld@example.com", i);
        be(v, 10); be(v + 8, 20); be(v + 16, 20); be(v + 24, 0); v[32] = nl; memcpy(v + 33, name, nl); memcpy(v + 33 + nl, em, el);
        k1(k, 'u', i); kvput(k, 9, v, 33 + nl + el);
        k[0] = 'e'; memcpy(k + 1, em, el); be(v, i); kvput(k, 1 + el, v, 8);
        token(i, t); k[0] = 's'; memcpy(k + 1, t, 16); kvput(k, 17, v, 8);
        for (long j = 0; j < 10; j++) { long pid = j * U + i; char b[101]; body_of(pid, b); be(v, i); memcpy(v + 8, b, 100);
            k1(k, 'p', pid); kvput(k, 9, v, 108); k2(k, 'a', i, INT64_MAX - pid); kvput(k, 17, "", 0); }
        for (long j = 0; j < 20; j++) { long b = fol(i, j); k2(k, 'f', i, b); kvput(k, 17, "", 0); k2(k, 'g', b, i); kvput(k, 17, "", 0); }
    }
    be(v, 10 * U + 1); kvput("q", 1, v, 8); fwrite(kvb, 1, kvn, stdout); fflush(stdout);
}
int main(int argc, char **argv) {
    if (argc < 4) die("usage: dbload load|check|run BACKEND USERS [N | MIX CONNS SECS]", "");
    const char *b = argv[2];
    if (!strncmp(b, "pure", 4)) { kind = 0; if (b[4] == ':') port = atoi(b + 5); addr = "pure"; }
    else if (!strncmp(b, "pg:", 3)) { kind = 1; addr = b + 3; } else if (!strncmp(b, "my:", 3)) { kind = 2; addr = b + 3; } else die("unknown backend", b);
    U = atol(argv[3]); if (U < 22) die("need at least 22 users", "");
    if (!strcmp(argv[1], "load")) load();
    else if (!strcmp(argv[1], "kv")) kv();
    else if (!strcmp(argv[1], "check")) check(argc > 4 ? atol(argv[4]) : 2000);
    else if (!strcmp(argv[1], "run") && argc >= 7) run(argv[4], atoi(argv[5]), atof(argv[6]));
    else die("bad command", argv[1]);
    return 0;
}
