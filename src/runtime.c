/* ------------------------------------------------------------ code store and cache */
static u8 *code_region; static size_t code_used, code_cap = 1UL << 30;
typedef struct { H key; void *p; int len; } CEnt;
static CEnt *cache; static int cache_cap, cache_n;
static u64 cache_hits, cache_misses;
#ifndef PURE_BUILD_ID
#define PURE_BUILD_ID 0
#endif
static H code_key(Def *d, int arch, int trc) {
    /* what the machine code depends on: the body with callees as slot ids, own slot id, target, mode */
    Buf b = { 0 }; bput(&b, &d->sh, 16); bput(&b, &d->sym, 4); u8 t[2] = { (u8)arch, (u8)trc }; bput(&b, t, 2); u64 bid[2] = { PURE_BUILD_ID, SLOTS_P }; bput(&b, bid, 16); /* the compiler itself, and the table addresses its code names */
    for (int i = 0; i < d->ncallees; i++) { bput(&b, &d->callees[i], 4); Def *c = defs[d->callees[i]]; if (c && c->kind == D_REC) bput(&b, &c->sh, 16); else if (!trc) rk_int(&b, c); } /* field offsets and types; which calls return ints (rc_int) */
    if (d->body && !trc) inl_key(&b, d); /* the bodies copied in by inlining */
    H h = hbytes(b.p, b.n); free(b.p); return h;
}
static CEnt *cache_find(H k, int insert) {
    /* sized to the program, not preallocated: a sparse 128 MB table costs a page fault per insert */
    if (!cache || (insert && 2 * (cache_n + 1) > cache_cap)) {
        CEnt *o = cache; int oc = cache ? cache_cap : 0; cache_cap = cache ? cache_cap * 2 : cache_cap ? cache_cap : 1 << 12;
        cache = xcalloc(cache_cap, sizeof(CEnt)); cache_n = 0;
        for (int i = 0; i < oc; i++) if (o[i].p) *cache_find(o[i].key, 1) = o[i];
        free(o);
    }
    for (u64 i = k.a & (cache_cap - 1);; i = (i + 1) & (cache_cap - 1)) {
        if (!cache[i].p) { if (!insert) return NULL; cache[i].key = k; cache_n++; return &cache[i]; }
        if (heq(cache[i].key, k)) return &cache[i];
    }
}
#if defined(__APPLE__)
/* Apple silicon forbids plain RWX pages: MAP_JIT pages are writable or executable
 * per thread, toggled around each write, and the icache is flushed explicitly. */
#include <pthread.h>
#include <libkern/OSCacheControl.h>
static void *install(const u8 *code, int len) {
    if (!code_region) { code_region = mmap(NULL, code_cap, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0); if (code_region == MAP_FAILED) die("mmap code (MAP_JIT)"); }
    code_used = (code_used + 15) & ~15UL; if (code_used + len > code_cap) die("code region full");
    u8 *p = code_region + code_used;
    pthread_jit_write_protect_np(0); memcpy(p, code, len); pthread_jit_write_protect_np(1);
    code_used += len; sys_icache_invalidate(p, len); return p;
}
#else
static void *install(const u8 *code, int len) {
    if (!code_region) { code_region = mmap(NULL, code_cap, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (code_region == MAP_FAILED) die("mmap code"); }
    code_used = (code_used + 15) & ~15UL; if (code_used + len > code_cap) die("code region full");
    u8 *p = code_region + code_used; memcpy(p, code, len); code_used += len;
    __builtin___clear_cache((char *)p, (char *)p + len); return p;
}
#endif
/* The arena: every top-level call (a test, a run, later a request) starts from
 * an empty arena and nothing outlives the call except its result, so no GC is
 * needed.  Exhaustion is a resource trap, like a stack overflow: it is not a
 * value, and proofs are about executions that do not trap. */
static u64 *arena_ctl; static u8 *arena_base; static size_t arena_size = 1UL << 34;
static int trap_where(u64 pc, char *b, int n); /* store.c: the definition whose code holds pc, as " in NAME (FILE:LINE)" */
static size_t arena_limit; /* pure run and programs: the arena stops at this many bytes (arena_cap), so running out is this trap, not the OOM killer */
static void trap_msg(u64 pc) {
    char b[1024]; int n = snprintf(b, sizeof b, "pure: out of memory (the arena's %zu MB) or an array longer than 2^32 (resource trap)", (arena_limit ? arena_limit : arena_size) >> 20);
    n += pc ? trap_where(pc, b + n, (int)sizeof b - n - 2) : 0; b[n++] = '\n'; if (write(2, b, n)) {} _exit(3);
}
static void on_trap(int sig) { (void)sig; trap_msg(0); }
static void on_trap_at(int sig, siginfo_t *si, void *uc) { (void)sig; (void)si; trap_msg(os_trap_pc(uc)); }
static void arena_init(void) {
    arena_ctl = (u64 *)ARENA; /* mapped with the tables (runtime_init) */
    for (; arena_size >= 1UL << 24; arena_size >>= 1) { arena_base = mmap(NULL, arena_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); if (arena_base != MAP_FAILED) break; }
    if (arena_base == MAP_FAILED) die("mmap arena");
    arena_ctl[1] = (u64)arena_base + arena_size;
    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = on_trap_at; sa.sa_flags = SA_SIGINFO; sigaction(SIGILL, &sa, 0); sigaction(SIGTRAP, &sa, 0);
}
static void arena_reset(void) { arena_ctl[0] = (u64)arena_base; }
/* ARENA[2]: loops whose steps leave nothing behind return the arena to where it was each step (codegen.c rc_scalar).
 * Off unless a driver turns it on.  A handler's read and write logs outlive the steps they were made in, so while it
 * is on they hold copies of keys that lie in the arena (src/db.c db_lk). */
/* one run's arena limit: PURE_ARENA_MB, or three quarters of the memory the process may use (os_memory: a cgroup's
 * limit counts), so a program that runs out stops with the trap's message instead of being killed by the kernel */
static void arena_cap(void) {
    const char *v = getenv("PURE_ARENA_MB"); u64 c = v ? strtoull(v, 0, 10) << 20 : os_memory() / 4 * 3;
    if (c >= 1 << 24 && c < arena_size) { arena_limit = c; arena_ctl[1] = (u64)arena_base + c; }
}
static int rc_allowed(void) { const char *v = getenv("PURE_RECLAIM"); return !(v && *v == '0'); }
static u64 *slots[2];
static void pack_put(H k, const u8 *code, int len);
/* machine code for d in mode trc, from the cache (memory or pack) or freshly generated */
static void code_for(Def *d, int trc) {
    if (d->fix) return; /* a fixture's code is its stub (src/dbfile.c) */
    H k = code_key(d, HOST, trc); CEnt *c = cache_find(k, 0);
    d->ckey[trc] = k;
    if (c) { cache_hits++; d->code[trc] = c->p; d->codelen[trc] = c->len; }
    else { cache_misses++; int n = codegen(d, HOST, trc); c = cache_find(k, 1); c->p = install(cb, n); c->len = n; d->code[trc] = c->p; d->codelen[trc] = n; pack_put(k, cb, n); }
}
/* After sym's body (or a record's layout) changed: mark every definition whose production code
 * copied it in, transitively, and recompile them before production code next runs (prod_sync).
 * A caller whose key is unchanged did not inline sym, so neither did its callers through it, and
 * the walk stops there.  Traced code never inlines, so the edit loop pays only these key checks. */
static void perfmap(Def *d, int trc);
static int *dirty, ndirty, capdirty, reinlined;
static void reinline(int sym) {
    for (int i = 0; i < nrdeps[sym]; i++) { Def *u = defs[rdeps[sym][i]];
        if (!u || !u->code[0] || heq(code_key(u, HOST, 0), u->ckey[0])) continue;
        if (ndirty == capdirty) { capdirty = capdirty ? 2 * capdirty : 64; dirty = realloc(dirty, capdirty * sizeof(int)); } dirty[ndirty++] = u->sym;
        reinline(u->sym); }
}
static void prod_sync(void) {
    for (int i = 0; i < ndirty; i++) { Def *u = defs[dirty[i]];
        if (u && u->code[0] && !heq(code_key(u, HOST, 0), u->ckey[0])) { code_for(u, 0); slots[0][u->sym] = (u64)u->code[0]; perfmap(u, 0); reinlined++; } }
    ndirty = 0;
}
/* PURE_PERFMAP=1: name the generated code for `perf report` (/tmp/perf-PID.map, perf's JIT convention) */
static void perfmap(Def *d, int trc) {
    static FILE *f; static int on = -1; if (on < 0) { on = getenv("PURE_PERFMAP") != NULL; if (on) { char p[64]; snprintf(p, sizeof p, "/tmp/perf-%d.map", (int)getpid()); f = fopen(p, "w"); } }
    if (f && d->code[trc]) { fprintf(f, "%lx %x %s%s\n", (unsigned long)d->code[trc], d->codelen[trc], sym_name[d->sym], trc ? "@t" : ""); fflush(f); }
}
static int compile_def(Def *d, int trc) { code_for(d, trc); slots[trc][d->sym] = (u64)d->code[trc]; perfmap(d, trc); return d->codelen[trc]; }
static void runtime_init(void) {
    /* slots (production, traced), trace bytes, arena control: each mapped exactly there or not at all */
    for (;;) { u64 at[4] = { SLOTS_P, SLOTS_T, TRACE, ARENA }, len[4] = { 8UL * MAXSYM, 8UL * MAXSYM, MAXSYM, 16384 }; int k = 0;
        while (k < 4 && os_map_fixed(at[k], len[k])) k++;
        if (k == 4) break;
        while (k--) munmap((void *)at[k], len[k]);
#if defined(__APPLE__)
        if ((tbase += 0x1000000000UL) < 0x400000000000UL) continue;
#endif
        die("cannot map the slot tables at 0x%llx: the address is taken", (unsigned long long)SLOTS_P); }
    slots[0] = (u64 *)SLOTS_P; slots[1] = (u64 *)SLOTS_T;
    arena_init();
}
static void sym_init(void) {
    for (int p = 0; p < NPRIM; p++) prim_sym[p] = intern(prim_names[p], strlen(prim_names[p]));
#define I(v, s) v = intern(s, strlen(s))
    I(S_def, "def"); I(S_test, "test"); I(S_prove, "prove"); I(S_if, "if"); I(S_let, "let"); I(S_for, "for"); I(S_while, "while"); I(S_and, "and"); I(S_or, "or");
    I(S_db, "db"); I(S_int, "int"); I(S_bytes, "bytes"); I(S_arr, "arr"); I(S_len, "len"); I(S_get, "get"); I(S_bget, "bget"); I(S_rec, "rec"); I(S_new, "new"); I(S_dot, "."); I(S_sum, "sum"); I(S_make, "make"); I(S_case, "case"); I(S_contract, "contract");
#undef I
}

