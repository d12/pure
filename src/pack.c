/* ------------------------------------------------------------ persistent code cache (pack file)
 * A cache directory holds two append-only files:
 *   syms        symbol names in id order, one per line.  Reloading them before anything else is
 *               interned gives a later process the same slot ids, so code keys (which name callees
 *               by slot id) match again.
 *   code.pack   records { key[16], len u32, magic u32, pad[8] } then len bytes of code, padded to 16.
 *   code.idx    one { key[16], offset of the code in code.pack u64, len u32, magic u32 } per record, so
 *               opening reads 32 bytes per entry instead of faulting in every page of the pack.
 * Generated code is position-independent (it only names the fixed SLOTS/TRACE addresses), so the
 * pack is mapped PROT_EXEC and executed in place: a warm start copies no code.  Correctness never
 * depends on the symbol table matching: the key already contains everything the bytes depend on
 * (body with callee names, own slot id, callee slot ids, target, mode), so a stale or diverged syms
 * file only lowers the hit rate. */
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#define PACK_MAGIC 0x6b636170u
static char pack_dir[1024]; static int pack_on, pack_nsym0; static off_t pack_syms_size;
static Buf pack_out, pack_idx; static u64 pack_loaded, pack_written; static double pack_secs;
static void pack_put(H k, const u8 *code, int len) {
    if (!pack_on) return; u64 off = pack_out.n;
    u32 hd[8] = { 0 }; memcpy(hd, &k, 16); hd[4] = len; hd[5] = PACK_MAGIC; bput(&pack_out, hd, 32); bput(&pack_out, code, len);
    u32 ix[8] = { 0 }; memcpy(ix, &k, 16); memcpy(ix + 4, &off, 8); ix[6] = len; ix[7] = PACK_MAGIC; bput(&pack_idx, ix, 32);
    static const u8 z[16]; if (len & 15) bput(&pack_out, z, 16 - (len & 15)); pack_written++;
}
static void pack_path(char *out, const char *name) { snprintf(out, 1100, "%s/%s", pack_dir, name); }
static void write_all(int fd, const char *p, size_t n) { while (n) { ssize_t w = write(fd, p, n); if (w <= 0) return; p += w; n -= w; } }
static void pack_flush(void) {
    if (!pack_on || !pack_out.n) return; char p[1100], q[1100]; pack_path(p, "code.pack"); pack_path(q, "code.idx");
    int fd = open(p, O_WRONLY | O_APPEND | O_CREAT, 0644); if (fd < 0) return;
    int fi = open(q, O_WRONLY | O_APPEND | O_CREAT, 0644); if (fi < 0) { close(fd); return; }
    /* the pack lock covers both files, so index offsets always point at complete records */
    flock(fd, LOCK_EX); off_t end = lseek(fd, 0, SEEK_END);
    if (!(end & 15)) {
        for (size_t i = 0; i < pack_idx.n; i += 32) { u64 o; memcpy(&o, pack_idx.p + i + 16, 8); o += end + 32; memcpy(pack_idx.p + i + 16, &o, 8); }
        write_all(fd, pack_out.p, pack_out.n); write_all(fi, pack_idx.p, pack_idx.n);
    }
    flock(fd, LOCK_UN); close(fi); close(fd); pack_out.n = 0; pack_idx.n = 0;
}
/* Marks for CI (docs/ci-cache.md): with $PURE_CACHE_MARK set, every result record this process read or wrote has its
 * key appended to $PURE_CACHE/used (tag T test, P proof, U solver query; then the 16 key bytes as stored in that log).
 * A CI store trims its logs to what the last full run marked: a record is a fact about one closure, so dropping it
 * only costs a recomputation, never an answer. */
static Buf pack_marks; static int pack_mark_on = -1; static volatile int pack_mark_lk;
static void pack_mark(u8 tag, const void *k) {
    if (pack_mark_on < 0) pack_mark_on = getenv("PURE_CACHE_MARK") != NULL;
    if (!pack_on || !pack_mark_on) return;
    while (__sync_lock_test_and_set(&pack_mark_lk, 1)) {} /* the session's proof thread marks too */
    bput(&pack_marks, &tag, 1); bput(&pack_marks, k, 16); __sync_lock_release(&pack_mark_lk);
}
static void pack_mark_flush(void) {
    if (!pack_marks.n) return; char p[1100]; pack_path(p, "used"); int fd = open(p, O_WRONLY | O_APPEND | O_CREAT, 0644); if (fd < 0) return;
    flock(fd, LOCK_EX); write_all(fd, (char *)pack_marks.p, pack_marks.n); flock(fd, LOCK_UN); close(fd); pack_marks.n = 0;
}
static void pack_close(void) {
    if (!pack_on) return; pack_flush(); pack_mark_flush(); if (nsym == pack_nsym0) return;
    char p[1100]; pack_path(p, "syms"); int fd = open(p, O_WRONLY | O_APPEND | O_CREAT, 0644); if (fd < 0) return;
    flock(fd, LOCK_EX); struct stat st;
    /* only extend the table if nobody else did since we read it, else ids would disagree */
    if (!fstat(fd, &st) && st.st_size == pack_syms_size) {
        Buf b = { 0 }; for (int i = pack_nsym0; i < nsym; i++) { bput(&b, sym_name[i], strlen(sym_name[i])); bput(&b, "\n", 1); }
        if (write(fd, b.p, b.n) != (ssize_t)b.n) {} free(b.p);
    }
    flock(fd, LOCK_UN); close(fd);
}
/* must run before sym_init so persisted ids come first */
static void pack_open(void) {
    double t0 = now(); const char *d = getenv("PURE_CACHE"); if (!d) d = ".pure-cache"; if (!*d || !strcmp(d, "off")) return;
    snprintf(pack_dir, sizeof pack_dir, "%s", d); mkdir(pack_dir, 0755); pack_on = 1; atexit(pack_close);
    char p[1100]; pack_path(p, "syms"); int fd = open(p, O_RDONLY);
    if (fd >= 0) { flock(fd, LOCK_SH); struct stat st; fstat(fd, &st); pack_syms_size = st.st_size;
        char *s = xmalloc(st.st_size + 1); ssize_t n = read(fd, s, st.st_size); flock(fd, LOCK_UN); close(fd);
        if (n == st.st_size) for (char *q = s, *e = s + n; q < e;) { char *nl = memchr(q, '\n', e - q); if (!nl) break; intern(q, nl - q); q = nl + 1; }
        free(s); }
    pack_nsym0 = nsym;
    pack_path(p, "code.pack"); fd = open(p, O_RDONLY); if (fd < 0) return;
    flock(fd, LOCK_SH); struct stat st; fstat(fd, &st); if (!st.st_size) { flock(fd, LOCK_UN); close(fd); return; }
    pack_path(p, "code.idx"); int fi = open(p, O_RDONLY); struct stat si; char *ix = NULL; ssize_t ni = 0;
    if (fi >= 0) { fstat(fi, &si); ix = xmalloc(si.st_size + 1); ni = read(fi, ix, si.st_size); close(fi); }
#if defined(__APPLE__)
    u8 *m = MAP_FAILED; int exec = 0; /* unsigned file pages cannot execute on Apple silicon: copy into the MAP_JIT region */
#else
    u8 *m = mmap(NULL, st.st_size, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0); int exec = m != MAP_FAILED;
#endif
    if (!exec) m = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    flock(fd, LOCK_UN); close(fd); if (m == MAP_FAILED) { free(ix); return; }
    if (!cache) { cache_cap = 1 << 12; while (cache_cap < 4 * (ni / 32)) cache_cap *= 2; } /* one allocation, no rehashing */
    for (ssize_t i = 0; i + 32 <= ni; i += 32) {
        u32 e[8]; memcpy(e, ix + i, 32); u64 off; memcpy(&off, e + 4, 8); u32 len = e[6];
        if (e[7] != PACK_MAGIC || off + len > (u64)st.st_size) break;
        H k; memcpy(&k, e, 16); CEnt *c = cache_find(k, 1);
        if (!c->p) { c->p = exec ? m + off : install(m + off, len); c->len = len; pack_loaded++; }
    }
    free(ix);
    pack_secs = now() - t0;
}
