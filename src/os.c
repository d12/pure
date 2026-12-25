/* ------------------------------------------------------------ operating-system differences
 * Linux (x86-64 sandbox, Graviton) and macOS (Apple silicon) differ in a handful of calls; every
 * other file names only the calls below, so a port touches this file and nothing else.
 *   os_datasync(fd): data reaches stable storage.  On macOS fsync/fdatasync only push to the drive's
 *     cache; F_FULLFSYNC is what makes an acknowledged commit survive power loss (falls back to fsync
 *     on file systems that refuse it).
 *   os_prealloc(fd, off, len): extend the file with zeros (fallocate); macOS has no zero-extending
 *     equivalent that skips the size update on sync, so it reports failure and callers append.
 *   os_punch(fd, off, len): give the blocks of a range back to the file system (reads as zeros; the size stays).
 *     F_PUNCHHOLE on APFS wants block-aligned ranges, which segments are.
 *   os_no_core(): a crash of this process from now on leaves no core dump (its arena is gigabytes of address space).
 *   os_accept(fd): a non-blocking accepted socket. */
#include <fcntl.h>
#include <sys/syscall.h>
#include <sys/resource.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/socket.h>
#include <netinet/in.h>
/* ev_bits: what an event reports, the same on both: EV_IN readable (or closed), EV_OUTB writable, EV_HUP closed or failed */
enum { EV_IN = 1, EV_OUTB = 2, EV_HUP = 8 };
#if defined(__APPLE__)
#include <sys/event.h>
#include <mach/mach.h>
kern_return_t mach_vm_allocate(vm_map_t, mach_vm_address_t *, mach_vm_size_t, int); /* <mach/mach_vm.h>, absent from some SDK copies */
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0 /* SIGPIPE is ignored by pure serve, and outgoing sockets set SO_NOSIGPIPE */
#endif
static void os_no_core(void) { struct rlimit r = { 0, 0 }; setrlimit(RLIMIT_CORE, &r); }
/* zero-filled RW pages at exactly a, failing (not moving, not replacing) if any page there is taken:
 * mmap without MAP_FIXED treats the address as a hint, with it replaces what is there */
static int os_map_fixed(u64 a, u64 n) { mach_vm_address_t x = a; return mach_vm_allocate(mach_task_self(), &x, n, VM_FLAGS_FIXED) == KERN_SUCCESS && x == a; }
static int os_datasync(int fd) { return fcntl(fd, F_FULLFSYNC) == -1 ? fsync(fd) : 0; }
#include <mach-o/dyld.h>
static int os_self_exe(char *b, u32 n) { return _NSGetExecutablePath(b, &n) ? -1 : 0; } /* this executable's path (pure build bundles) */
#include <sys/ucontext.h>
#ifdef __darwin_arm_thread_state64_get_pc
static u64 os_trap_pc(void *uc) { return (u64)__darwin_arm_thread_state64_get_pc(((ucontext_t *)uc)->uc_mcontext->__ss); } /* where a trap happened */
#else
static u64 os_trap_pc(void *uc) { return (u64)((ucontext_t *)uc)->uc_mcontext->__ss.__pc; }
#endif
#include <sys/sysctl.h>
static u64 os_memory(void) { u64 m = 0; size_t n = sizeof m; return sysctlbyname("hw.memsize", &m, &n, 0, 0) ? 0 : m; } /* bytes this process may use, 0 if unknown */
#include <malloc/malloc.h>
static u64 os_heap_bytes(void) { malloc_statistics_t st; malloc_zone_statistics(NULL, &st); return st.size_in_use; } /* malloc'd bytes in use */
static int os_prealloc(int fd, u64 off, u64 len) { (void)fd; (void)off; (void)len; errno = EOPNOTSUPP; return -1; }
static int os_punch(int fd, u64 off, u64 len) { fpunchhole_t p = { 0, 0, (off_t)off, (off_t)len }; return fcntl(fd, F_PUNCHHOLE, &p); }
static void os_nosigpipe(int fd) { int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one); }
static int os_nonblock(int fd) { if (fd >= 0) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK); return fd; }
static int os_accept(int ls) { int fd = accept(ls, 0, 0); if (fd >= 0) { os_nonblock(fd); os_nosigpipe(fd); } return fd; }
static int os_listen_socket(void) { return os_nonblock(socket(AF_INET, SOCK_STREAM, 0)); }
static void os_hugepages(void *p, size_t n) { (void)p; (void)n; }
/* readiness: kqueue.  Interest is either read or write, as with the epoll calls it stands in for. */
enum { OS_IN = 1, OS_OUT = 2 };
typedef struct kevent OsEvent;
static int ev_open(void) { return kqueue(); }
static void ev_ctl(int q, int fd, int filt, int flags, void *p) { struct kevent e; EV_SET(&e, fd, filt, flags, 0, 0, p); kevent(q, &e, 1, 0, 0, 0); }
static void ev_add(int q, int fd, int ev, void *p) { if (ev & OS_IN) ev_ctl(q, fd, EVFILT_READ, EV_ADD, p); if (ev & OS_OUT) ev_ctl(q, fd, EVFILT_WRITE, EV_ADD, p); }
static void ev_mod(int q, int fd, int ev, void *p) { /* interest may be both (outgoing connections): one filter each */
    ev_ctl(q, fd, EVFILT_READ, ev & OS_IN ? EV_ADD : EV_DELETE, p); ev_ctl(q, fd, EVFILT_WRITE, ev & OS_OUT ? EV_ADD : EV_DELETE, p); }
static void ev_del(int q, int fd) { (void)q; (void)fd; } /* close() removes a descriptor's kevents */
static int ev_wait(int q, OsEvent *e, int n) { return kevent(q, 0, 0, e, n, 0); }
static int ev_wait_ms(int q, OsEvent *e, int n, int ms) { struct timespec t = { ms / 1000, (ms % 1000) * 1000000L }; return kevent(q, 0, 0, e, n, ms < 0 ? 0 : &t); }
static int ev_bits(OsEvent *e) { return (e->filter == EVFILT_READ ? EV_IN : e->filter == EVFILT_WRITE ? EV_OUTB : 0) | (e->flags & (EV_EOF | EV_ERROR) ? EV_HUP : 0); }
static void *ev_ptr(OsEvent *e) { return e->udata; }
static int ev_out(OsEvent *e) { return e->filter == EVFILT_WRITE; }
#else
static int os_self_exe(char *b, u32 n) { ssize_t k = readlink("/proc/self/exe", b, n - 1); if (k < 0) return -1; b[k] = 0; return 0; }
#include <ucontext.h>
#if defined(__aarch64__)
static u64 os_trap_pc(void *uc) { return (u64)((ucontext_t *)uc)->uc_mcontext.pc; }
#else
static u64 os_trap_pc(void *uc) { return (u64)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP]; }
#endif
/* the memory this process may use: the cgroup's limit (what the OOM killer enforces) or else physical memory; 0 if unknown */
static u64 os_memory(void) {
    u64 m = (u64)sysconf(_SC_PHYS_PAGES) * (u64)sysconf(_SC_PAGESIZE); const char *f[2] = { "/sys/fs/cgroup/memory.max", "/sys/fs/cgroup/memory/memory.limit_in_bytes" };
    for (int i = 0; i < 2; i++) { int fd = open(f[i], O_RDONLY); if (fd < 0) continue; char b[32]; ssize_t k = read(fd, b, sizeof b - 1); close(fd);
        if (k > 0) { b[k] = 0; u64 c = strtoull(b, 0, 10); if (c && c < m) m = c; } break; }
    return m;
}
#if defined(__GLIBC__)
#include <malloc.h>
static u64 os_heap_bytes(void) { struct mallinfo2 m = mallinfo2(); return m.uordblks + m.hblkhd; } /* malloc'd bytes in use */
#else
static u64 os_heap_bytes(void) { return 0; }
#endif
#include <sys/epoll.h>
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
static void os_no_core(void) { prctl(PR_SET_DUMPABLE, 0); } /* no core, not even to a core_pattern pipe, which RLIMIT_CORE lets through */
static int os_map_fixed(u64 a, u64 n) { void *p = mmap((void *)a, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == (void *)a) return 1; if (p != MAP_FAILED) munmap(p, n); return 0; } /* kernels before 4.17 take the flag as a hint */
static int os_datasync(int fd) { return fdatasync(fd); }
static int os_prealloc(int fd, u64 off, u64 len) { return fallocate(fd, 0, off, len); }
static int os_punch(int fd, u64 off, u64 len) { return fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off, len); }
static void os_nosigpipe(int fd) { (void)fd; }
static int os_nonblock(int fd) { if (fd >= 0) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK); return fd; }
static int os_accept(int ls) { return accept4(ls, 0, 0, SOCK_NONBLOCK); }
static int os_listen_socket(void) { return socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0); }
static void os_hugepages(void *p, size_t n) { madvise(p, n, MADV_HUGEPAGE); }
enum { OS_IN = EPOLLIN, OS_OUT = EPOLLOUT };
typedef struct epoll_event OsEvent;
static int ev_open(void) { return epoll_create1(0); }
static void ev_add(int q, int fd, int ev, void *p) { struct epoll_event e = { .events = ev, .data.ptr = p }; epoll_ctl(q, EPOLL_CTL_ADD, fd, &e); }
static void ev_mod(int q, int fd, int ev, void *p) { struct epoll_event e = { .events = ev, .data.ptr = p }; epoll_ctl(q, EPOLL_CTL_MOD, fd, &e); }
static void ev_del(int q, int fd) { epoll_ctl(q, EPOLL_CTL_DEL, fd, 0); }
static int ev_wait(int q, OsEvent *e, int n) { return epoll_wait(q, e, n, -1); }
static int ev_wait_ms(int q, OsEvent *e, int n, int ms) { return epoll_wait(q, e, n, ms); }
static int ev_bits(OsEvent *e) { return (e->events & (EPOLLIN | EPOLLHUP | EPOLLERR) ? EV_IN : 0) | (e->events & EPOLLOUT ? EV_OUTB : 0) | (e->events & (EPOLLHUP | EPOLLERR) ? EV_HUP : 0); }
static void *ev_ptr(OsEvent *e) { return e->data.ptr; }
static int ev_out(OsEvent *e) { return (e->events & EPOLLOUT) != 0; }
#endif
/* waiting for a 32-bit word in memory shared between processes to change (a database copy's workers wait for its
 * follower): a futex on Linux; on macOS a short sleep (no public equivalent) */
#if defined(__APPLE__)
static void os_wait32(u32 *w, u32 v, int us) { (void)w; (void)v; usleep(us < 20 ? us : 20); }
static void os_wake32(u32 *w) { (void)w; }
#else
#include <linux/futex.h>
static void os_wait32(u32 *w, u32 v, int us) { struct timespec t = { us / 1000000, (us % 1000000) * 1000L }; syscall(SYS_futex, w, FUTEX_WAIT, v, &t, 0, 0); }
static void os_wake32(u32 *w) { syscall(SYS_futex, w, FUTEX_WAKE, 0x7fffffff, 0, 0, 0); }
#endif
/* pure serve --reload: which files changed, told by the kernel rather than found by polling.  Linux: inotify on the
 *   directories of the loaded files (editors save by rename, so the directory is what sees every kind of save), on a
 *   finished write (close) or rename, not on each write, so a half-written file is not read; the
 *   event names the file.  os_watch_read calls f(wd, name) per event, f(-1, 0) when events were lost or a watched
 *   directory went away (look at everything).  Events are queued during the write or rename itself, so a save that
 *   returned before a request arrived is in the queue when the request is read.  macOS: none yet (-1): reload polls. */
#if defined(__APPLE__)
static int os_watch_open(void) { return -1; }
static int os_watch_dir(int fd, const char *dir) { (void)fd; (void)dir; return -1; }
static void os_watch_read(int fd, void (*f)(int, const char *)) { (void)fd; (void)f; }
#else
#include <sys/inotify.h>
static int os_watch_open(void) { return inotify_init1(IN_NONBLOCK | IN_CLOEXEC); }
static int os_watch_dir(int fd, const char *dir) { return inotify_add_watch(fd, dir, IN_CLOSE_WRITE | IN_ATTRIB | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF); }
static void os_watch_read(int fd, void (*f)(int, const char *)) {
    char b[16384] __attribute__((aligned(__alignof__(struct inotify_event))));
    for (;;) { ssize_t n = read(fd, b, sizeof b); if (n <= 0) return;
        for (char *p = b; p < b + n; ) { struct inotify_event *e = (struct inotify_event *)p; p += sizeof *e + e->len;
            if (e->mask & (IN_Q_OVERFLOW | IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF)) f(-1, 0); else if (e->len) f(e->wd, e->name); } }
}
#endif
/* pure serve --reload: has a file changed since it was last read?  (modification time in ns, size, inode) */
#if defined(__APPLE__)
static int os_file_same(const struct stat *a, const struct stat *b) { return a->st_mtimespec.tv_sec == b->st_mtimespec.tv_sec && a->st_mtimespec.tv_nsec == b->st_mtimespec.tv_nsec && a->st_size == b->st_size && a->st_ino == b->st_ino; }
#else
static int os_file_same(const struct stat *a, const struct stat *b) { return a->st_mtim.tv_sec == b->st_mtim.tv_sec && a->st_mtim.tv_nsec == b->st_mtim.tv_nsec && a->st_size == b->st_size && a->st_ino == b->st_ino; }
#endif
/* ACK at once rather than after the delayed-ACK timer (Linux; macOS has no switch for it): a server that writes a response's
 * head and body in two small sends under Nagle waits for our ACK of the first, 40 ms per request on a kept connection.
 * The kernel leaves quick mode again by itself, so it is set before every read. */
static void os_quickack(int fd) {
#ifdef TCP_QUICKACK
    int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof one);
#else
    (void)fd;
#endif
}
