/* ------------------------------------------------------------ pure changes: a database's commits handed on (docs/query.md)
 * pure changes FILES --db DIR [--since SEQ --with FN] [--key NAME=FILE]...
 * FN is ((d db) (key bytes)) bytes.  It is called once, in key order, for every key a commit after SEQ wrote or deleted, with
 * d the newest commit, and what it answers goes to standard output; the last line on standard error names that commit:
 * the SEQ of the next run.  So another system can be kept up to date: a key that is gone is one that d no longer has.
 * The keys come from the log's own records, so a run costs what was written, not what is stored.  --since 0 hands over
 * every key.  The log is kept whole from the older of the two checkpoints the superblocks name; a SEQ before it is refused
 * (exit status 3: start again from 0).  Reads beside a running pure serve, as pure query does. */
static int ch_cmp(const void *a, const void *b) { return kcmp(*(const i64 *)a, *(const i64 *)b); }
static i64 (*ch_fn)(i64, i64); static i64 ch_root; static u64 ch_n;
static void ch_key(i64 k) { static u64 mark; if (!mark) mark = arena_ctl[0]; arena_ctl[0] = mark; ch_n++;
    i64 v = ch_fn(ch_root, bytes_new((u8 *)k + 8, *(i64 *)k)); if (*(i64 *)v && fwrite((u8 *)v + 8, 1, *(i64 *)v, stdout) != (size_t)*(i64 *)v) die("changes: cannot write"); }
static int ch_since(u64 since) { /* the keys of the commits after since; 0 when the log no longer reaches back to it */
    u64 off = 0, size = dbsf.end, best = 0; int nsb = 0; H prev = { 0, 0 };
    for (int i = 0; i < 2; i++) { DbSuper *s = (DbSuper *)(dbsf.map + 1024 + 64 * i); if (s->magic != DBS_SUPM || !heq(hbytes((u8 *)s + 16, sizeof *s - 16), s->hash)) continue; nsb++;
        DbRec *r; if (s->seq > since || (off && s->seq < best) || !(r = dbs_rec(s->ckpt, size, NULL)) || r->kind != REC_CKPT || r->seq != s->seq) continue; off = s->ckpt; best = s->seq; }
    if (!off && nsb) return 0;
    i64 *ks = 0; size_t n = 0, cap = 0; u64 seq = best; int any = off > 0; if (!off) off = DBS_HDR;
    for (DbRec *r; seq < dbs->seq && (r = dbs_rec(off, size, any ? NULL : &prev)); off += sizeof *r + r->len) {
        if (r->kind == REC_CKPT) seq = r->seq; if (r->kind != REC_TXN) { any = 0; prev = r->hash; continue; }
        if (r->seq != seq + 1 || !dbs_txn_ok(r)) break; seq = r->seq; any = 0; prev = r->hash; if (seq <= since) continue;
        for (const u8 *p = (const u8 *)(r + 1), *e = p + r->len - r->pad; p < e;) { i64 k = (i64)p; p += (8 + *(i64 *)p + 7) & ~7UL; i64 vl = *(i64 *)p; p += vl < 0 ? 8 : (8 + vl + 7) & ~7UL;
            if (n == cap && !(ks = realloc(ks, (cap = cap ? 2 * cap : 4096) * sizeof *ks))) die("changes: out of memory"); ks[n++] = k; } }
    if (seq != dbs->seq) die("changes: the log breaks after commit %llu", (unsigned long long)seq);
    if (n) qsort(ks, n, sizeof *ks, ch_cmp); for (size_t i = 0; i < n; i++) if (!i || kcmp(ks[i], ks[i - 1])) ch_key(ks[i]);
    free(ks); return 1;
}
static int changes_main(int argc, char **argv) {
    const char *dir = 0, *fn = 0; i64 since = -1;
    for (int i = 3; i < argc; i++) { if (i + 1 >= argc) usage(); if (!strcmp(argv[i], "--db")) dir = argv[++i]; else if (!strcmp(argv[i], "--with")) fn = argv[++i];
        else if (!strcmp(argv[i], "--since")) since = strtoll(argv[++i], 0, 10); else if (!strcmp(argv[i], "--key")) mac_add_key(argv[++i]); else usage(); }
    if (!dir || (since >= 0) != (fn != 0)) die("usage: pure changes FILES --db DIR [--since SEQ --with FN] [--key NAME=FILE]...");
    if (fn) { Def *d = defs[intern(fn, strlen(fn))]; if (!d || d->kind != D_FN || d->np != 2 || d->pty[0] != T_DB || d->pty[1] != T_BYTES || d->rty != T_BYTES) die("changes: %s must be ((d db) (key bytes)) bytes", fn);
        double tc; compile_all(0, &tc); ch_fn = (i64(*)(i64, i64))d->code[0]; }
    mac_serving = 1; ch_root = dbstore_open(dir, 0, 0, 0, 1);
    if (os_datasync(dbsf.fd)) die("changes: cannot sync %s", dir); /* a record may be read before the server's own sync covers it: what is handed on must survive a crash here */
    if (fn) { if ((u64)since > dbs->seq) { fprintf(stderr, "changes: commit %lld is not in %s, which is at %llu: another database, or one restored to an earlier commit\n", (long long)since, dir, (unsigned long long)dbs->seq); return 3; }
        if (since) { if (!ch_since(since)) { fprintf(stderr, "changes: the log of %s no longer reaches back to commit %lld: start again from 0\n", dir, (long long)since); return 3; } }
        else { DbIt t; it_init(&t, ch_root); static Buf ks; for (; t.h; it_next(&t)) ch_key(dks(t.n[t.h - 1], t.i[t.h - 1], &ks)); } }
    if (fflush(stdout)) die("changes: cannot write"); fprintf(stderr, "changes: %llu keys, commit %llu\n", (unsigned long long)ch_n, (unsigned long long)dbs->seq); return 0;
}
