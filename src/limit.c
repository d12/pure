/* ---- --limit NAME=N/MS: rate limits counted in memory shared by the workers (docs/logging.md; #included by host.c)
 * For endpoints too busy to spend a database commit per request (lib/ratelimit.pure).  The framer's result may have
 * (limit bytes): lines "NAME KEY", one per limit that applies to the message (the client's address, an API key).  The
 * host counts each in a fixed window of MS ms and tells the entry through the input's (limited bytes): "" when every
 * limit admitted the message, else "NAME MS" for the first that refused it, MS the time until its window ends.  The
 * entry answers (a 429, say) as a function of that value, so a test passes "ip 1500" and sees the refusal.
 * Counters live in a table mapped before the fork: 65536 slots of (key hash, window << 20 | count), updated by
 * compare-and-swap, so workers never lock.  A key probes 8 slots; when all hold other live keys it takes the one with
 * the oldest window.  Losing a counter that way can only admit more, never refuse a client that is under its limit.
 * A result's (uncount bytes) names limits, separated by spaces, whose hit by this message is given back: the framer has no
 * database, so the entry is the first to know that a request (a staff account's, say) shouldn't use up its address's share.
 * Counts are per machine: across several servers each counts its own share (the db limiter is global). */
#define LM_SLOTS 65536
typedef struct { u64 key, wc; } LmSlot; typedef struct LmHit { LmSlot *s; u64 key, w; int d; } LmHit; /* a counted hit, for uncount */
static LmSlot *lm_tab; static struct { char name[32]; u64 n, ms; } lm_def[16]; static int lm_n; static u64 lm_refused;
static void lm_add(const char *spec) { /* NAME=N/MS */
    const char *eq = strchr(spec, '='), *sl = eq ? strchr(eq, '/') : 0; if (!eq || !sl || eq == spec || eq - spec >= 32 || lm_n == 16) die("--limit NAME=N/MS (at most 16)");
    long long n = atoll(eq + 1), ms = atoll(sl + 1); if (n < 1 || n > 1048575 || ms < 1) die("--limit %s: N from 1 to 1048575, MS at least 1", spec);
    memcpy(lm_def[lm_n].name, spec, eq - spec); lm_def[lm_n].name[eq - spec] = 0; lm_def[lm_n].n = n; lm_def[lm_n].ms = ms; lm_n++;
}
static void lm_setup(void) { if (!lm_n) return; lm_tab = mmap(0, LM_SLOTS * sizeof(LmSlot), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0); if (lm_tab == MAP_FAILED) die("serve: cannot map the --limit table"); }
static u64 lm_hash(const char *a, size_t an, const u8 *b, size_t bn) { u64 h = 1469598103934665603ULL; for (size_t i = 0; i < an; i++) h = (h ^ (u8)a[i]) * 1099511628211ULL; h = (h ^ 0) * 1099511628211ULL; for (size_t i = 0; i < bn; i++) h = (h ^ b[i]) * 1099511628211ULL; return h | 1; }
/* count one hit of key under limit d; 0 if admitted, else ms until its window ends */
static u64 lm_hit(Conn *cn, int d, const u8 *key, size_t kn, u64 now) {
    u64 h = lm_hash(lm_def[d].name, strlen(lm_def[d].name), key, kn), w = now / lm_def[d].ms & ((1ULL << 44) - 1); LmSlot *s = 0, *old = 0; u64 ow = ~0ULL;
    for (int p = 0; p < 8 && !s; p++) { LmSlot *t = &lm_tab[(h + p) & (LM_SLOTS - 1)]; u64 k = __atomic_load_n(&t->key, __ATOMIC_ACQUIRE);
        if (k == h) s = t; else if (!k) { u64 z = 0; if (__atomic_compare_exchange_n(&t->key, &z, h, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) || z == h) s = t; }
        else { u64 tw = __atomic_load_n(&t->wc, __ATOMIC_RELAXED) >> 20; if (tw < ow) { ow = tw; old = t; } } }
    if (!s) { s = old; __atomic_store_n(&s->wc, 0, __ATOMIC_RELAXED); __atomic_store_n(&s->key, h, __ATOMIC_RELEASE); } /* the stalest counter makes way */
    for (;;) { u64 o = __atomic_load_n(&s->wc, __ATOMIC_ACQUIRE), c = o >> 20 == w ? o & 1048575 : 0;
        if (c >= lm_def[d].n) { lm_refused++; u64 end = (now / lm_def[d].ms + 1) * lm_def[d].ms; return end > now ? end - now : 1; }
        if (__atomic_compare_exchange_n(&s->wc, &o, w << 20 | (c + 1), 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { if (!cn->lh) cn->lh = xcalloc(lm_n, sizeof *cn->lh); if (cn->nlh < lm_n) cn->lh[cn->nlh++] = (LmHit){ s, h, w, d }; return 0; } }
}
/* give back c's message's hits of the limits v names, each once, unless its window has ended or its counter made way for another key */
static void lm_uncount(Conn *c, i64 v) {
    const char *p = (const char *)v + 8, *e = p + *(i64 *)v; if (p == e) return;
    for (int i = 0; i < c->nlh; i++) { LmHit *l = &c->lh[i]; LmSlot *s = l->s; if (l->d < 0) continue;
        size_t n = strlen(lm_def[l->d].name); int f = 0; for (const char *q = p; q < e && !f; ) { const char *z = memchr(q, ' ', e - q); if (!z) z = e; f = (size_t)(z - q) == n && !memcmp(q, lm_def[l->d].name, n); q = z + 1; }
        if (!f) continue; l->d = -1; if (__atomic_load_n(&s->key, __ATOMIC_ACQUIRE) != l->key) continue;
        for (u64 o = __atomic_load_n(&s->wc, __ATOMIC_ACQUIRE); o >> 20 == l->w && (o & 1048575);) if (__atomic_compare_exchange_n(&s->wc, &o, o - 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) break; }
}
/* the framer's (limit bytes) for the message about to run: c->lim is "" or "NAME MS" */
static void lm_check(Conn *c, i64 v) {
    c->lim[0] = 0; c->nlh = 0; if (!lm_n || !v) return; const u8 *p = (const u8 *)v + 8, *e = p + *(i64 *)v; struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); u64 now = (u64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    while (p < e) { const u8 *nl = memchr(p, '\n', e - p); if (!nl) nl = e; const u8 *sp = memchr(p, ' ', nl - p);
        if (sp) { int d = -1; for (int i = 0; i < lm_n; i++) if (strlen(lm_def[i].name) == (size_t)(sp - p) && !memcmp(lm_def[i].name, p, sp - p)) d = i;
            if (d >= 0 && !c->lim[0]) { u64 r = lm_hit(c, d, sp + 1, nl - sp - 1, now); if (r) snprintf(c->lim, sizeof c->lim, "%s %llu", lm_def[d].name, (unsigned long long)r); } }
        p = nl + 1; }
}
