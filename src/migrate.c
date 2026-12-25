/* ------------------------------------------------------------ schema check and migrations on a durable database
 * Every table stamps its layout hash under P\2"l" (docs/tables.md).  Before a program runs against a database
 * (`pure serve --db`) and in `pure migrate --db`, each live table (one no migration starts from) must be stamped
 * with its own layout, or hold no keys at all (then it is stamped).  `pure migrate` gets there by running
 * declared migrations whose `from` layout is the stamped one, in declaration order until none applies, then runs
 * T.valid over every table a migration wrote, and commits the whole result as one transaction, or nothing.
 * All of it is Pure code from the expansion, called here only in order: the decisions are the program's. */
static Def *mg_fn(const char *t, const char *suffix) { char b[256]; snprintf(b, sizeof b, "%s%s", t, suffix); Def *d = defs[intern(b, strlen(b))]; if (!d || d->kind != D_FN || !d->code[0]) die("migrate: %s is missing (load lib/table.pure)", b); return d; }
static i64 mg_call1(Def *d, i64 a) { return ((i64(*)(i64))d->code[0])(a); }
/* 0: nothing to do; 1: the db changed (*out); -1: refused (message printed).  apply = 0 only stamps empty tables. */
static int verify_all, mg_skip_batched;
static int tables_sync(i64 root, int apply, int quiet, i64 *out) {
    if (!ntbls) return 0;
    i64 cur = root; int ran[256] = { 0 }, any = 0;
    for (int progress = 1; progress;) { progress = 0;
        for (int i = 0; i < nmigrs; i++) { Migr *m = &migrs[i]; if (ran[i]) continue; const char *a = sym_name[m->from], *b = sym_name[m->to];
            if (!mg_call1(mg_fn(a, ".stamped"), cur) || mg_call1(mg_fn(b, ".stamped"), cur)) continue;
            if (m->batch && mg_skip_batched) { if (!apply) { fprintf(stderr, "migrate: %s (%s -> %s) is pending: run pure migrate FILES --db DIR\n", sym_name[m->sym], a, b); return -1; }
                fprintf(stderr, "migrate: %s (%s -> %s) would run in batches of %ld (%lld rows)\n", sym_name[m->sym], a, b, m->batch, (long long)mg_call1(mg_fn(a, ".count"), cur)); ran[i] = 1; continue; }
            if (!apply) { fprintf(stderr, "migrate: %s (%s -> %s) is pending: run pure migrate FILES --db DIR\n", sym_name[m->sym], a, b); return -1; }
            double t0 = now(); i64 r = mg_call1(defs[m->sym], cur); i64 *w = (i64 *)r;
            if (w[1] == 2) { Table *B = table_named(m->to); int c = (int)w[2] - 1; fprintf(stderr, "migrate: %s refused: row %lld (from 0, in key order) of %s maps to a row of %s that fails check %s; nothing was committed\n", sym_name[m->sym], (long long)w[3], a, b, B && c >= 0 && c < B->nc ? sym_name[B->csym[c]] : "?"); return -1; }
            if (w[1] != 0) { fprintf(stderr, "migrate: %s refused: row %lld (from 0, in key order) of %s clashes on unique index %d of %s; nothing was committed\n", sym_name[m->sym], (long long)w[3], a, (int)w[2], b); return -1; }
            cur = w[2]; ran[i] = 1; progress = any = 1;
            if (!quiet) fprintf(stderr, "migrate: %s (%s -> %s): %lld rows in %.1f ms\n", sym_name[m->sym], a, b, (long long)mg_call1(mg_fn(b, ".count"), cur), (now() - t0) * 1e3); } }
    for (int i = 0; i < ntbls; i++) { Table *t = &tbls[i]; const char *n = sym_name[t->sym]; if (t->retired) continue;
        if (mg_call1(mg_fn(n, ".stamped"), cur)) continue;
        if (mg_call1(mg_fn(n, ".empty"), cur)) { cur = mg_call1(mg_fn(n, ".stamp"), cur); any = 1; continue; }
        fprintf(stderr, "migrate: table %s (prefix \"%s\"): the database holds another layout and no declared migration leads to this one; nothing was committed\n", n, t->pre); return -1; }
    for (int i = 0; i < ntbls; i++) { Table *t = &tbls[i]; int wrote = 0; if (t->retired) continue; /* --check (verify_all): every live table, e.g. after pure backup import */
        for (int j = 0; j < nmigrs; j++) wrote |= ran[j] && migrs[j].to == t->sym;
        if (!wrote && !verify_all) continue; const char *b = sym_name[t->sym]; double t0 = now();
        if (!mg_call1(mg_fn(b, ".valid"), cur)) { fprintf(stderr, "migrate: table %s fails %s.valid (a row that fails a check or does not decode, an index entry missing or stray, or a row above the id sequence); nothing was committed\n", b, b); return -1; }
        if (!quiet) fprintf(stderr, "migrate: %s.valid (%lld rows) in %.1f ms\n", b, (long long)mg_call1(mg_fn(b, ".count"), cur), (now() - t0) * 1e3); }
    *out = cur; return any;
}
/* (migration ... (batch N)): copy N rows per durable transaction, A untouched and still stamped until one small switch
 * transaction stamps B; a refusal (unique clash, failed check, B.valid) sweeps B's partial copy away, so A is as it was;
 * after the switch A's keys are swept N at a time.  Each step is resumable: the cursor and stamps are in the database. */
static i64 mg_call2(Def *d, i64 a, i64 b) { return ((i64(*)(i64, i64))d->code[0])(a, b); }
static i64 mg_commit(DbSnap v, i64 nd) { if (nd != v.root) { u64 c = dbs_commit(v.root, nd); if (c == DBS_FULL) die("migrate: disk full: batch not committed (earlier batches are; rerun to resume)"); if (c) dbs_sync(c); } return nd; }
static void mg_unwind(Migr *m) { const char *M = sym_name[m->sym]; Table *B = table_named(m->to);
    for (;;) { dbs_lock(); DbSnap v = dbs_cur(); arena_reset(); i64 cur = v.root;
        if (mg_call1(mg_fn(sym_name[B->sym], ".empty"), cur)) { mg_commit(v, mg_call1(mg_fn(M, ".forget"), cur)); dbs_unlock(); break; }
        mg_commit(v, mg_call2(mg_fn(M, ".sweep-to"), cur, m->batch)); dbs_unlock(); }
    fprintf(stderr, "migrate: %s: the rows copied so far were removed; %s is as it was\n", M, sym_name[m->from]);
}
static int batched_migrations(int quiet) {
    for (int progress = 1; progress;) { progress = 0;
        for (int i = 0; i < nmigrs; i++) { Migr *m = &migrs[i]; if (!m->batch) continue; const char *M = sym_name[m->sym], *a = sym_name[m->from], *b = sym_name[m->to];
            dbs_lock(); DbSnap v = dbs_cur(); arena_reset(); int as = mg_call1(mg_fn(a, ".stamped"), v.root), bs = mg_call1(mg_fn(b, ".stamped"), v.root);
            long long rows = mg_call1(mg_fn(a, ".count"), v.root), from = rows - mg_call1(mg_fn(M, ".left"), v.root); dbs_unlock();
            if (as && !bs) { double t0 = now(); long long nb = 0;
                if (!quiet) fprintf(stderr, "migrate: %s (%s -> %s): %lld rows in batches of %ld%s\n", M, a, b, rows, m->batch, from ? " (resuming)" : "");
                for (;;) { dbs_lock(); v = dbs_cur(); arena_reset();
                    if (mg_call1(mg_fn(M, ".left"), v.root) <= 0) { dbs_unlock(); break; }
                    i64 *w = (i64 *)mg_call2(mg_fn(M, ".next"), v.root, m->batch);
                    if (w[1] != 0) { Table *B = table_named(m->to); int c = (int)w[2] - 1;
                        if (w[1] == 2) fprintf(stderr, "migrate: %s refused: row %lld (from 0, in key order) of %s maps to a row of %s that fails check %s\n", M, (long long)w[3], a, b, B && c >= 0 && c < B->nc ? sym_name[B->csym[c]] : "?");
                        else fprintf(stderr, "migrate: %s refused: row %lld (from 0, in key order) of %s clashes on unique index %d of %s\n", M, (long long)w[3], a, (int)w[2], b);
                        dbs_unlock(); mg_unwind(m); return -1; }
                    mg_commit(v, w[2]); dbs_unlock(); nb++; }
                dbs_lock(); v = dbs_cur(); arena_reset(); double t1 = now();
                if (!mg_call1(mg_fn(b, ".valid"), v.root)) { dbs_unlock(); fprintf(stderr, "migrate: table %s fails %s.valid after %s\n", b, b, M); mg_unwind(m); return -1; }
                double t2 = now(); mg_commit(v, mg_call1(mg_fn(M, ".switch"), v.root)); dbs_unlock();
                if (!quiet) fprintf(stderr, "migrate: %s: copied in %lld transactions in %.1f ms, %s.valid in %.1f ms, switched to %s\n", M, nb, (t1 - t0) * 1e3, b, (t2 - t1) * 1e3, b);
                progress = 1; continue; }
            /* after the switch: A's keys go, unless a live table took A's prefix back */
            Table *A = table_named(m->from); int shared = 0; for (int t = 0; t < ntbls; t++) if (!tbls[t].retired && !strcmp(tbls[t].pre, A->pre)) shared = 1;
            if (!as && bs && !shared) { long long ns = 0; double t0 = now();
                for (;;) { dbs_lock(); v = dbs_cur(); arena_reset(); if (mg_call1(mg_fn(M, ".swept"), v.root)) { dbs_unlock(); break; }
                    mg_commit(v, mg_call2(mg_fn(M, ".sweep-from"), v.root, m->batch)); dbs_unlock(); ns++; }
                if (ns && !quiet) fprintf(stderr, "migrate: %s: %s's old keys removed in %lld transactions in %.1f ms\n", M, a, ns, (now() - t0) * 1e3); } } }
    return 0;
}
/* run on the committed database under the commit lock; one durable transaction */
static int tables_commit(int apply, int commit, int quiet) {
    dbs_lock(); DbSnap v = dbs_cur(); arena_reset(); i64 nd = 0; int r = tables_sync(v.root, apply, quiet, &nd);
    if (r > 0 && !commit) fprintf(stderr, "migrate: --check: the changes above were not committed\n");
    if (r > 0 && commit) { u64 c = dbs_commit(v.root, nd); if (c == DBS_FULL) die("migrate: disk full: nothing committed"); if (c) { dbs_sync(c); if (!quiet) fprintf(stderr, "migrate: committed as %llu\n", (unsigned long long)c); } }
    dbs_unlock(); arena_reset(); return r;
}
static int migrate_main(const char *dbdir, int check) {
    if (!dbdir) die("usage: pure migrate FILES --db DIR [--check]");
    double tc; compile_all(0, &tc); arena_ctl[2] = rc_allowed(); /* T.valid over millions of rows in one loop: each row's garbage goes back */ dbstore_open(dbdir, 0, 1, 0, 0); verify_all = check; mg_skip_batched = 1;
    if (!check && batched_migrations(0) < 0) { fprintf(stderr, "migrate: nothing else was committed\n"); return 1; }
    int r = tables_commit(1, !check, 0);
    if (r == 0) fprintf(stderr, "migrate: every table is at its declared layout\n");
    return r < 0;
}
/* ------------------------------------------------------------ pure load: rows exported from another database
 * pure load FILES --db DIR --rows FN=PATH... [--key NAME=FILE]... [--batch N] (docs/import.md).  PATH ("-": standard
 * input) holds one row per line, as Postgres writes COPY in text format; FN is ((d db) (line bytes)) pg.row
 * (lib/pgcopy.pure), the program's own mapping from a line to rows of its typed tables, so every index, check,
 * rollup and encrypted field is kept by the same generated save as at run time.  Lines go through FN in order and
 * commit every N rows (default 20000: one transaction is bounded by the arena), each commit durable.  A bad row is
 * reported and skipped and makes the exit status 1.  Before the first row empty tables are stamped (a pending
 * migration refuses the load); after the last, T.valid runs over every table, as pure migrate --check does (not with --no-valid,
 * for a few rows more in a large database: a catch-up that is checked otherwise, tools/pgmove.py).  Keys
 * are real (--key, as pure serve): encrypted fields are encrypted under them, Lockbox columns read with them. */
static int load_main(int argc, char **argv) {
    const char *dbdir = NULL, *rows[256]; int nrows = 0, novalid = 0; long batch = 20000;
    for (int i = 3; i < argc; i++) { if (!strcmp(argv[i], "--no-valid")) { novalid = 1; continue; } if (i + 1 >= argc) die("usage: pure load FILES --db DIR --rows FN=PATH... [--key NAME=FILE]... [--batch N]");
        if (!strcmp(argv[i], "--db")) dbdir = argv[++i]; else if (!strcmp(argv[i], "--rows") && nrows < 256) rows[nrows++] = argv[++i];
        else if (!strcmp(argv[i], "--key")) mac_add_key(argv[++i]); else if (!strcmp(argv[i], "--batch")) { batch = atol(argv[++i]); if (batch < 1) batch = 1; }
        else die("pure load: unknown option %s", argv[i]); }
    if (!dbdir || !nrows) die("usage: pure load FILES --db DIR --rows FN=PATH... [--key NAME=FILE]... [--batch N]");
    int rs = intern("pg.row", 6); if (!defs[rs] || defs[rs]->kind != D_REC) die("pure load: pg.row is not defined (load lib/pgcopy.pure)");
    Def *fn[256]; for (int r = 0; r < nrows; r++) { const char *eq = strchr(rows[r], '='); if (!eq || eq == rows[r]) die("--rows FN=PATH");
        Def *d = defs[intern(rows[r], eq - rows[r])]; if (!d || d->kind != D_FN || d->np != 2 || d->pty[0] != T_DB || d->pty[1] != T_BYTES || d->rty != rec_of(rs))
            die("pure load: %.*s must be ((d db) (line bytes)) pg.row", (int)(eq - rows[r]), rows[r]); fn[r] = d; }
    double tc; compile_all(0, &tc); arena_ctl[2] = rc_allowed(); mac_serving = 1; dbstore_open(dbdir, 0, 1, 0, 0);
    if (tables_commit(0, 1, 1) < 0) return 1;
    long long bad_all = 0, put_all = 0; char *line = NULL; size_t cap = 0;
    for (int r = 0; r < nrows; r++) { const char *path = strchr(rows[r], '=') + 1, *nm = sym_name[fn[r]->sym];
        FILE *f = strcmp(path, "-") ? fopen(path, "rb") : stdin; if (!f) die("pure load: cannot open %s", path);
        Sha256 h; sha256_init(&h); long long n = 0, put = 0, skip = 0, bad = 0; u64 why[256]; int nwhy = 0; /* the first 20 refused lines, then each further reason once */ double t0 = now(); int eof = 0;
        i64 (*F)(i64, i64) = (i64 (*)(i64, i64))fn[r]->code[0];
        while (!eof) { dbs_lock(); DbSnap v = dbs_cur(); arena_reset(); i64 cur = v.root;
            for (long b = 0, by = 0; b < batch && by < 64 << 20; b++) { ssize_t len = getline(&line, &cap, f); if (len <= 0) { eof = 1; break; }
                sha256_up(&h, line, len); if (line[len - 1] == '\n') len--; if (len == 2 && line[0] == '\\' && line[1] == '.') { eof = 1; break; } /* psql's end-of-data marker */
                by += len; n++; i64 *w = (i64 *)F(cur, bytes_new((u8 *)line, len));
                if (w[1] == 0) { cur = w[2]; put++; } else if (w[1] == 1) skip++;
                else { bad++; u64 hw = 1469598103934665603ull; for (i64 i = 0, m = *(i64 *)w[2]; i < m; i++) hw = (hw ^ ((u8 *)w[2])[8 + i]) * 1099511628211ull;
                    int k = 0; while (k < nwhy && why[k] != hw) k++; int fresh = k == nwhy && nwhy < 256; if (fresh) why[nwhy++] = hw;
                    if (bad <= 20 || fresh) fprintf(stderr, "load: %s: line %lld refused: %.*s\n", nm, n, (int)*(i64 *)w[2], (char *)w[2] + 8); } }
            if (cur != v.root) { u64 c = dbs_commit(v.root, cur); if (c == DBS_FULL) die("load: disk full: this batch not committed (earlier ones are)"); if (c) dbs_sync(c); }
            dbs_unlock(); }
        if (f != stdin) fclose(f); u8 d[32]; char hx[65]; sha256_fin(&h, d); for (int i = 0; i < 32; i++) sprintf(hx + 2 * i, "%02x", d[i]);
        fprintf(stderr, "load: %s: %lld lines, %lld saved, %lld skipped, %lld refused in %.1f ms; input sha256 %s\n", nm, n, put, skip, bad, (now() - t0) * 1e3, hx);
        bad_all += bad; put_all += put; }
    free(line); if (!put_all) { fprintf(stderr, "load: nothing saved\n"); return bad_all != 0; } /* the database is what it was: its validity is what the load that wrote it found */
    if (novalid) return bad_all != 0;
    verify_all = 1;
    if (tables_commit(0, 1, 0) < 0) return 1;
    fprintf(stderr, "load: every table is valid%s\n", bad_all ? "; some lines were refused" : "");
    return bad_all != 0;
}
