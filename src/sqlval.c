/* ------------------------------------------------------------ pure sql, values (docs/sql.md)
 * PostgreSQL's scalar types as pure sql computes with them: exact decimals (128-bit coefficient and a scale), dates and
 * timestamps (microseconds), intervals, text, json, arrays; their casts, text forms and comparisons, each as PostgreSQL
 * defines it (tests/sql.py compares the two).  Everything a query allocates comes from bump arenas (QAr) whose pages count
 * against one limit, and every error leaves through sq_err: nothing here ends the process or reads past a value's end. */
/* no <math.h>: src/float.c says why */
double rint(double), floor(double), ceil(double), trunc(double), fabs(double), fmod(double, double), sqrt(double), cbrt(double), exp(double), log(double), log10(double), pow(double, double), sin(double), cos(double), tan(double), asin(double), acos(double), atan(double), atan2(double, double);
enum { Q_NUL, Q_UNK, Q_BOOL, Q_I4, Q_I8, Q_NUM, Q_FLT, Q_TEXT, Q_DATE, Q_TIME, Q_TS, Q_TZ, Q_IVL, Q_JSON, Q_JSONB, Q_UUID, Q_BYTEA, Q_NTY, Q_ARR = 32 };
static const char *sq_tyn[] = { "unknown", "unknown", "boolean", "integer", "bigint", "numeric", "double precision", "text", "date", "time without time zone", "timestamp without time zone", "timestamp with time zone", "interval", "json", "jsonb", "uuid", "bytea" };
typedef __int128 I128;
typedef struct { I128 m; int s; } QNum;            /* m / 10^s */
typedef struct { i64 us; int d, mo; } QIvl;
struct QArr;
typedef struct { u8 t, pad[3]; u32 n; union { i64 i; double f; const u8 *p; const QNum *m; const QIvl *v; const struct QArr *a; }; } QV; /* t 0: NULL; n: length of text, json, bytea */
typedef struct QArr { i64 n; i64 pad; QV e[]; } QArr;
#define QT_(t) ((t) & 31)
/* ---- errors and arenas */
static jmp_buf sq_jmp; static char sq_msg[4096];
static void sq_err(const char *f, ...) { va_list a; va_start(a, f); vsnprintf(sq_msg, sizeof sq_msg, f, a); va_end(a); longjmp(sq_jmp, 1); }
typedef struct { u8 *b; size_t n, hi; } QAr;
#define QA_RES (1UL << 35)
static size_t sq_mem, sq_maxmem = 512UL << 20;
static QAr sq_tmp, sq_perm; /* tmp: one row's intermediate values; perm: what lives as long as the query */
static void *qa(QAr *a, size_t n) {
    if (!a->b) { a->b = mmap(NULL, QA_RES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); if (a->b == MAP_FAILED) { a->b = 0; sq_err("out of address space"); } }
    if (n > sq_maxmem) sq_err("the query needs more than %zu MB of memory: aggregate, filter or select fewer columns", sq_maxmem >> 20);
    size_t at = a->n; a->n += (n + 15) & ~15UL;
    if (a->n > a->hi) { size_t d = a->n - a->hi; if (sq_mem + d > sq_maxmem) { a->n = at; sq_err("the query needs more than %zu MB of memory: aggregate, filter or select fewer columns", sq_maxmem >> 20); } sq_mem += d; a->hi = a->n; }
    return a->b + at;
}
static void *qaz(QAr *a, size_t n) { void *p = qa(a, n); memset(p, 0, n); return p; }
static void qa_reset(QAr *a) { if (a->hi > (16UL << 20)) { madvise(a->b, (a->hi + 4095) & ~4095UL, MADV_DONTNEED); sq_mem -= a->hi; a->hi = 0; } a->n = 0; }
static int qa_in(QAr *a, const void *p) { return a->b && (const u8 *)p >= a->b && (const u8 *)p < a->b + QA_RES; }
static char *sq_str(const u8 *p, size_t n) { char *s = qa(&sq_perm, n + 1); if (n) memcpy(s, p, n); s[n] = 0; return s; }
/* ---- constructors */
static const QV qv_null;
static QV qv_i(int t, i64 i) { QV v = { .t = t }; v.i = i; return v; }
static QV qv_b(int b) { return qv_i(Q_BOOL, !!b); }
static QV qv_f(double f) { QV v = { .t = Q_FLT }; v.f = f; return v; }
static QV qv_s(int t, const void *p, size_t n) { if (n > 0xffffffffUL) sq_err("value too long"); QV v = { .t = t, .n = (u32)n }; v.p = p; return v; }
static QV qv_cp(int t, const void *p, size_t n) { u8 *q = qa(&sq_tmp, n); memcpy(q, p, n); return qv_s(t, q, n); }
static QV qv_z(int t, const char *s) { return qv_s(t, s, strlen(s)); }
static QV qv_n(I128 m, int s) { QNum *q = qa(&sq_tmp, sizeof *q); q->m = m; q->s = s; QV v = { .t = Q_NUM }; v.m = q; return v; }
static QV qv_v(int mo, int d, i64 us) { QIvl *q = qa(&sq_tmp, sizeof *q); q->mo = mo; q->d = d; q->us = us; QV v = { .t = Q_IVL }; v.v = q; return v; }
static QArr *qv_arr(i64 n) { if (n > (1 << 26)) sq_err("array too long"); QArr *a = qa(&sq_tmp, sizeof(QArr) + n * sizeof(QV)); a->n = n; return a; }
static QV qv_a(int et, QArr *a) { QV v = { .t = Q_ARR | et }; v.a = a; return v; }
static int q_istxt(int t) { return t == Q_TEXT || t == Q_JSON || t == Q_JSONB || t == Q_UUID || t == Q_BYTEA || t == Q_UNK; }
/* a copy of v that outlives the row: database pages stay mapped, everything else is copied into a */
static QV qv_keep(QAr *a, QV v) {
    if (!v.t) return v;
    if (v.t & Q_ARR) { QArr *x = qa(a, sizeof(QArr) + v.a->n * sizeof(QV)); x->n = v.a->n; for (i64 i = 0; i < x->n; i++) x->e[i] = qv_keep(a, v.a->e[i]); v.a = x; }
    else if (q_istxt(v.t)) { if (!dbsf.map || v.p < dbsf.map || v.p >= dbsf.map + dbsf.mapn) { u8 *q = qa(a, v.n); memcpy(q, v.p, v.n); v.p = q; } }
    else if (v.t == Q_NUM) { QNum *q = qa(a, sizeof *q); *q = *v.m; v.m = q; }
    else if (v.t == Q_IVL) { QIvl *q = qa(a, sizeof *q); *q = *v.v; v.v = q; }
    return v;
}
/* ---- a text builder in the row arena */
typedef struct { u8 *p; size_t n, cap; } QB;
static void qb_put(QB *b, const void *s, size_t n) { if (b->n + n > b->cap) { size_t c = b->cap ? b->cap : 64; while (c < b->n + n) c *= 2; u8 *q = qa(&sq_tmp, c); if (b->n) memcpy(q, b->p, b->n); b->p = q; b->cap = c; } if (n) memcpy(b->p + b->n, s, n); b->n += n; }
static void qb_c(QB *b, int c) { u8 x = c; qb_put(b, &x, 1); }
static void qb_z(QB *b, const char *s) { qb_put(b, s, strlen(s)); }
static void qb_f(QB *b, const char *f, ...) { char t[256]; va_list a; va_start(a, f); vsnprintf(t, sizeof t, f, a); va_end(a); qb_z(b, t); }
/* ---- exact decimals */
static I128 q_p10(int k) { static I128 t[39]; if (!t[0]) { t[0] = 1; for (int i = 1; i < 39; i++) t[i] = t[i - 1] * 10; } return t[k]; }
static I128 q_abs(I128 a) { return a < 0 ? -a : a; }
static int q_digits(I128 a) { a = q_abs(a); int d = 0; while (d < 39 && a >= q_p10(d < 38 ? d : 38)) { if (d == 38) return 39; d++; } return d; } /* 0 for 0 */
static QNum q_round(QNum a, int s) { /* half away from zero, as numeric rounds; s < 0: to tens, hundreds... */
    if (s >= a.s) { while (a.s < s && q_abs(a.m) < q_p10(37)) { a.m *= 10; a.s++; } return a; }
    int k = a.s - s; QNum r = { 0, s < 0 ? 0 : s }; if (k > 38) return r;
    I128 p = q_p10(k), q = a.m / p, m = a.m % p; if (q_abs(m) >= p - q_abs(m)) q += a.m < 0 ? -1 : 1;
    if (s < 0) { if (s < -37 || q_digits(q) - s > 38) sq_err("numeric out of range"); q *= q_p10(-s); }
    r.m = q; return r;
}
static QNum q_trunc(QNum a, int s) { if (s >= a.s) return q_round(a, s); int k = a.s - s; QNum r = { 0, s < 0 ? 0 : s }; if (k > 38) return r; r.m = a.m / q_p10(k); if (s < 0) r.m *= q_p10(-s); return r; }
static int q_align(QNum *a, QNum *b) { /* a common scale without losing a digit; 0 when it does not fit */
    while (a->s < b->s) { if (__builtin_mul_overflow(a->m, 10, &a->m)) return 0; a->s++; } while (b->s < a->s) { if (__builtin_mul_overflow(b->m, 10, &b->m)) return 0; b->s++; } return 1;
}
static QNum q_addn(QNum a, QNum b, int neg) { QNum x = a, y = b; if (neg) y.m = -y.m, b.m = -b.m;
    while (!q_align(&x, &y)) { if (a.s > b.s) a = q_round(a, a.s - 1); else if (b.s > 0) b = q_round(b, b.s - 1); else sq_err("numeric out of range"); x = a; y = b; }
    if (__builtin_add_overflow(x.m, y.m, &x.m)) sq_err("numeric out of range"); return x; }
static QNum q_muln(QNum a, QNum b) { QNum r; r.s = a.s + b.s;
    while (__builtin_mul_overflow(a.m, b.m, &r.m)) { QNum *w = a.s >= b.s ? &a : &b; if (!w->s) sq_err("numeric out of range"); *w = q_round(*w, w->s - 1); r.s = a.s + b.s; } /* past 38 digits the last fraction digits go */
    return r; }
static void q_lead(QNum a, int *w, int *d) { /* PostgreSQL's base-10000 view: the weight of the first digit, and that digit */
    if (!a.m) { *w = 0; *d = 0; return; } int e = q_digits(a.m) - 1 - a.s; *w = e >= 0 ? e / 4 : -((3 - e) / 4); int k = a.s + 4 * *w; I128 m = q_abs(a.m); *d = (int)(k >= 0 ? k > 38 ? 0 : m / q_p10(k) : m * q_p10(-k)); }
static QNum q_divn(QNum a, QNum b) {
    if (!b.m) sq_err("division by zero"); int w1, d1, w2, d2; q_lead(a, &w1, &d1); q_lead(b, &w2, &d2);
    int qw = w1 - w2 - (d1 <= d2), rs = 16 - qw * 4; if (rs < a.s) rs = a.s; if (rs < b.s) rs = b.s; if (rs < 0) rs = 0;
    int neg = (a.m < 0) != (b.m < 0); I128 x = q_abs(a.m), y = q_abs(b.m); while (y >= q_p10(37)) { y /= 10; b.s--; }
    /* x / y * 10^(b.s - a.s), to rs + 1 places, digit by digit: the remainder stays below y < 10^37 */
    I128 q = x / y, r = x % y; int s = a.s - b.s; while (s < rs + 1) { I128 t; r *= 10; if (__builtin_mul_overflow(q, 10, &t) || __builtin_add_overflow(t, r / y, &t)) break; q = t; r %= y; s++; }
    QNum n = { neg ? -q : q, s }; if (s < 0) { if (q_digits(q) - s > 38) sq_err("numeric out of range"); n.m *= q_p10(-s); n.s = 0; } return q_round(n, n.s < rs ? n.s : rs);
}
static QNum q_modn(QNum a, QNum b) { if (!b.m) sq_err("division by zero"); if (!q_align(&a, &b)) sq_err("numeric out of range"); a.m %= b.m; return a; }
static int q_cmpn(QNum a, QNum b) { if ((a.m < 0) != (b.m < 0)) return a.m < 0 ? -1 : 1; QNum x = a, y = b;
    if (!q_align(&x, &y)) { int big = a.s < b.s ? 1 : -1; if (a.m < 0) big = -big; return big; } return (x.m > y.m) - (x.m < y.m); }
static void qb_num(QB *b, QNum a) { char t[48]; int n = 0; I128 m = q_abs(a.m); while (m || n <= a.s) { t[n++] = '0' + (int)(m % 10); m /= 10; if (n > 46) break; }
    if (a.m < 0) qb_c(b, '-'); for (int i = n - 1; i >= 0; i--) { qb_c(b, t[i]); if (i == a.s && i) qb_c(b, '.'); } }
static double q_ntod(QNum a) { while (a.s && a.m % 10 == 0) { a.m /= 10; a.s--; } if (a.s > 22 || q_abs(a.m) > (1LL << 53)) { QB b = { 0 }; size_t k = sq_tmp.n; qb_num(&b, a); qb_c(&b, 0); double r = strtod((char *)b.p, 0); sq_tmp.n = k; return r; } double d = (double)a.m; int s = a.s; while (s > 22) { d /= 1e22; s -= 22; } static const double p[] = { 1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22 };
    if (q_abs(a.m) >= ((I128)1 << 53)) { char t[80]; QB b = { (u8 *)t, 0, sizeof t }; qb_num(&b, a); t[b.n] = 0; return strtod(t, 0); } return d / p[s]; }
static int q_parsen(const u8 *p, size_t n, QNum *o) { /* 1 when p is a decimal number */
    size_t i = 0, e = n; while (i < e && isspace(p[i])) i++; while (e > i && isspace(p[e - 1])) e--; int neg = 0, nd = 0, s = 0, dot = 0; I128 m = 0; if (i < e && (p[i] == '-' || p[i] == '+')) neg = p[i++] == '-';
    for (; i < e; i++) { if (p[i] >= '0' && p[i] <= '9') { nd++; if (dot && s >= 30 && m > q_p10(33)) continue; if (m > q_p10(37)) sq_err("numeric out of range"); m = m * 10 + (p[i] - '0'); s += dot; } else if (p[i] == '.' && !dot) dot = 1; else break; }
    if (!nd) return 0; int x = 0;
    if (i < e && (p[i] | 32) == 'e') { i++; int xn = 0, xd = 0; if (i < e && (p[i] == '-' || p[i] == '+')) xn = p[i++] == '-'; for (; i < e && isdigit(p[i]); i++, xd++) if (x < 10000) x = x * 10 + p[i] - '0'; if (!xd) return 0; if (xn) x = -x; }
    if (i != e) return 0; s -= x; if (s < 0) { if (q_digits(m) - s > 38) sq_err("numeric out of range"); m *= q_p10(-s); s = 0; } while (s > 38) { m /= 10; s--; } o->m = neg ? -m : m; o->s = s; return 1;
}
static void q_ftoa(double d, char *t) { /* the shortest digits that read back, in PostgreSQL's layout */
    if (d != d) { strcpy(t, "NaN"); return; } if (d - d != 0) { strcpy(t, d > 0 ? "Infinity" : "-Infinity"); return; }
    for (int p = 15; p <= 17; p++) { snprintf(t, 40, "%.*g", p, d); if (strtod(t, 0) == d) break; }
}
static QNum q_dton(double d) { char t[40]; if (d - d != 0) sq_err("cannot convert %s to numeric", d != d ? "NaN" : "infinity"); snprintf(t, sizeof t, "%.15g", d); QNum n; if (!q_parsen((u8 *)t, strlen(t), &n)) sq_err("numeric out of range"); return n; }
static i64 q_ntoi(QNum a) { a = q_round(a, 0); if (a.m > INT64_MAX || a.m < INT64_MIN) sq_err("bigint out of range"); return (i64)a.m; }
/* ---- dates: days and microseconds since 1970, proleptic Gregorian */
static i64 q_days(i64 y, int m, int d) { y -= m <= 2; i64 e = (y >= 0 ? y : y - 399) / 400; unsigned yo = (unsigned)(y - e * 400), dy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1, de = yo * 365 + yo / 4 - yo / 100 + dy; return e * 146097 + (i64)de - 719468; }
static void q_civil(i64 z, i64 *y, int *m, int *d) { z += 719468; i64 e = (z >= 0 ? z : z - 146096) / 146097; unsigned de = (unsigned)(z - e * 146097), yo = (de - de / 1460 + de / 36524 - de / 146096) / 365, dy = de - (365 * yo + yo / 4 - yo / 100), mp = (5 * dy + 2) / 153;
    *d = dy - (153 * mp + 2) / 5 + 1; *m = mp < 10 ? mp + 3 : mp - 9; *y = (i64)yo + e * 400 + (*m <= 2); }
#define Q_DAY 86400000000LL
#define Q_TSMAX 9223371331200000000LL
static i64 q_fdiv(i64 a, i64 b) { i64 q = a / b; return q - ((a % b != 0) && ((a < 0) != (b < 0))); }
static int q_mdays(i64 y, int m) { static const u8 t[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 }; return t[m - 1] + (m == 2 && ((y % 4 == 0 && y % 100) || y % 400 == 0)); }
static i64 q_ckts(I128 us) { if (us > Q_TSMAX || us < -Q_TSMAX) sq_err("timestamp out of range"); return (i64)us; }
static i64 q_mkts(i64 day, i64 us) { return q_ckts((I128)day * Q_DAY + us); }
static void qb_date(QB *b, i64 day) { i64 y; int m, d; q_civil(day, &y, &m, &d); if (y <= 0) qb_f(b, "%04lld-%02d-%02d BC", (long long)(1 - y), m, d); else qb_f(b, "%04lld-%02d-%02d", (long long)y, m, d); }
static void qb_tod(QB *b, i64 us) { qb_f(b, "%02d:%02d:%02d", (int)(us / 3600000000LL), (int)(us / 60000000 % 60), (int)(us / 1000000 % 60)); int f = us % 1000000; if (f) { char t[8]; snprintf(t, sizeof t, "%06d", f); int n = 6; while (t[n - 1] == '0') n--; qb_c(b, '.'); qb_put(b, t, n); } }
static void qb_ivl(QB *b, const QIvl *v) { int y = v->mo / 12, m = v->mo % 12, any = 0, neg = 0;
#define QPART(x, w) if (x) { qb_f(b, "%s%s%d %s%s", any ? " " : "", neg && (x) > 0 ? "+" : "", x, w, (x) == 1 ? "" : "s"); any = 1; neg = (x) < 0; }
    QPART(y, "year") QPART(m, "mon") QPART(v->d, "day")
    if (v->us || !any) { if (any) qb_c(b, ' '); if (v->us < 0) qb_c(b, '-'); else if (neg) qb_c(b, '+'); if (v->us == INT64_MIN) sq_err("interval out of range"); i64 a = v->us < 0 ? -v->us : v->us; qb_tod(b, a); } }
/* time zones: the system's tz database through libc */
static char q_tzcur[128];
static void q_tz(QV z) { char n[128]; if (z.n >= sizeof n - 1 || !z.n) sq_err("time zone \"%.*s\" not recognized", (int)(z.n < 64 ? z.n : 64), z.p); memcpy(n, z.p, z.n); n[z.n] = 0;
    if (!strcmp(n, q_tzcur)) return; if (!strcasecmp(n, "utc") || !strcasecmp(n, "gmt") || !strcasecmp(n, "z")) strcpy(n, "UTC");
    else { char p[200]; snprintf(p, sizeof p, "/usr/share/zoneinfo/%s", n); struct stat st; if (strstr(n, "..") || n[0] == '/' || stat(p, &st) || !S_ISREG(st.st_mode)) sq_err("time zone \"%s\" not recognized", n); }
    setenv("TZ", n, 1); tzset(); snprintf(q_tzcur, sizeof q_tzcur, "%s", n); }
static i64 q_off(i64 us) { time_t t = (time_t)q_fdiv(us, 1000000); struct tm m; if (!localtime_r(&t, &m)) return 0; return (i64)m.tm_gmtoff * 1000000; }
static i64 q_tolocal(i64 us, QV z) { q_tz(z); return q_ckts((I128)us + q_off(us)); }
static i64 q_fromlocal(i64 us, QV z) { q_tz(z); q_ckts((I128)us + 2 * Q_DAY); q_ckts((I128)us - 2 * Q_DAY); i64 a = q_off(us - Q_DAY), b = q_off(us + Q_DAY); if (a == b) return us - a; /* away from a change both sides agree */
    int va = q_off(us - a) == a, vb = q_off(us - b) == b; if (va && !vb) return us - a; if (vb && !va) return us - b; return a > b ? us - b : us - a; } /* twice that hour: the later; never: as before the change */
/* reading dates: ISO forms and the words now, today, yesterday, tomorrow */
static i64 sq_now; /* the query's one moment, microseconds */
static int q_int(const u8 **p, const u8 *e, int max, i64 *v) { int n = 0; *v = 0; while (*p < e && isdigit(**p) && n < max) { *v = *v * 10 + *(*p)++ - '0'; n++; } return n; }
static int q_word(const u8 *p, size_t n, const char *w) { return strlen(w) == n && !strncasecmp((char *)p, w, n); }
static int q_parset(const u8 *p, size_t n, i64 *us, i64 *off, int *hasoff, int *hastime) { /* a local time in us, and the offset it names */
    const u8 *e = p + n; while (p < e && isspace(*p)) p++; while (e > p && isspace(e[-1])) e--; *off = *hasoff = *hastime = 0; n = e - p; i64 today = q_fdiv(sq_now, Q_DAY) * Q_DAY;
    if (q_word(p, n, "now")) { *us = sq_now; *hastime = 1; return 1; } if (q_word(p, n, "today")) { *us = today; return 1; } if (q_word(p, n, "yesterday")) { *us = today - Q_DAY; return 1; } if (q_word(p, n, "tomorrow")) { *us = today + Q_DAY; return 1; }
    i64 y, mo, d, h = 0, mi = 0, s = 0, f = 0; const u8 *q = p; int k = q_int(&p, e, 6, &y);
    if (k == 8 - 2 && p + 2 == e) { p = q; q_int(&p, e, 4, &y); q_int(&p, e, 2, &mo); if (q_int(&p, e, 2, &d) != 2) return 0; }
    else { if (k < 4 || p >= e || (*p != '-' && *p != '/')) return 0; u8 c = *p++; if (!q_int(&p, e, 2, &mo) || p >= e || *p++ != c || !q_int(&p, e, 2, &d)) return 0; }
    if (mo < 1 || mo > 12 || d < 1 || d > q_mdays(y, mo)) sq_err("date/time field value out of range: \"%.*s\"", (int)(n > 60 ? 60 : n), q);
    if (p < e && ((*p | 32) == 't' || isspace(*p))) { p++; while (p < e && isspace(*p)) p++; if (!q_int(&p, e, 2, &h)) return 0; *hastime = 1; if (p < e && *p == ':') { p++; if (q_int(&p, e, 2, &mi) != 2) return 0; if (p < e && *p == ':') { p++; if (q_int(&p, e, 2, &s) != 2) return 0; } }
        if (p < e && *p == '.') { p++; i64 m = 100000; while (p < e && isdigit(*p)) { f += (*p++ - '0') * m; m /= 10; } }
        while (p < e && isspace(*p)) p++;
        if (p < e && ((*p | 32) == 'z') && p + 1 == e) { p++; *hasoff = 1; } else if (e - p == 3 && !strncasecmp((char *)p, "utc", 3)) { p = e; *hasoff = 1; }
        else if (p < e && (*p == '+' || *p == '-')) { int neg = *p++ == '-'; i64 oh, om = 0; if (!q_int(&p, e, 2, &oh)) return 0; if (p < e && *p == ':') p++; if (p < e && !q_int(&p, e, 2, &om)) return 0; *off = (oh * 60 + om) * 60000000 * (neg ? -1 : 1); *hasoff = 1; } }
    if (p != e || h > 24 || mi > 59 || s > 60) return 0; *us = q_mkts(q_days(y, mo, d), ((h * 60 + mi) * 60 + s) * 1000000 + f); return 1;
}
static int q_unit(const u8 *p, size_t n) { /* 0 us, 1 ms, 2 s, 3 min, 4 h, 5 day, 6 week, 7 month, 8 quarter, 9 year, 10 decade, 11 century; -1 */
    static const struct { const char *w; int u; } t[] = { { "microsecond", 0 }, { "us", 0 }, { "millisecond", 1 }, { "ms", 1 }, { "second", 2 }, { "sec", 2 }, { "s", 2 }, { "minute", 3 }, { "min", 3 }, { "m", 3 }, { "hour", 4 }, { "hr", 4 }, { "h", 4 }, { "day", 5 }, { "d", 5 }, { "week", 6 }, { "w", 6 }, { "month", 7 }, { "mon", 7 }, { "quarter", 8 }, { "year", 9 }, { "yr", 9 }, { "y", 9 }, { "decade", 10 }, { "century", 11 }, { "centurie", 11 } };
    for (int k = 0; k < 2; k++) { for (size_t i = 0; i < sizeof t / sizeof *t; i++) if (q_word(p, n, t[i].w)) return t[i].u; if (n < 2 || (p[n - 1] | 32) != 's') break; n--; } return -1;
}
static int q_parsev(const u8 *p, size_t n, QIvl *o) {
    const u8 *e = p + n; double mo = 0, d = 0, us = 0; int any = 0, ago = 0; memset(o, 0, sizeof *o);
    while (1) { while (p < e && (isspace(*p) || *p == '@')) p++; if (p >= e) break;
        if (e - p >= 3 && !strncasecmp((char *)p, "ago", 3)) { ago = 1; p += 3; continue; }
        int neg = 0; if (*p == '-' || *p == '+') neg = *p++ == '-'; const u8 *q = p; double v = 0; while (p < e && isdigit(*p)) v = v * 10 + *p++ - '0'; if (p == q && !(p < e && *p == '.')) return 0;
        if (p < e && *p == ':') { i64 a = (i64)v, m, s = 0; double f = 0; p++; if (q_int(&p, e, 2, &m) == 0) return 0; if (p < e && *p == ':') { p++; if (!q_int(&p, e, 2, &s)) return 0; if (p < e && *p == '.') { p++; double w = 0.1; while (p < e && isdigit(*p)) { f += (*p++ - '0') * w; w /= 10; } } }
            double t = ((a * 60.0 + m) * 60 + s) * 1e6 + rint(f * 1e6); us += neg ? -t : t; any = 1; continue; }
        if (p < e && *p == '.') { p++; double w = 0.1; while (p < e && isdigit(*p)) { v += (*p++ - '0') * w; w /= 10; } } if (neg) v = -v;
        while (p < e && isspace(*p)) p++; q = p; while (p < e && isalpha(*p)) p++; int u = p == q ? 2 : q_unit(q, p - q); if (u < 0) return 0; any = 1; static const double k[] = { 1, 1e3, 1e6, 6e7, 3.6e9 };
        if (u <= 4) us += v * k[u]; else if (u <= 6) { double t = v * (u == 6 ? 7 : 1), w = trunc(t); d += w; us += rint((t - w) * 864e8); } else { static const int c[] = { 1, 3, 12, 120, 1200 }; double t = v * c[u - 7], w = trunc(t); mo += w; t = (t - w) * 30; w = trunc(t + (t < 0 ? -1e-9 : 1e-9)); d += w; if (fabs(t - w) > 1e-6) us += rint((t - w) * 864e8); } }
    if (!any) return 0; if (fabs(mo) > 2e9 || fabs(d) > 2e9 || fabs(us) > 9e18) sq_err("interval out of range"); if (ago) mo = -mo, d = -d, us = -us; o->mo = (int)mo; o->d = (int)d; o->us = (i64)rint(us); return 1;
}
static i64 q_addv(i64 us, const QIvl *v, int sg) { /* months first (the day clipped to the month's length), then days, then time */
    i64 day = q_fdiv(us, Q_DAY), t = us - day * Q_DAY; if (v->mo) { i64 y; int m, d; q_civil(day, &y, &m, &d); i64 k = y * 12 + m - 1 + (i64)sg * v->mo; y = q_fdiv(k, 12); m = (int)(k - y * 12) + 1; if (y > 300000 || y < -5000) sq_err("timestamp out of range"); int l = q_mdays(y, m); day = q_days(y, m, d > l ? l : d); }
    return q_ckts((I128)(day + (i64)sg * v->d) * Q_DAY + t + (I128)sg * v->us);
}
static I128 q_ivus(const QIvl *v) { return ((I128)v->mo * 30 + v->d) * Q_DAY + v->us; }
static QV q_tsdiff(i64 a, i64 b) { I128 x = (I128)a - b; return qv_v(0, (int)(x / Q_DAY), (i64)(x % Q_DAY)); }
static QV q_mulv(const QIvl *v, double f) { double m = v->mo * f, d = v->d * f; if (!(fabs(m) < 2e9 && fabs(d) < 2e9)) sq_err("interval out of range"); int mo = (int)m, dd = (int)d; double r = (m - mo) * 30, s = (d - dd + r - (int)r) * 86400; r = rint(r * 1e6) / 1e6; s = rint(s * 1e6) / 1e6;
    if (fabs(s) >= 86400) { dd += (int)(s / 86400); s -= (int)(s / 86400) * 86400.0; } dd += (int)r; double us = rint(v->us * f + s * 1e6); if (fabs(us) > 9e18) sq_err("interval out of range"); return qv_v(mo, dd, (i64)us); }
/* ---- UTF-8 and simple case mapping (Latin, Greek, Cyrillic, Armenian) */
static int q_u8(const u8 **p, const u8 *e) { const u8 *s = *p; int c = *s++; if (c >= 0xc2 && c < 0xe0 && s < e && (*s & 0xc0) == 0x80) c = (c & 31) << 6 | (*s++ & 63); else if (c >= 0xe0 && c < 0xf0 && s + 1 < e && (s[0] & 0xc0) == 0x80 && (s[1] & 0xc0) == 0x80) { c = (c & 15) << 12 | (s[0] & 63) << 6 | (s[1] & 63); s += 2; }
    else if (c >= 0xf0 && c < 0xf5 && s + 2 < e && (s[0] & 0xc0) == 0x80 && (s[1] & 0xc0) == 0x80 && (s[2] & 0xc0) == 0x80) { c = (c & 7) << 18 | (s[0] & 63) << 12 | (s[1] & 63) << 6 | (s[2] & 63); s += 3; } *p = s; return c; }
static void qb_u8(QB *b, int c) { if (c < 128) qb_c(b, c); else if (c < 0x800) { qb_c(b, 0xc0 | c >> 6); qb_c(b, 0x80 | (c & 63)); } else if (c < 0x10000) { qb_c(b, 0xe0 | c >> 12); qb_c(b, 0x80 | (c >> 6 & 63)); qb_c(b, 0x80 | (c & 63)); } else { qb_c(b, 0xf0 | c >> 18); qb_c(b, 0x80 | (c >> 12 & 63)); qb_c(b, 0x80 | (c >> 6 & 63)); qb_c(b, 0x80 | (c & 63)); } }
static int q_low(int c) { if (c < 128) return c >= 'A' && c <= 'Z' ? c + 32 : c; if ((c >= 0xc0 && c <= 0xde && c != 0xd7) || (c >= 0x391 && c <= 0x3a9) || (c >= 0x410 && c <= 0x42f)) return c + 32; if (c == 0x130) return 'i'; if (c == 0x178) return 0xff;
    if ((c >= 0x100 && c <= 0x137) || (c >= 0x14a && c <= 0x177) || (c >= 0x1e00 && c <= 0x1e95) || (c >= 0x1ea0 && c <= 0x1eff) || (c >= 0x460 && c <= 0x481) || (c >= 0x48a && c <= 0x4bf) || (c >= 0x4d0 && c <= 0x52f)) return c | 1; if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17e)) return c & 1 ? c + 1 : c;
    if (c >= 0x400 && c <= 0x40f) return c + 80; if (c == 0x386) return 0x3ac; if (c >= 0x388 && c <= 0x38a) return c + 37; if (c == 0x38c) return 0x3cc; if (c == 0x38e || c == 0x38f) return c + 63; if (c >= 0x531 && c <= 0x556) return c + 48; return c; }
static int q_up(int c) { if (c < 128) return c >= 'a' && c <= 'z' ? c - 32 : c; if (c == 0xff) return 0x178; if (c == 0x3c2) return 0x3a3; if (c == 0x131) return 'I'; for (int k = 0; k < 6; k++) { static const int d[] = { 32, 1, 80, 48, 37, 38 }; if (c > d[k] && q_low(c - d[k]) == c && c - d[k] > 127) return c - d[k]; } for (int k = 63; k <= 64; k++) if (q_low(c - k) == c) return c - k; return c; }
static QV q_case(QV s, int up) { size_t i = 0; for (; i < s.n; i++) if (s.p[i] > 127) break; if (i == s.n) { u8 *q = qa(&sq_tmp, s.n); for (i = 0; i < s.n; i++) q[i] = up ? q_up(s.p[i]) : q_low(s.p[i]); return qv_s(Q_TEXT, q, s.n); }
    QB b = { 0 }; const u8 *p = s.p, *e = p + s.n; while (p < e) { const u8 *o = p; int c = q_u8(&p, e); if (p == o + 1 && c > 127) qb_c(&b, c); else qb_u8(&b, up ? q_up(c) : q_low(c)); } return qv_s(Q_TEXT, b.p, b.n); }
static i64 q_chars(QV s) { i64 n = 0; for (u32 i = 0; i < s.n; i++) n += (s.p[i] & 0xc0) != 0x80; return n; }
static u32 q_charat(QV s, i64 k) { u32 i = 0; while (i < s.n && k > 0) { i++; while (i < s.n && (s.p[i] & 0xc0) == 0x80) i++; k--; } return i; } /* byte offset of character k */
/* ---- json: read in place, never trusted to be well formed */
#define QJ_DEEP 200
static const u8 *qj_ws(const u8 *p, const u8 *e) { while (p < e && (*p == ' ' || *p == '\n' || *p == '\t' || *p == '\r')) p++; return p; }
static const u8 *qj_skipstr(const u8 *p, const u8 *e) { for (p++; p < e; p++) { if (*p == '\\') { if (++p >= e) return 0; } else if (*p == '"') return p + 1; else if (*p < 32) return 0; } return 0; }
static const u8 *qj_skip(const u8 *p, const u8 *e, int dep) { /* past one value, or 0 */
    p = qj_ws(p, e); if (p >= e || dep > QJ_DEEP) return 0;
    if (*p == '"') return qj_skipstr(p, e);
    if (*p == '{' || *p == '[') { int ob = *p == '{', c = ob ? '}' : ']'; p = qj_ws(p + 1, e); if (p < e && *p == c) return p + 1;
        for (;;) { if (ob) { p = qj_ws(p, e); if (p >= e || *p != '"' || !(p = qj_skipstr(p, e))) return 0; p = qj_ws(p, e); if (p >= e || *p++ != ':') return 0; } if (!(p = qj_skip(p, e, dep + 1))) return 0; p = qj_ws(p, e); if (p >= e) return 0; if (*p == c) return p + 1; if (*p++ != ',') return 0; } }
    static const char *w[] = { "true", "false", "null" }; for (int i = 0; i < 3; i++) { size_t n = strlen(w[i]); if ((size_t)(e - p) >= n && !memcmp(p, w[i], n)) return p + n; }
    const u8 *q = p; if (p < e && *p == '-') p++; const u8 *d = p; while (p < e && isdigit(*p)) p++; if (p == d || (*d == '0' && p > d + 1)) return 0; if (p < e && *p == '.') { d = ++p; while (p < e && isdigit(*p)) p++; if (p == d) return 0; } if (p < e && (*p | 32) == 'e') { p++; if (p < e && (*p == '-' || *p == '+')) p++; d = p; while (p < e && isdigit(*p)) p++; if (p == d) return 0; } return p > q ? p : 0;
}
static int qj_ok(QV j) { const u8 *e = j.p + j.n, *p = qj_skip(j.p, e, 0); return p && qj_ws(p, e) == e; }
static QV qj_unesc(const u8 *p, const u8 *e) { /* the string between p (its quote) and e (past its closing quote) */
    p++; e--; const u8 *q = memchr(p, '\\', e - p); if (!q) return qv_s(Q_TEXT, p, e - p); QB b = { 0 };
    while (p < e) { if (*p != '\\') { qb_c(&b, *p++); continue; } int c = p[1]; p += 2;
        if (c == 'u' && e - p >= 4) { int v = 0; for (int i = 0; i < 4; i++) { int h = hexv(p[i]); v = v << 4 | (h < 0 ? 0 : h); } p += 4; if (v >= 0xd800 && v < 0xdc00 && e - p >= 6 && p[0] == '\\' && p[1] == 'u') { int w = 0; for (int i = 2; i < 6; i++) { int h = hexv(p[i]); w = w << 4 | (h < 0 ? 0 : h); } if (w >= 0xdc00 && w < 0xe000) { v = 0x10000 + ((v - 0xd800) << 10) + (w - 0xdc00); p += 6; } } qb_u8(&b, v); }
        else qb_c(&b, c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c == 'b' ? '\b' : c == 'f' ? '\f' : c); }
    return qv_s(Q_TEXT, b.p, b.n);
}
static void qb_js(QB *b, const u8 *p, size_t n) { qb_c(b, '"'); for (size_t i = 0; i < n; i++) { u8 c = p[i]; if (c == '"' || c == '\\') { qb_c(b, '\\'); qb_c(b, c); } else if (c == '\n') qb_z(b, "\\n"); else if (c == '\t') qb_z(b, "\\t"); else if (c == '\r') qb_z(b, "\\r"); else if (c == '\b') qb_z(b, "\\b"); else if (c == '\f') qb_z(b, "\\f"); else if (c < 32) qb_f(b, "\\u%04x", c); else qb_c(b, c); } qb_c(b, '"'); }
typedef struct { const u8 *k, *ke, *v, *ve; } QJm; /* a member (k 0 in an array) */
static int qj_kids(QV j, QJm **out) { /* the members of a well formed object or array, or -1 */
    const u8 *e = j.p + j.n, *p = qj_ws(j.p, e); if (p >= e || (*p != '{' && *p != '[')) return -1; int ob = *p == '{', n = 0, cap = 8; QJm *m = qa(&sq_tmp, cap * sizeof *m); p = qj_ws(p + 1, e);
    while (p < e && *p != '}' && *p != ']') { QJm x = { 0 }; if (ob) { x.k = p; if (*p != '"' || !(p = qj_skipstr(p, e))) return -1; x.ke = p; p = qj_ws(p, e); if (p >= e || *p++ != ':') return -1; p = qj_ws(p, e); } x.v = p; if (!(p = qj_skip(p, e, 0))) return -1; x.ve = p;
        if (n == cap) { QJm *q = qa(&sq_tmp, 2 * cap * sizeof *m); memcpy(q, m, n * sizeof *m); m = q; cap *= 2; } m[n++] = x; p = qj_ws(p, e); if (p < e && *p == ',') p = qj_ws(p + 1, e); }
    *out = m; return n;
}
static int qj_kcmp(const void *a, const void *b) { const QV *x = a, *y = b; if (x->n != y->n) return x->n < y->n ? -1 : 1; int c = memcmp(x->p, y->p, x->n); return c ? c : x->pad[0] == y->pad[0] ? (x + 1)->i < (y + 1)->i ? -1 : 1 : 0; }
static void qb_jsonb(QB *b, QV j, int dep) { /* as jsonb writes it: keys by length then bytes, the last of equal keys, ", " and ": " */
    const u8 *e = j.p + j.n, *p = qj_ws(j.p, e); if (p >= e || dep > QJ_DEEP) { qb_put(b, j.p, j.n); return; }
    if (*p == '{') { QJm *m; int n = qj_kids(j, &m); if (n < 0) { qb_put(b, j.p, j.n); return; } QV *s = qa(&sq_tmp, 2 * (n + 1) * sizeof(QV)); for (int i = 0; i < n; i++) { s[2 * i] = qj_unesc(m[i].k, m[i].ke); s[2 * i].pad[0] = 0; s[2 * i + 1] = qv_i(Q_I8, i); }
        if (n > 1) qsort(s, n, 2 * sizeof(QV), qj_kcmp); qb_c(b, '{'); int any = 0; for (int i = 0; i < n; i++) { if (i + 1 < n && s[2 * i].n == s[2 * i + 2].n && !memcmp(s[2 * i].p, s[2 * i + 2].p, s[2 * i].n)) continue; if (any++) qb_z(b, ", "); qb_js(b, s[2 * i].p, s[2 * i].n); qb_z(b, ": "); QJm *x = &m[s[2 * i + 1].i]; qb_jsonb(b, qv_s(Q_JSONB, x->v, x->ve - x->v), dep + 1); } qb_c(b, '}'); }
    else if (*p == '[') { QJm *m; int n = qj_kids(j, &m); if (n < 0) { qb_put(b, j.p, j.n); return; } qb_c(b, '['); for (int i = 0; i < n; i++) { if (i) qb_z(b, ", "); qb_jsonb(b, qv_s(Q_JSONB, m[i].v, m[i].ve - m[i].v), dep + 1); } qb_c(b, ']'); }
    else if (*p == '"') { const u8 *q = qj_skipstr(p, e); if (!q) { qb_put(b, j.p, j.n); return; } QV s = qj_unesc(p, q); qb_js(b, s.p, s.n); }
    else { while (e > p && isspace(e[-1])) e--; int x = 0; for (const u8 *q = p; q < e; q++) x |= (*q | 32) == 'e' && *p != 't' && *p != 'f' && *p != 'n'; QNum n; if (x && q_parsen(p, e - p, &n)) qb_num(b, n); else qb_put(b, p, e - p); }
}
static QV qj_norm(QV j) { QB b = { 0 }; qb_jsonb(&b, j, 0); return qv_s(Q_JSONB, b.p, b.n); }
static int qj_kind(QV j) { const u8 *p = qj_ws(j.p, j.p + j.n); return p < j.p + j.n ? *p : 0; } /* { [ " t f n or a digit */
static QV qj_get(QV j, QV k) { /* -> 'key': the last member of that name */
    if (qj_kind(j) != '{') return qv_null; const u8 *e = j.p + j.n, *p = qj_ws(j.p, e) + 1; QV r = qv_null;
    for (;;) { p = qj_ws(p, e); if (p >= e || *p != '"') return r; const u8 *k0 = p, *k1 = qj_skipstr(p, e); if (!k1) return r; p = qj_ws(k1, e); if (p >= e || *p++ != ':') return r; p = qj_ws(p, e); const u8 *v = p; if (!(p = qj_skip(p, e, 0))) return r;
        QV n = qj_unesc(k0, k1); if (n.n == k.n && !memcmp(n.p, k.p, k.n)) r = qv_s(j.t, v, p - v); p = qj_ws(p, e); if (p >= e || *p++ != ',') return r; }
}
static QV qj_at(QV j, i64 i) { if (qj_kind(j) != '[') return qv_null; QJm *m; int n = qj_kids(j, &m); if (i < 0) i += n; return i < 0 || i >= n ? qv_null : qv_s(j.t, m[i].v, m[i].ve - m[i].v); }
static QV qj_text(QV j) { /* ->>: a string's contents, json null as NULL, anything else as written */
    if (!j.t) return j; int c = qj_kind(j); if (c == 'n') return qv_null; const u8 *e = j.p + j.n, *p = qj_ws(j.p, e); if (c == '"') { const u8 *q = qj_skipstr(p, e); return q ? qj_unesc(p, q) : qv_null; } QV r = j.t == Q_JSONB ? qj_norm(j) : j; r.t = Q_TEXT; return r; }
static int qj_has(QV a, QV b, int dep) { /* a @> b */
    int x = qj_kind(a), y = qj_kind(b); QJm *m, *k; if (dep > QJ_DEEP) return 0;
    if (y == '{') { if (x != '{') return 0; int n = qj_kids(b, &k); for (int i = 0; i < n; i++) { QV v = qj_get(a, qj_unesc(k[i].k, k[i].ke)); if (!v.t || !qj_has(v, qv_s(Q_JSONB, k[i].v, k[i].ve - k[i].v), dep + 1)) return 0; } return 1; }
    if (x == '[') { int n = qj_kids(a, &m), nb = 1; QJm one = { 0, 0, b.p, b.p + b.n }; k = &one; if (y == '[') nb = qj_kids(b, &k); else if (dep) return 0; for (int i = 0; i < nb; i++) { int ok = 0; for (int h = 0; h < n && !ok; h++) { QV u = qv_s(Q_JSONB, m[h].v, m[h].ve - m[h].v), w = qv_s(Q_JSONB, k[i].v, k[i].ve - k[i].v); int c = qj_kind(u), d = qj_kind(w); if ((c == '[') == (d == '[') && (c == '{') == (d == '{')) ok = qj_has(u, w, dep + 1); } if (!ok) return 0; } return 1; }
    if (y == '[' || x == '{') return 0; QV u = qj_norm(a), w = qj_norm(b); QNum p, q; if (x != '"' && y != '"' && q_parsen(u.p, u.n, &p) && q_parsen(w.p, w.n, &q)) return !q_cmpn(p, q); return u.n == w.n && !memcmp(u.p, w.p, u.n); }
/* ---- text forms and casts */
static const char *q_tyname(int t) { static char b[4][48]; static int k; if (!(t & Q_ARR)) return sq_tyn[QT_(t)]; char *s = b[k++ & 3]; snprintf(s, 48, "%s[]", sq_tyn[QT_(t)]); return s; }
static void qb_val(QB *b, QV v) {
    if (v.t & Q_ARR) { qb_c(b, '{'); for (i64 i = 0; i < v.a->n; i++) { if (i) qb_c(b, ','); QV x = v.a->e[i]; if (!x.t) { qb_z(b, "NULL"); continue; } QB o = { 0 }; qb_val(&o, x); int q = !o.n || (o.n == 4 && !strncasecmp((char *)o.p, "null", 4)); for (size_t j = 0; j < o.n; j++) q |= !!strchr("{},\"\\ \t\n\r\v\f", o.p[j]) && o.p[j]; if (!q) qb_put(b, o.p, o.n); else { qb_c(b, '"'); for (size_t j = 0; j < o.n; j++) { if (o.p[j] == '"' || o.p[j] == '\\') qb_c(b, '\\'); qb_c(b, o.p[j]); } qb_c(b, '"'); } } qb_c(b, '}'); return; }
    switch (v.t) { case Q_NUL: return; case Q_BOOL: qb_c(b, v.i ? 't' : 'f'); return; case Q_I4: case Q_I8: qb_f(b, "%lld", (long long)v.i); return; case Q_NUM: qb_num(b, *v.m); return; case Q_FLT: { char t[40]; q_ftoa(v.f, t); qb_z(b, t); return; }
    case Q_DATE: qb_date(b, v.i); return; case Q_TIME: qb_tod(b, v.i); return; case Q_TS: case Q_TZ: { i64 d = q_fdiv(v.i, Q_DAY); qb_date(b, d); qb_c(b, ' '); qb_tod(b, v.i - d * Q_DAY); if (v.t == Q_TZ) qb_z(b, "+00"); return; } case Q_IVL: qb_ivl(b, v.v); return;
    case Q_JSONB: qb_jsonb(b, v, 0); return; case Q_BYTEA: qb_z(b, "\\x"); for (u32 i = 0; i < v.n; i++) qb_f(b, "%02x", v.p[i]); return; default: qb_put(b, v.p, v.n); }
}
static QV q_totext(QV v) { if (!v.t) return v; if (v.t == Q_TEXT || v.t == Q_UNK || v.t == Q_JSON || v.t == Q_UUID) { v.t = Q_TEXT; return v; } if (v.t == Q_BOOL) return qv_z(Q_TEXT, v.i ? "true" : "false"); QB b = { 0 }; qb_val(&b, v); return qv_s(Q_TEXT, b.p, b.n); }
static void q_bad(QV v, int t) { sq_err("invalid input syntax for type %s: \"%.*s\"", q_tyname(t), (int)(v.n > 80 ? 80 : v.n), v.p); }
static QV q_cast(QV v, int t); static QV q_parsearr(QV v, int et);
static QV q_fromtext(QV v, int t) {
    if (t & Q_ARR) return q_parsearr(v, QT_(t)); size_t a = 0, z = v.n; while (a < z && isspace(v.p[a])) a++; while (z > a && isspace(v.p[z - 1])) z--; const u8 *p = v.p + a; size_t n = z - a; QNum m;
    switch (t) { case Q_TEXT: v.t = Q_TEXT; return v;
    case Q_BOOL: { static const char *y[] = { "t", "true", "y", "yes", "on", "1" }, *f[] = { "f", "false", "n", "no", "off", "0" }; for (int i = 0; i < 6; i++) { if (q_word(p, n, y[i])) return qv_b(1); if (q_word(p, n, f[i])) return qv_b(0); } q_bad(v, t); }
    case Q_I4: case Q_I8: { for (size_t i = 0; i < n; i++) if (!isdigit(p[i]) && !(i == 0 && (*p == '-' || *p == '+'))) q_bad(v, t); if (!q_parsen(p, n, &m)) q_bad(v, t); i64 i = q_ntoi(m); if (t == Q_I4 && i != (int)i) sq_err("integer out of range"); return qv_i(t, i); }
    case Q_NUM: if (!q_parsen(p, n, &m)) q_bad(v, t); return qv_n(m.m, m.s);
    case Q_FLT: { char b[400], *e; if (!n || n >= sizeof b) q_bad(v, t); memcpy(b, p, n); b[n] = 0; double d = strtod(b, &e); if (*e || strpbrk(b, "xX")) q_bad(v, t); return qv_f(d); }
    case Q_DATE: case Q_TS: case Q_TZ: { i64 us, off; int ho, ht; if (!q_parset(p, n, &us, &off, &ho, &ht)) q_bad(v, t); if (t == Q_DATE) return qv_i(t, q_fdiv(us, Q_DAY)); return qv_i(t, t == Q_TZ ? q_ckts((I128)us - off) : us); }
    case Q_TIME: { QIvl i; if (!memchr(p, ':', n) || !q_parsev(p, n, &i) || i.mo || i.d || i.us < 0 || i.us > Q_DAY) q_bad(v, t); return qv_i(t, i.us); }
    case Q_IVL: { QIvl i; if (!q_parsev(p, n, &i)) q_bad(v, t); return qv_v(i.mo, i.d, i.us); }
    case Q_JSON: case Q_JSONB: v.t = t; if (!qj_ok(v)) q_bad(v, t); return v;
    case Q_UUID: { int k = 0; u8 *q = qa(&sq_tmp, 36); for (size_t i = 0; i < n; i++) { if (p[i] == '-' || p[i] == '{' || p[i] == '}') continue; if (hexv(p[i]) < 0 || k == 36) q_bad(v, t); if (k == 8 || k == 13 || k == 18 || k == 23) q[k++] = '-'; q[k++] = tolower(p[i]); } if (k != 36) q_bad(v, t); return qv_s(t, q, 36); }
    case Q_BYTEA: { if (n < 2 || p[0] != '\\' || p[1] != 'x' || n & 1) { v.t = t; return v; } u8 *q = qa(&sq_tmp, n / 2); for (size_t i = 2; i < n; i += 2) { int h = hexv(p[i]), l = hexv(p[i + 1]); if (h < 0 || l < 0) q_bad(v, t); q[i / 2 - 1] = h << 4 | l; } return qv_s(t, q, n / 2 - 1); } }
    sq_err("cannot read text as %s", q_tyname(t)); return v;
}
static QV q_parsearr(QV v, int et) { /* {a,"b c",NULL} */
    const u8 *p = v.p, *e = p + v.n; while (p < e && isspace(*p)) p++; if (p >= e || *p++ != '{') q_bad(v, Q_ARR | et); int cap = 8, n = 0; QV *x = qa(&sq_tmp, cap * sizeof *x); while (p < e && isspace(*p)) p++; if (p < e && *p == '}') return qv_a(et, qv_arr(0));
    for (;;) { while (p < e && isspace(*p)) p++; QB b = { 0 }; int q = 0; if (p < e && *p == '"') { q = 1; p++; while (p < e && *p != '"') { if (*p == '\\' && p + 1 < e) p++; qb_c(&b, *p++); } if (p >= e) q_bad(v, Q_ARR | et); p++; } else { while (p < e && *p != ',' && *p != '}') { if (*p == '{') sq_err("arrays of arrays are not supported"); if (*p == '\\' && p + 1 < e) p++; qb_c(&b, *p++); } while (b.n && isspace(b.p[b.n - 1])) b.n--; }
        if (n == cap) { QV *y = qa(&sq_tmp, 2 * cap * sizeof *y); memcpy(y, x, n * sizeof *y); x = y; cap *= 2; } x[n++] = !q && b.n == 4 && !strncasecmp((char *)b.p, "null", 4) ? qv_null : q_fromtext(qv_s(Q_TEXT, b.p, b.n), et);
        while (p < e && isspace(*p)) p++; if (p >= e) q_bad(v, Q_ARR | et); if (*p == '}') break; if (*p++ != ',') q_bad(v, Q_ARR | et); }
    QArr *a = qv_arr(n); memcpy(a->e, x, n * sizeof *x); return qv_a(et, a);
}
static void qb_json(QB *b, QV v) { /* to_json */
    if (!v.t) { qb_z(b, "null"); return; } if (v.t & Q_ARR) { qb_c(b, '['); for (i64 i = 0; i < v.a->n; i++) { if (i) qb_c(b, ','); qb_json(b, v.a->e[i]); } qb_c(b, ']'); return; }
    switch (v.t) { case Q_BOOL: qb_z(b, v.i ? "true" : "false"); return; case Q_I4: case Q_I8: case Q_NUM: case Q_JSON: case Q_JSONB: qb_val(b, v); return; case Q_FLT: if (v.f - v.f == 0) { qb_val(b, v); return; } /* fall through */
    default: { QB t = { 0 }; if (v.t == Q_TS || v.t == Q_TZ) { i64 d = q_fdiv(v.i, Q_DAY); qb_date(&t, d); qb_c(&t, 'T'); qb_tod(&t, v.i - d * Q_DAY); if (v.t == Q_TZ) qb_z(&t, "+00:00"); } else qb_val(&t, v); qb_js(b, t.p, t.n); } }
}
static QV q_cast(QV v, int t) {
    int f = v.t; if (!f || f == t) return v; if (f == Q_UNK) f = Q_TEXT;
    if ((f & Q_ARR) && (t & Q_ARR)) { QArr *a = qv_arr(v.a->n); for (i64 i = 0; i < a->n; i++) a->e[i] = q_cast(v.a->e[i], QT_(t)); return qv_a(QT_(t), a); }
    if (t == Q_TEXT) return q_totext(v); if (f == Q_TEXT) return q_fromtext(v, t);
    double d;
    switch (t) { case Q_BOOL: if (f == Q_I4) return qv_b(v.i != 0); break;
    case Q_I4: case Q_I8: { i64 i; if (f == Q_I4 || f == Q_I8 || (f == Q_BOOL && t == Q_I4)) i = v.i; else if (f == Q_NUM) i = q_ntoi(*v.m); else if (f == Q_FLT) { d = rint(v.f); if (!(d >= -9223372036854775808.0 && d < 9223372036854775808.0)) sq_err("%s out of range", q_tyname(t)); i = (i64)d; } else break; if (t == Q_I4 && i != (int)i) sq_err("integer out of range"); return qv_i(t, i); }
    case Q_NUM: if (f == Q_I4 || f == Q_I8) return qv_n(v.i, 0); if (f == Q_FLT) { QNum n = q_dton(v.f); return qv_n(n.m, n.s); } break;
    case Q_FLT: if (f == Q_I4 || f == Q_I8) return qv_f((double)v.i); if (f == Q_NUM) return qv_f(q_ntod(*v.m)); break;
    case Q_DATE: if (f == Q_TS || f == Q_TZ) return qv_i(t, q_fdiv(v.i, Q_DAY)); break;
    case Q_TS: case Q_TZ: if (f == Q_DATE) return qv_i(t, q_mkts(v.i, 0)); if (f == Q_TS || f == Q_TZ) return qv_i(t, v.i); break;
    case Q_TIME: if (f == Q_TS || f == Q_TZ) return qv_i(t, v.i - q_fdiv(v.i, Q_DAY) * Q_DAY); if (f == Q_IVL) return qv_i(t, ((v.v->us % Q_DAY) + Q_DAY) % Q_DAY); break;
    case Q_IVL: if (f == Q_TIME) return qv_v(0, 0, v.i); break;
    case Q_JSON: case Q_JSONB: if (f == Q_JSON || f == Q_JSONB) { v.t = t; return v; } break; case Q_BYTEA: break; }
    if (f == Q_JSONB || f == Q_JSON) { int c = qj_kind(v); QV x = qj_text(v); if (t == Q_BOOL ? c == 't' || c == 'f' : (t == Q_I4 || t == Q_I8 || t == Q_NUM || t == Q_FLT) && (isdigit(c) || c == '-')) { if (t == Q_I4 || t == Q_I8) return q_cast(q_fromtext(x, Q_NUM), t); return q_fromtext(x, t); } sq_err("cannot cast jsonb %s to type %s", c == '{' ? "object" : c == '[' ? "array" : c == '"' ? "string (use ->> for its text)" : c == 'n' ? "null" : "value", q_tyname(t)); }
    sq_err("cannot cast type %s to %s", q_tyname(f), q_tyname(t)); return v;
}
/* ---- order and hash (both values of one type, neither NULL) */
static int q_bcmp(const u8 *a, u32 n, const u8 *b, u32 m) { int c = memcmp(a, b, n < m ? n : m); return c ? c : (n > m) - (n < m); }
static int q_cmp(QV a, QV b) {
    if (a.t & Q_ARR) { for (i64 i = 0; i < a.a->n && i < b.a->n; i++) { QV x = a.a->e[i], y = b.a->e[i]; int c = !x.t || !y.t ? !x.t - !y.t : q_cmp(x, y); if (c) return c; } return (a.a->n > b.a->n) - (a.a->n < b.a->n); }
    switch (a.t) { case Q_NUL: return 0; case Q_NUM: return q_cmpn(*a.m, *b.m); case Q_FLT: return a.f != a.f ? b.f == b.f : b.f != b.f ? -1 : (a.f > b.f) - (a.f < b.f); case Q_IVL: { I128 x = q_ivus(a.v), y = q_ivus(b.v); return (x > y) - (x < y); }
    case Q_JSONB: a = qj_norm(a); b = qj_norm(b); /* fall through */ case Q_TEXT: case Q_UNK: case Q_UUID: case Q_BYTEA: case Q_JSON: return q_bcmp(a.p, a.n, b.p, b.n); default: return (a.i > b.i) - (a.i < b.i); }
}
static int q_same(QV a, QV b) { if (!a.t || !b.t) return !a.t && !b.t; if (a.t == b.t && (a.t == Q_TEXT || a.t == Q_UUID)) return a.n == b.n && !memcmp(a.p, b.p, a.n); return !q_cmp(a, b); }
static u64 q_mix(u64 h, u64 x) { h ^= x; h *= 0x9E3779B97F4A7C15ULL; return h ^ h >> 29; }
static u64 q_hash(u64 h, QV v) {
    if (v.t & Q_ARR) { for (i64 i = 0; i < v.a->n; i++) h = q_hash(h, v.a->e[i]); return q_mix(h, v.a->n); }
    switch (v.t) { case Q_NUL: return q_mix(h, 0x7ab); case Q_NUM: { QNum n = *v.m; while (n.s && n.m % 10 == 0) { n.m /= 10; n.s--; } return q_mix(q_mix(h, (u64)n.m), n.m ? n.s : 0); } case Q_FLT: { double d = v.f == 0 ? 0 : v.f; u64 x; memcpy(&x, &d, 8); return q_mix(h, x); } case Q_IVL: return q_mix(h, (u64)q_ivus(v.v));
    case Q_JSONB: v = qj_norm(v); /* fall through */ case Q_TEXT: case Q_UNK: case Q_UUID: case Q_BYTEA: case Q_JSON: { const u8 *p = v.p; u32 n = v.n; while (n >= 8) { u64 x; memcpy(&x, p, 8); h = q_mix(h, x); p += 8; n -= 8; } u64 x = 0; memcpy(&x, p, n); return q_mix(q_mix(h, x), v.n); } default: return q_mix(h, (u64)v.i); }
}
