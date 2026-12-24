/* ------------------------------------------------------------ blobs: large byte strings outside the arena and the database
 * A blob is a byte string kept as a file named by its SHA-256 in the blob directory (`pure serve --blobs DIR`,
 * default DIR/blobs beside --db, else /tmp/pure-blobs), or, under test and run, in memory, emptied before each
 * test.  A program holds a reference: 48 bytes, the content hash then be64 offset and be64 length of a slice.
 * The bytes behind a hash never change, so each primitive over a reference is a pure function of its arguments:
 *   (blob-read ref off n)   bytes [off, off+n) of the slice, clipped to it; "" for a reference to nothing
 *   (blob-find ref pat from) the first index >= from of pat inside the slice, else -1
 *   (blob-of b)             the reference to b (whole); under pure serve the file is written and made durable
 * The host spools a request body the framer marks (the framing result's `spool` field) to a file as it arrives,
 * hashing as it goes, and gives the entry its reference in the input field `blob`: the body is never in memory
 * whole.  A contract request's `body-blob` field sends a referenced slice as the request body.
 * A reference is a capability: a program uses the ones the host gave it or blob-of made, never one from a client.
 * Files live until --blob-ttl (default 7 days) after their last write; a program that needs the bytes longer
 * copies them elsewhere (framework/storage.pure uploads them to S3 within minutes).
 * (presign name target now): a time-limited URL for an --endpoint signed with aws4 (S3 presigned GET or PUT).
 * The key stays in the runtime, like mac: the URL is a function of the arguments and a key no value holds. */
#include <dirent.h>
#include <sys/time.h>
typedef struct { u8 h[32]; u8 *p; size_t n; int map; } BlobM;
static BlobM blob_m[256]; static int blob_nm, blob_next; static int blob_serving; static char blob_dir[480]; static u64 blob_max_spool = 1ULL << 32;
static long blob_ttl = 7 * 86400; static u64 blob_ctr;
static u64 rd64(const u8 *p) { u64 v = 0; for (int i = 0; i < 8; i++) v = v << 8 | p[i]; return v; }
static void wr64(u8 *p, u64 v) { for (int i = 7; i >= 0; i--) { p[i] = v & 255; v >>= 8; } }
static void blob_path(const u8 *h, char *o, size_t on) { char x[65]; hex_lower(h, 32, x); snprintf(o, on, "%s/%s", blob_dir, x); }
static void blob_reset(void) { if (blob_serving) return; for (int i = 0; i < blob_nm; i++) free(blob_m[i].p); blob_nm = 0; }
static void blob_dir_init(const char *dbdir) {
    if (!blob_dir[0]) snprintf(blob_dir, sizeof blob_dir, "%s", dbdir ? dbdir : "/tmp/pure-blobs");
    if (dbdir && !strcmp(blob_dir, dbdir)) snprintf(blob_dir, sizeof blob_dir, "%s/blobs", dbdir);
    mkdir(blob_dir, 0700); struct stat st; if (stat(blob_dir, &st) || !S_ISDIR(st.st_mode)) die("serve: cannot use blob directory %s", blob_dir);
}
/* ---- read-only file directories: pure serve --files NAME=DIR (a built front end, say).  Before the workers fork, every
 * regular file under DIR (names starting with '.' skipped) is mapped read-only for the life of the process and hashed,
 * and (file-ref name path) answers its blob reference: the same 48 bytes as a blob's, so blob-read, blob-find, a
 * contract's body-blob and an output's out-blob all take it, and the file's content hash is in it (an ETag needs no
 * more).  path is relative to DIR, without a leading slash; anything not indexed at startup, "../x" included, is "".
 * Under test and run there are no directories, so file-ref is "" and a test of a file handler uses blob-of. */
static i64 blob_bytes(const u8 *p, size_t n); static i64 blob_mkref(const u8 *h, u64 n);
typedef struct { char *k; size_t kn; u8 h[32]; const u8 *p; size_t n; struct stat st; u8 cur, seen; } FsE;
static FsE *fs_e; static int fs_n, fs_cap; static int *fs_byk, *fs_byh; static u64 fs_mask;
static const char *fs_spec[64]; static int fs_nspec, fs_scan; static double fs_last; /* fs_scan: a rescan under pure serve --reload */
static FsE *fs_by_key(const char *k, size_t n);
static u64 fs_hk(const char *k, size_t n) { u64 h = 0x9e3779b97f4a7c15ULL; for (size_t i = 0; i < n; i++) h = fmix(h ^ (u8)k[i]); return h; }
static void fs_walk(const char *name, const char *root, const char *rel, int depth) {
    char d[4200]; snprintf(d, sizeof d, "%s%s%s", root, *rel ? "/" : "", rel); DIR *dp = opendir(d); if (!dp) die("--files %s: cannot read %s", name, d);
    struct dirent *de; while ((de = readdir(dp))) { if (de->d_name[0] == '.') continue;
        char r[4200], f[8400]; snprintf(r, sizeof r, "%s%s%s", rel, *rel ? "/" : "", de->d_name); snprintf(f, sizeof f, "%s/%s", root, r); struct stat st; if (stat(f, &st)) continue;
        if (S_ISDIR(st.st_mode)) { if (depth < 32) fs_walk(name, root, r, depth + 1); continue; } if (!S_ISREG(st.st_mode)) continue;
        char k[8400]; size_t kn = (size_t)snprintf(k, sizeof k, "%s/%s", name, r);
        if (fs_scan) { FsE *o = fs_by_key(k, kn); if (o && os_file_same(&st, &o->st)) { o->seen = 1; continue; } }
        int fd = open(f, O_RDONLY); if (fd < 0) { if (fs_scan) continue; die("--files: cannot open %s", f); }
        if (fs_scan && (fstat(fd, &st) || !S_ISREG(st.st_mode))) { close(fd); continue; }
        size_t n = st.st_size; const u8 *m = (const u8 *)"";
        if (n) { m = mmap(0, n, PROT_READ, MAP_SHARED, fd, 0); if (m == MAP_FAILED) { if (fs_scan) { close(fd); continue; } die("--files: cannot map %s", f); } } close(fd);
        if (fs_n == fs_cap) { fs_cap = fs_cap ? 2 * fs_cap : 256; fs_e = realloc(fs_e, fs_cap * sizeof *fs_e); if (!fs_e) die("oom"); }
        FsE *e = &fs_e[fs_n++]; e->kn = kn; e->k = xmalloc(kn + 1); memcpy(e->k, k, kn + 1);
        sha256(m, n, e->h); e->p = m; e->n = n; e->st = st; e->cur = 1; e->seen = 1; }
    closedir(dp);
}
static void fs_add(const char *spec) { /* NAME=DIR; call fs_index once all are added */
    const char *eq = strchr(spec, '='); if (!eq || eq == spec || eq - spec >= 64 || memchr(spec, '/', eq - spec)) die("--files NAME=DIR (NAME without '/')");
    char nm[64]; memcpy(nm, spec, eq - spec); nm[eq - spec] = 0; struct stat st; if (stat(eq + 1, &st) || !S_ISDIR(st.st_mode)) die("--files %s: %s is not a directory", nm, eq + 1);
    fs_walk(nm, eq + 1, "", 0); if (fs_nspec < 64) fs_spec[fs_nspec++] = spec;
}
static void fs_index(void) { /* two open-addressing tables over the entries: by name/path and by content hash */
    if (!fs_n) return; u64 sz = 16; while (sz < 2 * (u64)fs_n) sz *= 2; fs_mask = sz - 1; fs_byk = xmalloc(sz * sizeof *fs_byk); fs_byh = xmalloc(sz * sizeof *fs_byh);
    for (u64 i = 0; i < sz; i++) fs_byk[i] = fs_byh[i] = -1;
    for (int i = 0; i < fs_n; i++) { if (fs_e[i].cur) { u64 j = fs_hk(fs_e[i].k, fs_e[i].kn) & fs_mask; while (fs_byk[j] >= 0) j = (j + 1) & fs_mask; fs_byk[j] = i; }
        u64 h; memcpy(&h, fs_e[i].h, 8); u64 j = h & fs_mask; while (fs_byh[j] >= 0) j = (j + 1) & fs_mask; fs_byh[j] = i; }
}
static FsE *fs_by_key(const char *k, size_t n) { if (!fs_n || !fs_byk) return 0;
    for (u64 j = fs_hk(k, n) & fs_mask; fs_byk[j] >= 0; j = (j + 1) & fs_mask) { FsE *e = &fs_e[fs_byk[j]]; if (e->kn == n && !memcmp(e->k, k, n)) return e; } return 0; }
/* pure serve --reload: each worker looks at its --files directories again (a front end rebuilt by `pure wasm --watch`).
 * A changed file is a new entry; the old one keeps its mapping and stays findable by hash, so a reference already
 * handed out still reads the bytes it named, and only the name moves to the new content (a new hash, a new ETag).
 * Writers should replace a file by rename, as `pure wasm` does: a file rewritten in place changes under its mapping. */
static void fs_rescan(void) {
    if (!fs_nspec) return; double t = now(); if ((t - fs_last) * 1e3 < 100) return; fs_last = t;
    int n0 = fs_n; for (int i = 0; i < fs_n; i++) fs_e[i].seen = 0;
    fs_scan = 1; for (int i = 0; i < fs_nspec; i++) { const char *eq = strchr(fs_spec[i], '='); char nm[64]; memcpy(nm, fs_spec[i], eq - fs_spec[i]); nm[eq - fs_spec[i]] = 0;
        struct stat st; if (!stat(eq + 1, &st) && S_ISDIR(st.st_mode)) fs_walk(nm, eq + 1, "", 0); } fs_scan = 0;
    int moved = fs_n != n0; for (int i = 0; i < n0; i++) if (fs_e[i].cur && !fs_e[i].seen) { fs_e[i].cur = 0; moved = 1; }
    if (!moved) return; /* the new entries replace their names: drop the older entries' claim on them */
    for (int i = n0; i < fs_n; i++) { FsE *o = fs_by_key(fs_e[i].k, fs_e[i].kn); if (o) o->cur = 0; }
    free(fs_byk); free(fs_byh); fs_byk = fs_byh = 0; fs_index();
}
static void fs_rescan_now(void) { fs_last = 0; fs_rescan(); } /* pure serve --swap: a release's files move with its code */
static FsE *fs_by_hash(const u8 *h) { if (!fs_n) return 0; u64 x; memcpy(&x, h, 8); for (u64 j = x & fs_mask; fs_byh[j] >= 0; j = (j + 1) & fs_mask) if (!memcmp(fs_e[fs_byh[j]].h, h, 32)) return &fs_e[fs_byh[j]]; return 0; }
static i64 file_ref_prim(i64 nm, i64 path) {
    size_t a = *(i64 *)nm, b = *(i64 *)path; if (!fs_n || a + 1 + b > 8400) return blob_bytes(0, 0); char k[8400]; memcpy(k, (u8 *)nm + 8, a); k[a] = '/'; memcpy(k + a + 1, (u8 *)path + 8, b);
    for (u64 j = fs_hk(k, a + 1 + b) & fs_mask; fs_byk[j] >= 0; j = (j + 1) & fs_mask) { FsE *e = &fs_e[fs_byk[j]]; if (e->kn == a + 1 + b && !memcmp(e->k, k, e->kn)) return blob_mkref(e->h, e->n); }
    return blob_bytes(0, 0);
}
static i64 file_reft_prim(i64 nm, i64 path) { DB_MARK(DB_FILE_REF); return file_ref_prim(nm, path); }
/* a reference's slice when it names a --files file: a pointer into a mapping that is never unmapped; else 0 */
static const u8 *fs_slice(i64 r, size_t *n) {
    const u8 *rp = (u8 *)r + 8; FsE *e = fs_by_hash(rp); if (!e) return 0; u64 off = rd64(rp + 32), len = rd64(rp + 40);
    size_t s = off < e->n ? off : e->n; *n = len < e->n - s ? len : e->n - s; return e->p + s;
}
/* the bytes behind a hash: a cached read-only mapping under serve (a file never changes once named), else memory */
static const u8 *blob_get(const u8 *h, size_t *n) {
    FsE *fe = fs_by_hash(h); if (fe) { *n = fe->n; return fe->p; }
    for (int i = 0; i < blob_nm; i++) if (!memcmp(blob_m[i].h, h, 32)) { *n = blob_m[i].n; return blob_m[i].p ? blob_m[i].p : (const u8 *)""; }
    if (!blob_serving) return 0;
    char p[600]; blob_path(h, p, sizeof p); int fd = open(p, O_RDONLY); if (fd < 0) return 0;
    struct stat st; if (fstat(fd, &st)) { close(fd); return 0; } size_t sz = st.st_size; u8 *m = 0;
    if (sz) { m = mmap(0, sz, PROT_READ, MAP_SHARED, fd, 0); if (m == MAP_FAILED) { close(fd); return 0; } } close(fd);
    int slot; if (blob_nm < 256) slot = blob_nm++; /* a full cache drops the oldest mapping; nothing holds a pointer across calls */
    else { slot = blob_next++ & 255; if (blob_m[slot].map && blob_m[slot].n) munmap(blob_m[slot].p, blob_m[slot].n); }
    memcpy(blob_m[slot].h, h, 32); blob_m[slot].p = m; blob_m[slot].n = sz; blob_m[slot].map = 1; *n = sz; return m ? m : (const u8 *)"";
}
/* a reference's slice [s, e) of the blob's bytes; 0 for a malformed reference or a blob that is not there */
static const u8 *blob_slice(i64 r, size_t *s, size_t *e) {
    if (*(i64 *)r != 48) return 0; const u8 *rp = (u8 *)r + 8; size_t n; const u8 *p = blob_get(rp, &n); if (!p) return 0;
    u64 off = rd64(rp + 32), len = rd64(rp + 40); *s = off < n ? off : n; *e = len < n - *s ? *s + len : n; return p;
}
static i64 blob_bytes(const u8 *p, size_t n) { i64 b = arena_block(n, 1); if (n) memcpy((u8 *)b + 8, p, n); return b; }
static i64 blob_read_prim(i64 r, i64 off, i64 n) {
    size_t s, e; const u8 *p = blob_slice(r, &s, &e); if (!p || n <= 0) return blob_bytes(0, 0);
    size_t a = off <= 0 ? s : (u64)off < e - s ? s + off : e, b = (u64)n < e - a ? a + n : e; return blob_bytes(p + a, b - a);
}
static i64 blob_find_prim(i64 r, i64 pat, i64 from) {
    size_t s, e; const u8 *p = blob_slice(r, &s, &e); if (!p) return -1; size_t pn = *(i64 *)pat; u64 f = from < 0 ? 0 : from;
    if (f > e - s || pn > e - s - f) return -1; if (!pn) return f;
    const u8 *q = memmem(p + s + f, e - s - f, (u8 *)pat + 8, pn); return q ? (i64)(q - p - s) : -1;
}
static i64 blob_mkref(const u8 *h, u64 n) { i64 b = arena_block(48, 1); u8 *q = (u8 *)b + 8; memcpy(q, h, 32); wr64(q + 32, 0); wr64(q + 40, n); return b; }
static int blob_commit_file(int fd, const char *tmp, const u8 *h) { /* durable under its hash name, or 0 */
    char p[600]; blob_path(h, p, sizeof p); int ok = !os_datasync(fd); close(fd);
    if (ok && !access(p, F_OK)) { unlink(tmp); utimes(p, 0); return 1; } /* the same bytes are there already: keep them alive */
    if (!ok || rename(tmp, p)) { unlink(tmp); return 0; }
    int dfd = open(blob_dir, O_RDONLY); if (dfd >= 0) { if (fsync(dfd)) {} close(dfd); } return 1;
}
static i64 blob_of_prim(i64 b) {
    size_t n = *(i64 *)b; u8 h[32]; sha256((u8 *)b + 8, n, h); size_t m;
    if (blob_get(h, &m)) return blob_mkref(h, n);
    if (!blob_serving) { if (blob_nm == 256) die("blob-of: more than 256 blobs in one test or run"); BlobM *x = &blob_m[blob_nm++]; memcpy(x->h, h, 32); x->p = xmalloc(n + 1); memcpy(x->p, (u8 *)b + 8, n); x->n = n; x->map = 0; return blob_mkref(h, n); }
    char tmp[600]; snprintf(tmp, sizeof tmp, "%s/.tmp.%d.%llu", blob_dir, getpid(), (unsigned long long)++blob_ctr); int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) { fprintf(stderr, "pure serve: blob-of: cannot write %s\n", tmp); __builtin_trap(); }
    for (size_t o = 0; o < n;) { ssize_t w = write(fd, (u8 *)b + 8 + o, n - o); if (w <= 0) { close(fd); unlink(tmp); fprintf(stderr, "pure serve: blob-of: write failed\n"); __builtin_trap(); } o += w; }
    if (!blob_commit_file(fd, tmp, h)) { fprintf(stderr, "pure serve: blob-of: cannot make %s durable\n", tmp); __builtin_trap(); }
    return blob_mkref(h, n);
}
/* ---- spooling a body as it arrives (src/host.c) */
typedef struct Spool { int fd; u64 left, total; Sha256 s; char tmp[600]; } Spool;
static Spool *spool_start(u64 n) {
    Spool *s = xcalloc(1, sizeof *s); snprintf(s->tmp, sizeof s->tmp, "%s/.tmp.%d.%llu", blob_dir, getpid(), (unsigned long long)++blob_ctr);
    s->fd = open(s->tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600); if (s->fd < 0) { fprintf(stderr, "pure serve: cannot spool to %s\n", s->tmp); free(s); return 0; }
    s->left = s->total = n; sha256_init(&s->s); return s;
}
static void spool_abort(Spool *s) { if (!s) return; close(s->fd); unlink(s->tmp); free(s); }
static int spool_write(Spool *s, const u8 *p, size_t n) {
    sha256_up(&s->s, p, n); s->left -= n;
    for (size_t o = 0; o < n;) { ssize_t w = write(s->fd, p + o, n - o); if (w <= 0) return -1; o += w; } return 0;
}
static int spool_finish(Spool *s, u8 *ref) { /* ref: 48 bytes; frees s */
    sha256_fin(&s->s, ref); wr64(ref + 32, 0); wr64(ref + 40, s->total); int ok = blob_commit_file(s->fd, s->tmp, ref); free(s); return ok;
}
static void spool_drain(struct Conn *c) { /* buffered bytes past the framed head go to the spool file; the head and any later message stay */
    size_t k = c->nin - c->mlen; if (k > c->sp->left) k = c->sp->left;
    if (k) { if (spool_write(c->sp, (u8 *)c->in + c->mlen, k)) { spool_abort(c->sp); c->sp = 0; c->close = 1; return; }
        memmove(c->in + c->mlen, c->in + c->mlen + k, c->nin - c->mlen - k); c->nin -= k; }
    if (!c->sp->left) { Spool *s = c->sp; c->sp = 0; if (!spool_finish(s, c->bref)) { c->close = 1; return; } c->bready = 1; }
}
/* the first worker drops files a week (--blob-ttl) past their last write, and spool files abandoned for a day */
static void blob_sweep(void) {
    static double last; if (now() - last < 600) return; last = now();
    DIR *d = opendir(blob_dir); if (!d) return; struct dirent *e; time_t t = time(0); char p[1024];
    while ((e = readdir(d))) { if (e->d_name[0] == '.' && strncmp(e->d_name, ".tmp.", 5)) continue; snprintf(p, sizeof p, "%s/%s", blob_dir, e->d_name);
        struct stat st; if (stat(p, &st) || !S_ISREG(st.st_mode)) continue;
        if (t - st.st_mtime > (e->d_name[0] == '.' ? 86400 : blob_ttl)) unlink(p); }
    closedir(d);
}
/* ---- presigned URLs: SigV4 in the query string, for an --endpoint signed aws4 (S3).  target is "METHOD /path?query"
 * (path and query already percent-encoded, as on the wire); now is the signing time in ms, an input the program got
 * from the host, so the URL is a pure function of its arguments and the runtime's key.  X-Amz-Expires defaults to
 * 900 s; a program may set it (and response-content-type, response-content-disposition) in the query.  Under test
 * and run the URL names NAME.test and is signed with a fixed public key, like mac.  Lines "\nname: value" after the query
 * are headers the request must send exactly (an upload's content-length and content-type): lower-case names that sort
 * before "host", in order, at most 4; they are signed with host. */
static Endp *fl_endpoint(const char *cn);
static i64 presign_prim(i64 nm, i64 tg, i64 at) {
    char name[64]; i64 nn = *(i64 *)nm; if (nn >= 64) nn = 63; memcpy(name, (u8 *)nm + 8, nn); name[nn] = 0;
    const char *t = (const char *)tg + 8; size_t tn = *(i64 *)tg, sp = 0; const char *hl = memchr(t, '\n', tn), *he = t + tn; if (hl) tn = (size_t)(hl - t); while (sp < tn && t[sp] != ' ') sp++;
    char method[16]; snprintf(method, sizeof method, "%.*s", (int)(sp < 15 ? sp : 15), t); const char *pq = sp < tn ? t + sp + 1 : "/"; size_t pqn = sp < tn ? tn - sp - 1 : 1;
    const char *qm = memchr(pq, '?', pqn); size_t pn = qm ? (size_t)(qm - pq) : pqn; const char *uq = qm ? qm + 1 : ""; size_t uqn = qm ? pqn - pn - 1 : 0;
    char host[300], region[32], service[32], tsec[300], akid[256], tok[4096]; const char *scheme = "https";
    if (blob_serving) { Endp *e = fl_endpoint(name);
        if (!e || e->auth != 1) { fprintf(stderr, "pure serve: (presign \"%s\" ...) needs --endpoint %s=https://HOST and --sign %s=aws4:REGION:SERVICE\n", name, name, name); __builtin_trap(); }
        aws_creds(); snprintf(host, sizeof host, (e->tls ? e->port == 443 : e->port == 80) ? "%s" : "%s:%d", e->host, e->port); scheme = e->tls ? "https" : "http";
        snprintf(region, sizeof region, "%s", e->region); snprintf(service, sizeof service, "%s", e->service); snprintf(tsec, sizeof tsec, "%s", aws_secret); snprintf(akid, sizeof akid, "%s", aws_id); snprintf(tok, sizeof tok, "%s", aws_token); }
    else { snprintf(host, sizeof host, "%s.test", name); strcpy(region, "test"); strcpy(service, "s3"); snprintf(tsec, sizeof tsec, "pure test key %s", name); strcpy(akid, "TEST"); tok[0] = 0; }
    time_t ts = at / 1000; struct tm g; gmtime_r(&ts, &g); char amz[20]; strftime(amz, sizeof amz, "%Y%m%dT%H%M%SZ", &g);
    Buf q = { 0 }; if (uqn) bput(&q, uq, uqn);
    int has_exp = 0; for (size_t i = 0; i + 14 <= uqn; i++) if ((i == 0 || uq[i - 1] == '&') && !memcmp(uq + i, "X-Amz-Expires=", 14)) has_exp = 1;
    bprintf(&q, "%sX-Amz-Algorithm=AWS4-HMAC-SHA256&X-Amz-Credential=", q.n ? "&" : ""); Buf cr = { 0 }; bprintf(&cr, "%s/%.8s/%s/%s/aws4_request", akid, amz, region, service); uri_enc(&q, (u8 *)cr.p, cr.n, 0); free(cr.p);
    Hdr h[5]; int nh = 0; for (const char *p = hl; p && nh < 4;) { const char *b = p + 1, *e = memchr(b, '\n', (size_t)(he - b)), *end = e ? e : he, *c = memchr(b, ':', (size_t)(end - b)); p = e;
        if (!c) continue; const char *v = c + 1; while (v < end && *v == ' ') v++; h[nh++] = (Hdr){ (char *)b, (size_t)(c - b), (u8 *)v, (size_t)(end - v) }; }
    bprintf(&q, "&X-Amz-Date=%s%s&X-Amz-SignedHeaders=", amz, has_exp ? "" : "&X-Amz-Expires=900"); for (int i = 0; i < nh; i++) { uri_enc(&q, (u8 *)h[i].n, h[i].nn, 0); bput(&q, "%3B", 3); } bput(&q, "host", 4);
    if (tok[0]) { bput(&q, "&X-Amz-Security-Token=", 22); uri_enc(&q, (u8 *)tok, strlen(tok), 0); }
    h[nh++] = (Hdr){ "host", 4, (u8 *)host, strlen(host) }; Buf auth = { 0 };
    aws4_sign(akid, tsec, region, service, amz, method, pn ? (u8 *)pq : (u8 *)"/", pn ? pn : 1, (u8 *)q.p, q.n, h, nh, "UNSIGNED-PAYLOAD", &auth);
    char *sig = strstr(auth.p, "Signature="); Buf u = { 0 };
    bprintf(&u, "%s://%s", scheme, host); if (pn) bput(&u, pq, pn); else bput(&u, "/", 1); bput(&u, "?", 1); bput(&u, q.p, q.n); bprintf(&u, "&X-Amz-Signature=%.64s", sig ? sig + 10 : "");
    i64 r = blob_bytes((u8 *)u.p, u.n); free(q.p); free(auth.p); free(u.p); return r;
}
static i64 blob_readt_prim(i64 r, i64 o, i64 n) { DB_MARK(DB_BLOB_READ); return blob_read_prim(r, o, n); }
static i64 blob_findt_prim(i64 r, i64 p, i64 f) { DB_MARK(DB_BLOB_FIND); return blob_find_prim(r, p, f); }
static i64 blob_oft_prim(i64 b) { DB_MARK(DB_BLOB_OF); return blob_of_prim(b); }
static i64 presignt_prim(i64 n, i64 t, i64 a) { DB_MARK(DB_PRESIGN); return presign_prim(n, t, a); }
