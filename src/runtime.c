/* ------------------------------------------------------------ code store and cache */
static u8 *code_region; static size_t code_used, code_cap = 1UL << 30;
typedef struct { H key; void *p; int len; } CEnt;
static CEnt *cache; static int cache_cap = 1 << 22, cache_n;
static u64 cache_hits, cache_misses;
static H code_key(Def *d, int arch, int trc) {
    /* what the machine code depends on: the body with callees as slot ids, own slot id, target, mode */
    Buf b = { 0 }; bput(&b, &d->sh, 16); bput(&b, &d->sym, 4); u8 t[2] = { (u8)arch, (u8)trc }; bput(&b, t, 2);
    for (int i = 0; i < d->ncallees; i++) bput(&b, &d->callees[i], 4);
    H h = hbytes(b.p, b.n); free(b.p); return h;
}
static CEnt *cache_find(H k, int insert) {
    if (!cache) cache = xcalloc(cache_cap, sizeof(CEnt));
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
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0 /* a hint on macOS; runtime_init checks the address it got */
#endif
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
static u64 *slots[2];
static int compile_def(Def *d, int trc) {
    H k = code_key(d, HOST, trc); CEnt *c = cache_find(k, 0);
    if (c) { cache_hits++; d->code[trc] = c->p; d->codelen[trc] = c->len; }
    else { cache_misses++; int n = codegen(d, HOST, trc); c = cache_find(k, 1); c->p = install(cb, n); c->len = n; d->code[trc] = c->p; d->codelen[trc] = n; }
    slots[trc][d->sym] = (u64)d->code[trc]; return d->codelen[trc];
}
static void runtime_init(void) {
    for (int t = 0; t < 2; t++) {
        void *p = mmap((void *)(t ? SLOTS_T : SLOTS_P), 8UL * MAXSYM, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p != (void *)(t ? SLOTS_T : SLOTS_P)) die("mmap slots"); slots[t] = p;
    }
    if (mmap((void *)TRACE, MAXSYM, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != (void *)TRACE) die("mmap trace");
}
static void sym_init(void) {
    for (int p = 0; p < NPRIM; p++) prim_sym[p] = intern(prim_names[p], strlen(prim_names[p]));
#define I(v, s) v = intern(s, strlen(s))
    I(S_def, "def"); I(S_test, "test"); I(S_prove, "prove"); I(S_if, "if"); I(S_let, "let"); I(S_for, "for"); I(S_while, "while"); I(S_and, "and"); I(S_or, "or");
#undef I
}

