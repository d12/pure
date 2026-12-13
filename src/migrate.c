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
static int verify_all;
static int tables_sync(i64 root, int apply, int quiet, i64 *out) {
    if (!ntbls) return 0;
    i64 cur = root; int ran[256] = { 0 }, any = 0;
    for (int progress = 1; progress;) { progress = 0;
        for (int i = 0; i < nmigrs; i++) { Migr *m = &migrs[i]; if (ran[i]) continue; const char *a = sym_name[m->from], *b = sym_name[m->to];
            if (!mg_call1(mg_fn(a, ".stamped"), cur) || mg_call1(mg_fn(b, ".stamped"), cur)) continue;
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
/* run on the committed database under the commit lock; one durable transaction */
static int tables_commit(int apply, int commit, int quiet) {
    dbs_lock(); DbSnap v = dbs_cur(); arena_reset(); i64 nd = 0; int r = tables_sync(v.root, apply, quiet, &nd);
    if (r > 0 && !commit) fprintf(stderr, "migrate: --check: the changes above were not committed\n");
    if (r > 0 && commit) { u64 c = dbs_commit(v.root, nd); if (c) { dbs_sync(c); if (!quiet) fprintf(stderr, "migrate: committed as %llu\n", (unsigned long long)c); } }
    dbs_unlock(); arena_reset(); return r;
}
static int migrate_main(const char *dbdir, int check) {
    if (!dbdir) die("usage: pure migrate FILES --db DIR [--check]");
    double tc; compile_all(0, &tc); dbstore_open(dbdir, 0, 1, 0, 0); verify_all = check;
    int r = tables_commit(1, !check, 0);
    if (r == 0) fprintf(stderr, "migrate: every table is at its declared layout\n");
    return r < 0;
}
