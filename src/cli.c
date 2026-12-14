/* ------------------------------------------------------------ programs: pure run on a record entry (docs/programs.md)
 * A command-line program is a step function over two records the program declares, bound by field name like the
 * host's (docs/architecture.md): (def main ((x I)) O ...).  Every field is optional; any other is refused.
 *   I: (args (arr bytes)) (env (arr bytes)) (stdin bytes) (now int) (entropy bytes) (step int) (state T)
 *      (files (arr F)) (wrote (arr int)) (dirs (arr D))
 *   O: (out bytes) (err bytes) (code int) (again int) (state T) (read (arr bytes)) (write (arr W)) (list (arr bytes))
 *   F: (path bytes) (ok int) (data bytes)     W: (path bytes) (data bytes) (append int)
 *   D: (path bytes) (ok int) (names (arr bytes)) (kinds (arr int)): 1 for a directory, 0 for anything else
 * The runtime writes out and err, performs the writes in order, then the reads and listings, and calls the entry
 * again while again != 0, with their results and the state.  The entry stays a pure function of its argument, so a
 * test calls it on a literal record and every effect is a value a test can inspect.  Between steps the state is
 * copied out of the arena by its type (sharing kept) and the arena is reset, so memory is bounded by one step's
 * work plus the state. */
typedef struct { Def *r; int args, env, in, now, entropy, step, state, files, wrote, dirs; } CliIn;
typedef struct { Def *r; int out, err, code, again, state, read, write, list; } CliOut;
static int cli_ty_arr_bytes(int t) { return tkind[t] == 2 && telem[t] == T_BYTES; }
static Def *cli_rec(int t) { return tkind[t] == 3 && defs[telem[t]] && !defs[telem[t]]->nv ? defs[telem[t]] : NULL; }
/* the element record of an (arr R) field: each field must be one of names[] with types tys[]; idx[k] = its position */
static void cli_elem(int t, const char *fld, const char **names, const int *tys, int n, int *idx) {
    Def *r = tkind[t] == 2 ? cli_rec(telem[t]) : NULL; if (!r) die("run: field %s must be an (arr R) of a record", fld);
    for (int k = 0; k < n; k++) idx[k] = -1;
    for (int i = 0; i < r->nf; i++) { int k = 0; for (; k < n; k++) if (!strcmp(sym_name[r->fname[i]], names[k])) break;
        if (k == n || r->fty[i] != tys[k]) { char m[256]; int o = 0; for (int j = 0; j < n; j++) o += snprintf(m + o, sizeof m - o, "%s%s", j ? ", " : "", names[j]);
            die("run: record %s (field %s) may have only %s, with their types in docs/programs.md", sym_name[r->sym], fld, m); }
        idx[k] = i; }
}
static int cli_has_db(int t, int depth) { if (depth > 64) die("run: state type nests too deeply"); if (tkind[t] == 4) return 1; if (tkind[t] == 2) return cli_has_db(telem[t], depth + 1);
    if (tkind[t] == 3) { Def *r = defs[telem[t]]; if (r->nv) { for (int v = 0; v < r->nv; v++) for (int i = 0; i < r->vnf[v]; i++) if (cli_has_db(r->vfty[v][i], depth + 1)) return 1; }
        else for (int i = 0; i < r->nf; i++) if (cli_has_db(r->fty[i], depth + 1)) return 1; } return 0; }
/* blocks outside the arena (malloc), same layout; a generation is freed once the next state is copied out */
static void **cli_gen[2]; static size_t cli_ng[2], cli_cap[2]; static int cli_cur;
static i64 cli_block(i64 len, int byte) { size_t sz = byte ? (len + 15) & ~7 : 8 + 8 * len; i64 *p = xmalloc(sz < 16 ? 16 : sz); memset(p, 0, sz < 16 ? 16 : sz); *p = len;
    if (cli_ng[cli_cur] == cli_cap[cli_cur]) { cli_cap[cli_cur] = cli_cap[cli_cur] ? 2 * cli_cap[cli_cur] : 256; cli_gen[cli_cur] = realloc(cli_gen[cli_cur], cli_cap[cli_cur] * sizeof(void *)); }
    cli_gen[cli_cur][cli_ng[cli_cur]++] = p; return (i64)p; }
static i64 cli_bytes(const char *s, size_t n, int heap) { i64 p = heap ? cli_block(n, 1) : arena_block(n, 1); memcpy((u8 *)p + 8, s, n); return p; }
/* the zero value of a type: 0, "", [], every field zero, a sum's first variant */
static i64 cli_zero(int t, int depth) {
    if (depth > 64) die("run: state type nests too deeply");
    if (tkind[t] == 0) return 0; if (tkind[t] == 1) return cli_block(0, 1); if (tkind[t] == 2) return cli_block(0, 0);
    Def *r = defs[telem[t]];
    if (r->nv) { i64 p = cli_block(1 + r->vnf[0], 0); ((i64 *)p)[1] = 0; for (int i = 0; i < r->vnf[0]; i++) ((i64 *)p)[2 + i] = cli_zero(r->vfty[0][i], depth + 1); return p; }
    i64 p = cli_block(r->nf, 0); for (int i = 0; i < r->nf; i++) ((i64 *)p)[1 + i] = cli_zero(r->fty[i], depth + 1); return p;
}
/* copy a value of type t to the heap, keeping sharing (a DAG stays a DAG) */
static i64 *cli_memo; static size_t cli_mcap, cli_mused;
static i64 cli_copy(i64 v, int t) {
    if (tkind[t] == 0) return v;
    size_t h = (size_t)(hfast(&v, sizeof v).a & (cli_mcap - 1));
    for (; cli_memo[2 * h]; h = (h + 1) & (cli_mcap - 1)) if (cli_memo[2 * h] == v) return cli_memo[2 * h + 1];
    i64 n = *(i64 *)v, p;
    if (tkind[t] == 1) p = cli_bytes((const char *)v + 8, n, 1);
    else { p = cli_block(n, 0); Def *r = tkind[t] == 3 ? defs[telem[t]] : NULL;
        if (r && r->nv) { i64 tag = ((i64 *)v)[1]; ((i64 *)p)[1] = tag; for (int i = 0; i < r->vnf[tag]; i++) ((i64 *)p)[2 + i] = cli_copy(((i64 *)v)[2 + i], r->vfty[tag][i]); }
        else for (i64 i = 0; i < n; i++) ((i64 *)p)[1 + i] = cli_copy(((i64 *)v)[1 + i], r ? r->fty[i] : telem[t]); }
    /* the table may have grown during the recursive copy: probe again */
    h = (size_t)(hfast(&v, sizeof v).a & (cli_mcap - 1)); while (cli_memo[2 * h]) h = (h + 1) & (cli_mcap - 1);
    cli_memo[2 * h] = v; cli_memo[2 * h + 1] = p;
    if (++cli_mused * 2 > cli_mcap) { /* rehash */ i64 *o = cli_memo; size_t oc = cli_mcap; cli_mcap *= 2; cli_memo = calloc(2 * cli_mcap, sizeof(i64)); cli_mused = 0;
        for (size_t i = 0; i < oc; i++) if (o[2 * i]) { size_t g = (size_t)(hfast(&o[2 * i], 8).a & (cli_mcap - 1)); while (cli_memo[2 * g]) g = (g + 1) & (cli_mcap - 1); cli_memo[2 * g] = o[2 * i]; cli_memo[2 * g + 1] = o[2 * i + 1]; cli_mused++; }
        free(o); }
    return p;
}
static char *cli_slurp(int fd, const char *path, size_t *n) { /* the whole file, or NULL */
    if (path && (fd = open(path, O_RDONLY)) < 0) return NULL;
    struct stat st; if (path && (fstat(fd, &st) || S_ISDIR(st.st_mode))) { close(fd); return NULL; }
    size_t cap = 65536, k = 0; char *b = xmalloc(cap);
    for (;;) { if (k == cap) b = realloc(b, cap *= 2); ssize_t r = read(fd, b + k, cap - k); if (r < 0 && errno == EINTR) continue; if (r < 0) { if (path) close(fd); free(b); return NULL; } if (!r) break; k += r; }
    if (path) close(fd); *n = k; return b;
}
static void cli_put(int fd, i64 b) { const char *p = (const char *)b + 8; i64 n = *(i64 *)b; while (n > 0) { ssize_t r = write(fd, p, n); if (r < 0 && errno == EINTR) continue; if (r <= 0) return; p += r; n -= r; } }
static int cli_namecmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static int cli_main(Def *d, int argc, char **argv) {
    CliIn I = { 0 }; CliOut O = { 0 }; I.r = cli_rec(d->pty[0]); O.r = cli_rec(d->rty);
    if (!I.r || !O.r) die("run: a program entry is (def %s ((x I)) O ...) over two records", sym_name[d->sym]);
    I.args = I.env = I.in = I.now = I.entropy = I.step = I.state = I.files = I.wrote = I.dirs = -1;
    O.out = O.err = O.code = O.again = O.state = O.read = O.write = O.list = -1;
    int fidx[3], widx[3], didx[4];
    static const char *fn[] = { "path", "ok", "data" }, *wn[] = { "path", "data", "append" }, *dn[] = { "path", "ok", "names", "kinds" };
    static const int ft[] = { T_BYTES, T_INT, T_BYTES }, wt[] = { T_BYTES, T_BYTES, T_INT };
    for (int i = 0; i < I.r->nf; i++) { const char *n = sym_name[I.r->fname[i]]; int t = I.r->fty[i];
        if (!strcmp(n, "args") && cli_ty_arr_bytes(t)) I.args = i; else if (!strcmp(n, "env") && cli_ty_arr_bytes(t)) I.env = i;
        else if (!strcmp(n, "stdin") && t == T_BYTES) I.in = i; else if (!strcmp(n, "now") && t == T_INT) I.now = i;
        else if (!strcmp(n, "entropy") && t == T_BYTES) I.entropy = i; else if (!strcmp(n, "step") && t == T_INT) I.step = i;
        else if (!strcmp(n, "state")) I.state = i; else if (!strcmp(n, "files")) { I.files = i; cli_elem(t, n, fn, ft, 3, fidx); }
        else if (!strcmp(n, "wrote") && tkind[t] == 2 && telem[t] == T_INT) I.wrote = i;
        else if (!strcmp(n, "dirs")) { int dt[] = { T_BYTES, T_INT, arr_of(T_BYTES), arr_of(T_INT) }; I.dirs = i; cli_elem(t, n, dn, dt, 4, didx); }
        else die("run: input record %s has field %s; a program gets only (args (arr bytes)) (env (arr bytes)) (stdin bytes) (now int) (entropy bytes) (step int) (state T) (files (arr F)) (wrote (arr int)) (dirs (arr D))", sym_name[I.r->sym], n); }
    for (int i = 0; i < O.r->nf; i++) { const char *n = sym_name[O.r->fname[i]]; int t = O.r->fty[i];
        if (!strcmp(n, "out") && t == T_BYTES) O.out = i; else if (!strcmp(n, "err") && t == T_BYTES) O.err = i;
        else if (!strcmp(n, "code") && t == T_INT) O.code = i; else if (!strcmp(n, "again") && t == T_INT) O.again = i;
        else if (!strcmp(n, "state")) O.state = i; else if (!strcmp(n, "read") && cli_ty_arr_bytes(t)) O.read = i;
        else if (!strcmp(n, "list") && cli_ty_arr_bytes(t)) O.list = i; else if (!strcmp(n, "write")) { O.write = i; cli_elem(t, n, wn, wt, 3, widx); }
        else die("run: output record %s has field %s; the runtime reads only (out bytes) (err bytes) (code int) (again int) (state T) (read (arr bytes)) (write (arr W)) (list (arr bytes))", sym_name[O.r->sym], n); }
    int sty = -1;
    if (I.state >= 0 || O.state >= 0) { if (I.state < 0 || O.state < 0 || I.r->fty[I.state] != O.r->fty[O.state]) die("run: state must be a field of both records, of the same type");
        sty = I.r->fty[I.state]; if (cli_has_db(sty, 0)) die("run: the state cannot hold a db"); }
    if ((I.files >= 0) != (O.read >= 0) || (I.wrote >= 0) != (O.write >= 0) || (I.dirs >= 0) != (O.list >= 0))
        die("run: files goes with read, wrote with write and dirs with list: name both or neither");
    /* what lives for the whole run: arguments, environment, stdin (heap generation that is never freed) */
    cli_cur = 0; i64 args = 0, env = 0, in = 0;
    if (I.args >= 0) { args = cli_block(argc, 0); for (int i = 0; i < argc; i++) ((i64 *)args)[1 + i] = cli_bytes(argv[i], strlen(argv[i]), 1); }
    if (I.env >= 0) { extern char **environ; int n = 0; while (environ[n]) n++; char **e = xmalloc((n + 1) * sizeof(char *)); memcpy(e, environ, n * sizeof(char *));
        qsort(e, n, sizeof(char *), cli_namecmp); env = cli_block(n, 0); for (int i = 0; i < n; i++) ((i64 *)env)[1 + i] = cli_bytes(e[i], strlen(e[i]), 1); free(e); }
    if (I.in >= 0) { size_t n = 0; char *s = cli_slurp(0, NULL, &n); in = cli_bytes(s ? s : "", s ? n : 0, 1); free(s); }
    cli_ng[0] = 0; cli_cur = 1; /* generation 0 above is permanent: forget its blocks so no keep frees them */
    i64 state = sty >= 0 ? cli_zero(sty, 0) : 0, files = 0, wrote = 0, dirs = 0;
    const char *ms = getenv("PURE_MAX_STEPS"); i64 max = ms ? atoll(ms) : 100000000; int Fty = I.files >= 0 ? telem[I.r->fty[I.files]] : 0, Dty = I.dirs >= 0 ? telem[I.r->fty[I.dirs]] : 0;
    for (i64 step = 0;; step++) {
        if (step >= max) { fprintf(stderr, "pure: program ran %lld steps (PURE_MAX_STEPS)\n", (long long)max); return 4; }
        arena_reset(); i64 x = arena_block(I.r->nf, 0);
        if (I.args >= 0) FLD(x, I.args) = args; if (I.env >= 0) FLD(x, I.env) = env; if (I.in >= 0) FLD(x, I.in) = in;
        if (I.now >= 0) { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); FLD(x, I.now) = (i64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000; }
        if (I.entropy >= 0) { u8 r[32]; if (getentropy(r, 32)) die("run: getentropy"); FLD(x, I.entropy) = cli_bytes((const char *)r, 32, 0); }
        if (I.step >= 0) FLD(x, I.step) = step; if (I.state >= 0) FLD(x, I.state) = state;
        if (I.files >= 0) FLD(x, I.files) = files ? files : arena_block(0, 0);
        if (I.wrote >= 0) FLD(x, I.wrote) = wrote ? wrote : arena_block(0, 0);
        if (I.dirs >= 0) FLD(x, I.dirs) = dirs ? dirs : arena_block(0, 0);
        i64 o = call_fn(d, &x, 0);
        if (O.out >= 0) cli_put(1, FLD(o, O.out)); if (O.err >= 0) cli_put(2, FLD(o, O.err));
        int again = O.again >= 0 && FLD(o, O.again);
        if (!again) return O.code >= 0 ? (int)(FLD(o, O.code) & 255) : 0;
        /* effects: writes in order, then reads and listings; their results go to the next step (in the arena, copied with the state) */
        i64 w = O.write >= 0 ? FLD(o, O.write) : 0, nw = w ? *(i64 *)w : 0; i64 wr = arena_block(nw, 0);
        for (i64 i = 0; i < nw; i++) { i64 e = ((i64 *)w)[1 + i], p = FLD(e, widx[0]), b = widx[1] >= 0 ? FLD(e, widx[1]) : 0; int app = widx[2] >= 0 && FLD(e, widx[2]);
            char path[4096]; i64 pn = *(i64 *)p; int ok = 0;
            if (pn > 0 && pn < (i64)sizeof path && !memchr((char *)p + 8, 0, pn)) { memcpy(path, (char *)p + 8, pn); path[pn] = 0;
                int fd = open(path, O_WRONLY | O_CREAT | (app ? O_APPEND : O_TRUNC), 0644);
                if (fd >= 0) { ok = 1; if (b) { const char *s = (const char *)b + 8; i64 n = *(i64 *)b; while (n > 0) { ssize_t r = write(fd, s, n); if (r < 0 && errno == EINTR) continue; if (r <= 0) { ok = 0; break; } s += r; n -= r; } }
                    if (close(fd)) ok = 0; } }
            ((i64 *)wr)[1 + i] = ok; }
        i64 rd = O.read >= 0 ? FLD(o, O.read) : 0, nr = rd ? *(i64 *)rd : 0; i64 fs = 0;
        if (I.files >= 0) { Def *F = defs[telem[Fty]]; fs = arena_block(nr, 0);
            for (i64 i = 0; i < nr; i++) { i64 p = ((i64 *)rd)[1 + i], pn = *(i64 *)p, e = arena_block(F->nf, 0); char path[4096]; size_t n = 0; char *s = NULL;
                if (pn > 0 && pn < (i64)sizeof path && !memchr((char *)p + 8, 0, pn)) { memcpy(path, (char *)p + 8, pn); path[pn] = 0; s = cli_slurp(-1, path, &n); }
                if (fidx[0] >= 0) FLD(e, fidx[0]) = p; if (fidx[1] >= 0) FLD(e, fidx[1]) = s != NULL; if (fidx[2] >= 0) FLD(e, fidx[2]) = cli_bytes(s ? s : "", s ? n : 0, 0);
                free(s); ((i64 *)fs)[1 + i] = e; } }
        i64 ls = O.list >= 0 ? FLD(o, O.list) : 0, nl = ls ? *(i64 *)ls : 0, ds = 0;
        if (I.dirs >= 0) { Def *D = defs[telem[Dty]]; ds = arena_block(nl, 0);
            for (i64 i = 0; i < nl; i++) { i64 p = ((i64 *)ls)[1 + i], pn = *(i64 *)p, e = arena_block(D->nf, 0); char path[4096]; DIR *dr = NULL; int cnt = 0, cap = 0; char **names = NULL;
                if (pn > 0 && pn < (i64)sizeof path && !memchr((char *)p + 8, 0, pn)) { memcpy(path, (char *)p + 8, pn); path[pn] = 0; dr = opendir(path); }
                if (dr) { struct dirent *de; while ((de = readdir(dr))) { if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
                        if (cnt == cap) names = realloc(names, (cap = cap ? 2 * cap : 64) * sizeof(char *)); names[cnt++] = strdup(de->d_name); } closedir(dr); }
                qsort(names, cnt, sizeof(char *), cli_namecmp); i64 a = arena_block(cnt, 0), kd = arena_block(cnt, 0);
                for (int k = 0; k < cnt; k++) { ((i64 *)a)[1 + k] = cli_bytes(names[k], strlen(names[k]), 0);
                    if (didx[3] >= 0) { char full[8192]; struct stat st; snprintf(full, sizeof full, "%s/%s", path, names[k]); ((i64 *)kd)[1 + k] = !lstat(full, &st) && S_ISDIR(st.st_mode); }
                    free(names[k]); } free(names);
                if (didx[0] >= 0) FLD(e, didx[0]) = p; if (didx[1] >= 0) FLD(e, didx[1]) = dr != NULL; if (didx[2] >= 0) FLD(e, didx[2]) = a; if (didx[3] >= 0) FLD(e, didx[3]) = kd; ((i64 *)ds)[1 + i] = e; } }
        /* everything the next step sees, copied out of the arena as one generation (the previous one is freed) */
        {   int old = cli_cur; cli_cur ^= 1; cli_mcap = 1024; cli_mused = 0; cli_memo = calloc(2 * cli_mcap, sizeof(i64));
            if (sty >= 0) state = cli_copy(FLD(o, O.state), sty);
            files = I.files >= 0 ? cli_copy(fs, I.r->fty[I.files]) : 0;
            wrote = I.wrote >= 0 ? cli_copy(wr, I.r->fty[I.wrote]) : 0;
            dirs = I.dirs >= 0 ? cli_copy(ds, I.r->fty[I.dirs]) : 0;
            free(cli_memo); for (size_t i = 0; i < cli_ng[old]; i++) free(cli_gen[old][i]); cli_ng[old] = 0; }
    }
}
/* ---- pure build on a program entry: a bundle.  The executable is this pure binary with the program appended:
 * each file's path and text, the entry's name, then the payload length and a magic trailer.  Started, it finds
 * the trailer, loads the files from memory, compiles them (no code cache on disk) and runs the entry as pure run
 * would, with argv[1..] as args.  So the shipped program is the source the tests ran, compiled by the same
 * compiler; the native ELF (src/elf.c) is still int-only.  Bundles run where pure runs (Linux, macOS). */
static const char bundle_magic[8] = { 'P', 'U', 'R', 'E', 'B', 'N', 'D', '1' };
static void bput32(Buf *b, u32 v) { bput(b, &v, 4); }
static int bundle_write(char **files, int nf, const char *entry, const char *out) {
    char self[4096]; if (os_self_exe(self, sizeof self)) die("build: cannot find the pure executable");
    size_t n; char *exe = read_file(self, &n);
    { size_t k = n; if (n > 16 && !memcmp(exe + n - 8, bundle_magic, 8)) { u64 pl; memcpy(&pl, exe + n - 16, 8); k = n - 16 - pl; } n = k; } /* never nest a bundle */
    Buf b = { 0 }; bput(&b, exe, n); free(exe); size_t p0 = b.n;
    bput32(&b, nf); for (int i = 0; i < nf; i++) { size_t m; char *t = read_file(files[i], &m); bput32(&b, strlen(files[i])); bput(&b, files[i], strlen(files[i])); u64 mm = m; bput(&b, &mm, 8); bput(&b, t, m); free(t); }
    bput32(&b, strlen(entry)); bput(&b, entry, strlen(entry)); u64 pl = b.n - p0; bput(&b, &pl, 8); bput(&b, bundle_magic, 8);
    int fd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0755); if (fd < 0) die("build: cannot write %s", out);
    for (size_t o = 0; o < b.n;) { ssize_t r = write(fd, b.p + o, b.n - o); if (r <= 0) die("build: write %s", out); o += r; } fchmod(fd, 0755); close(fd);
    int size = (int)b.n; free(b.p); return size;
}
static int bundle_main(int argc, char **argv) { /* -1: this executable is pure itself, not a bundle */
    char self[4096]; if (os_self_exe(self, sizeof self)) return -1;
    int fd = open(self, O_RDONLY); if (fd < 0) return -1; struct stat st; char tr[16];
    if (fstat(fd, &st) || st.st_size < 16 || pread(fd, tr, 16, st.st_size - 16) != 16 || memcmp(tr + 8, bundle_magic, 8)) { close(fd); return -1; }
    u64 pl; memcpy(&pl, tr, 8); if (pl > (u64)st.st_size - 16) { close(fd); return -1; }
    char *p = xmalloc(pl); if (pread(fd, p, pl, st.st_size - 16 - pl) != (ssize_t)pl) die("bundle: read"); close(fd);
    setenv("PURE_CACHE", "off", 1); pack_open(); sym_init(); runtime_init(); db_init();
    const char *q = p; u32 nf; memcpy(&nf, q, 4); q += 4; char **paths = xmalloc(nf * sizeof(char *)); char **texts = xmalloc(nf * sizeof(char *)); u64 *lens = xmalloc(nf * 8);
    for (u32 i = 0; i < nf; i++) { u32 k; memcpy(&k, q, 4); q += 4; paths[i] = strndup(q, k); q += k; memcpy(&lens[i], q, 8); q += 8; texts[i] = (char *)q; q += lens[i]; }
    u32 k; memcpy(&k, q, 4); q += 4; char *entry = strndup(q, k);
    ld_paths = paths; ld_n = nf; ld_fh = xcalloc(nf, sizeof(H)); ld_st = xcalloc(nf, sizeof(struct stat)); if (!def_file) def_file = xcalloc(MAXSYM, 1);
    for (u32 i = 0; i < nf; i++) { ld_fi = i; load_forms(texts[i], lens[i], paths[i]); ld_fi = -1; } /* texts stay: definitions point into them */
    load_finish(); compile_all(0, NULL);
    Def *d = defs[intern(entry, strlen(entry))]; if (!d || d->kind != D_FN) die("bundle: no function %s", entry);
    return cli_main(d, argc - 1, argv + 1);
}
