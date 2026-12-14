/* What a command reads, for tools/verify.py's selection of browser checks (docs/agent-loop.md).
 * Loaded with LD_PRELOAD (Linux): every open, fopen and exec of a path appends one line to $PURE_TRACE, in one
 * O_APPEND write so lines from concurrent processes never interleave:  R path (read)  W path (opened for writing)
 * X path (executed)  L path (a directory listed).  Paths are made absolute against the process's cwd; tools/verify.py keeps those under the
 * repository.  In the pure binary itself .pure files are not logged: pure writes the Merkle hash of every definition
 * it used (PURE_DEPS, src/drivers.c), so an edit to a test, a claim or a comment does not count as a change.
 *   cc -O2 -shared -fPIC -o build/deptrace.so tools/deptrace.c -ldl */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int skip_pure = -1;
static void note(char k, const char *path, int dirfd) {
    const char *log = getenv("PURE_TRACE"); if (!log || !*log || !path) return;
    if (skip_pure < 0) { char e[PATH_MAX]; ssize_t n = readlink("/proc/self/exe", e, sizeof e - 1); e[n > 0 ? n : 0] = 0;
        const char *b = strrchr(e, '/'); skip_pure = b && !strcmp(b + 1, "pure"); }
    size_t pl = strlen(path); if (skip_pure && pl > 5 && !strcmp(path + pl - 5, ".pure")) return;
    char line[PATH_MAX * 2 + 8]; int n;
    if (path[0] == '/') n = snprintf(line, sizeof line, "%c %s\n", k, path);
    else { char base[PATH_MAX];
        if (dirfd != AT_FDCWD && dirfd >= 0) { char l[64]; snprintf(l, sizeof l, "/proc/self/fd/%d", dirfd); ssize_t m = readlink(l, base, sizeof base - 1); if (m <= 0) return; base[m] = 0; }
        else if (!getcwd(base, sizeof base)) return;
        n = snprintf(line, sizeof line, "%c %s/%s\n", k, base, path); }
    if (n <= 0 || n >= (int)sizeof line) return;
    static int (*ropen)(const char *, int, ...); if (!ropen) ropen = dlsym(RTLD_NEXT, "open");
    int fd = ropen(log, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644); if (fd < 0) return;
    if (write(fd, line, n) < 0) {} close(fd);
}
static char kind(int flags) { return (flags & O_ACCMODE) == O_RDONLY ? 'R' : 'W'; }
#define MODE_ARG mode_t mode = 0; if (flags & (O_CREAT | O_TMPFILE)) { va_list a; va_start(a, flags); mode = va_arg(a, mode_t); va_end(a); }
#define WRAP_OPEN(name) int name(const char *p, int flags, ...) { MODE_ARG static int (*r)(const char *, int, ...); if (!r) r = dlsym(RTLD_NEXT, #name); \
    int fd = r(p, flags, mode); if (fd >= 0) note(kind(flags), p, AT_FDCWD); return fd; }
#define WRAP_OPENAT(name) int name(int dfd, const char *p, int flags, ...) { MODE_ARG static int (*r)(int, const char *, int, ...); if (!r) r = dlsym(RTLD_NEXT, #name); \
    int fd = r(dfd, p, flags, mode); if (fd >= 0) note(kind(flags), p, dfd); return fd; }
WRAP_OPEN(open) WRAP_OPEN(open64) WRAP_OPENAT(openat) WRAP_OPENAT(openat64)
int __open_2(const char *p, int flags) { return open(p, flags); }
int __open64_2(const char *p, int flags) { return open64(p, flags); }
int __openat_2(int d, const char *p, int flags) { return openat(d, p, flags); }
int __openat64_2(int d, const char *p, int flags) { return openat64(d, p, flags); }
#define WRAP_FOPEN(name) FILE *name(const char *p, const char *m) { static FILE *(*r)(const char *, const char *); if (!r) r = dlsym(RTLD_NEXT, #name); \
    FILE *f = r(p, m); if (f) note(m[0] == 'r' && !strchr(m, '+') ? 'R' : 'W', p, AT_FDCWD); return f; }
WRAP_FOPEN(fopen) WRAP_FOPEN(fopen64)
/* exec: a path with a slash is a file of the repository (build/pure, a script); a bare name is found on PATH (node, sh) */
static void xnote(const char *p) { if (p && strchr(p, '/')) note('X', p, AT_FDCWD); }
int execve(const char *p, char *const a[], char *const e[]) { static int (*r)(const char *, char *const[], char *const[]); if (!r) r = dlsym(RTLD_NEXT, "execve"); xnote(p); return r(p, a, e); }
int execv(const char *p, char *const a[]) { static int (*r)(const char *, char *const[]); if (!r) r = dlsym(RTLD_NEXT, "execv"); xnote(p); return r(p, a); }
int execvp(const char *p, char *const a[]) { static int (*r)(const char *, char *const[]); if (!r) r = dlsym(RTLD_NEXT, "execvp"); xnote(p); return r(p, a); }
int execvpe(const char *p, char *const a[], char *const e[]) { static int (*r)(const char *, char *const[], char *const[]); if (!r) r = dlsym(RTLD_NEXT, "execvpe"); xnote(p); return r(p, a, e); }
int posix_spawn(pid_t *pid, const char *p, const posix_spawn_file_actions_t *fa, const posix_spawnattr_t *at, char *const a[], char *const e[]) {
    static int (*r)(pid_t *, const char *, const posix_spawn_file_actions_t *, const posix_spawnattr_t *, char *const[], char *const[]); if (!r) r = dlsym(RTLD_NEXT, "posix_spawn"); xnote(p); return r(pid, p, fa, at, a, e); }
int posix_spawnp(pid_t *pid, const char *p, const posix_spawn_file_actions_t *fa, const posix_spawnattr_t *at, char *const a[], char *const e[]) {
    static int (*r)(pid_t *, const char *, const posix_spawn_file_actions_t *, const posix_spawnattr_t *, char *const[], char *const[]); if (!r) r = dlsym(RTLD_NEXT, "posix_spawnp"); xnote(p); return r(pid, p, fa, at, a, e); }
#include <dirent.h>
DIR *opendir(const char *p) { static DIR *(*r)(const char *); if (!r) r = dlsym(RTLD_NEXT, "opendir"); DIR *d = r(p); if (d) note('L', p, AT_FDCWD); return d; } /* a listing */
int scandir(const char *p, struct dirent ***l, int (*f)(const struct dirent *), int (*c)(const struct dirent **, const struct dirent **)) {
    static int (*r)(const char *, struct dirent ***, int (*)(const struct dirent *), int (*)(const struct dirent **, const struct dirent **)); if (!r) r = dlsym(RTLD_NEXT, "scandir");
    int n = r(p, l, f, c); if (n >= 0) note('L', p, AT_FDCWD); return n; }
int scandir64(const char *p, struct dirent64 ***l, int (*f)(const struct dirent64 *), int (*c)(const struct dirent64 **, const struct dirent64 **)) {
    static int (*r)(const char *, struct dirent64 ***, int (*)(const struct dirent64 *), int (*)(const struct dirent64 **, const struct dirent64 **)); if (!r) r = dlsym(RTLD_NEXT, "scandir64");
    int n = r(p, l, f, c); if (n >= 0) note('L', p, AT_FDCWD); return n; }
