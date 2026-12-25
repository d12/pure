/* ------------------------------------------------------------ pure calls: one function over many inputs (docs/tooling.md)
 * pure calls FILES [--db DIR] [--config FILE]... [--files NAME=DIR]... [--key NAME=FILE]... FN
 * FN: bytes -> bytes, with a first parameter (d db) when --db is given (every call gets the store's version at the start,
 * read-only: a call that changes the value changes only its own) and a last one of a record type for the settings
 * --config names, as pure serve's entry.
 * Standard input is a sequence of frames, each a little-endian u32 length and that many bytes: one input.  Standard
 * output is, first, a frame of "HASH NAME" lines, the definitions FN can reach with their shallow hashes; then for each
 * input: u8 1 (0: the call trapped, its reason on stderr), a frame holding FN's answer, and a frame that is a
 * bit set over the first frame's lines (line i is bit i % 8 of byte i / 8): the definitions its result depends on,
 * which are the functions it executed and the records, sums and contracts those name (a shallow hash names a type
 * without its layout).
 * Everything loads and compiles once, traced (never inlined, so what ran is exact), and a call costs its own work: tools/
 * replay.py runs a thousand recorded requests a second this way.  The rule `pure test` selects by holds for any call: the
 * same input gives the same answer while every definition in its bit set keeps its shallow hash (calls resolve statically).
 * A child does the calls.  It reads each input to its last byte and no further and writes
 * each answer whole, so when a trap ends it the next child, forked from the same compiled state, goes on with the next. */
static int cl_in(void *p, size_t n) { u8 *b = p; size_t k = 0; while (k < n) { ssize_t r = read(0, b + k, n - k); if (r < 0 && errno == EINTR) continue; if (r <= 0) break; k += r; } if (k && k < n) die("calls: the input ends inside a frame"); return k == n; }
static void cl_out(const void *p, size_t n) { const u8 *b = p; while (n) { ssize_t r = write(1, b, n); if (r < 0 && errno == EINTR) continue; if (r <= 0) _exit(4); b += r; n -= r; } }
static int calls_main(int argc, char **argv) {
    const char *fn = 0, *dir = 0; for (int i = 3; i < argc; i++) { if (!strcmp(argv[i], "--key") && i + 1 < argc) mac_add_key(argv[++i]); else if (!strcmp(argv[i], "--db") && i + 1 < argc) dir = argv[++i];
        else if (!strcmp(argv[i], "--config") && i + 1 < argc) { if (cf_n == 16) die("at most 16 --config files"); cf_files[cf_n++] = argv[++i]; } else if (!strcmp(argv[i], "--files") && i + 1 < argc) fs_add(argv[++i]); else if (!strncmp(argv[i], "--", 2) || fn) usage(); else fn = argv[i]; }
    if (!fn) die("usage: pure calls FILES [--db DIR] [--config FILE]... [--files NAME=DIR]... [--key NAME=FILE]... FN < frames");
    int s = intern(fn, strlen(fn)); Def *d = defs[s]; int at0 = !!dir, cfg = d && d->kind == D_FN && !d->native && d->np == at0 + 2 && is_cfg(d->pty[at0 + 1]);
    if (!d || d->kind != D_FN || d->native || d->np != at0 + 1 + cfg || d->pty[at0] != T_BYTES || (dir && d->pty[0] != T_DB) || d->rty != T_BYTES) die("calls: %s is not (%s(x bytes)%s) bytes", fn, dir ? "(d db) " : "", cf_n ? " (c CONFIG-RECORD)" : "");
    if (cfg) cf_bind(d->pty[at0 + 1], fn); fs_index();
    mac_serving = 1; compile_all(1, 0); i64 root = dir ? dbstore_open(dir, 0, 0, 0, 1) : 0; int nc = closure(s), *cl = xmalloc((nc + 1) * sizeof(int)); memcpy(cl, tc_out, nc * sizeof(int));
    Buf h = { 0 }; bput(&h, "\0\0\0\0", 4); for (int i = 0; i < nc; i++) { Def *e = defs[cl[i]]; bprintf(&h, "%016llx%016llx %s\n", (unsigned long long)e->sh.a, (unsigned long long)e->sh.b, sym_name[cl[i]]); }
    u32 hn = (u32)(h.n - 4); memcpy(h.p, &hn, 4); cl_out(h.p, h.n); free(h.p); int *at = xcalloc(MAXSYM, sizeof(int)), *st = xmalloc((nc + 1) * sizeof(int)); for (int i = 0; i < nc; i++) at[cl[i]] = i; u32 kn = (nc + 7) / 8; u8 *hit = xmalloc(kn + 1);
    u32 *got = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0), was = 0; if (got == MAP_FAILED) die("calls: mmap failed"); /* inputs begun, over every child */
    for (;;) { pid_t p = fork(); if (p < 0) die("calls: fork failed");
        if (p) { int st; while (waitpid(p, &st, 0) < 0) if (errno != EINTR) die("calls: wait failed");
            if (WIFEXITED(st) && WEXITSTATUS(st) == 0) return 0; if (WIFEXITED(st) && WEXITSTATUS(st) == 4) return 4;
            if (WIFSIGNALED(st)) fprintf(stderr, "calls: signal %d: an arena or array limit, or a bug\n", WTERMSIG(st));
            if (*got == was) die("calls: the call loop died before it read an input"); was = *got;
            u8 z[9] = { 0 }; cl_out(z, 9); continue; }
        os_no_core(); volatile u8 *tr = (u8 *)TRACE; /* a trap is an answer here: no dump of the arena for a crash collector to write out */
        for (u32 n; cl_in(&n, 4); ) { ++*got; arena_reset(); db_rlog_reset(); dbw_reset(); blob_reset(); for (int i = 0; i < nc; i++) tr[cl[i]] = 0;
            u64 *c = arena_ctl; i64 x = c[0]; c[0] += 8 + (((u64)n + 7) & ~7ULL); if (c[0] > c[1]) die("arena exhausted"); *(i64 *)x = n; /* read in place: requests carry whole tables */
            if (n & 7) *(u64 *)((u8 *)x + 8 + (n & ~7u)) = 0; if (n && !cl_in((u8 *)x + 8, n)) die("calls: the input ends inside a frame");
            i64 r = dir ? ((i64(*)(i64, i64, i64))d->code[1])(root, x, hst_cfg) : ((i64(*)(i64, i64))d->code[1])(x, hst_cfg); memset(hit, 0, kn); int sp = 0; for (int i = 0; i < nc; i++) if (tr[cl[i]]) { hit[i >> 3] |= 1 << (i & 7); st[sp++] = cl[i]; }
            while (sp) { Def *e = defs[st[--sp]]; for (int j = 0; j < e->ncallees; j++) { int c = e->callees[j]; if (defs[c]->kind >= D_REC && !tr[c]) { tr[c] = 1; hit[at[c] >> 3] |= 1 << (at[c] & 7); st[sp++] = c; } } }
            u8 o[5] = { 1 }; u32 rn = (u32)*(i64 *)r; memcpy(o + 1, &rn, 4); cl_out(o, 5); cl_out((u8 *)r + 8, rn); cl_out(&kn, 4); cl_out(hit, kn); }
        _exit(0); }
}
