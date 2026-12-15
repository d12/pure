# Caching

Rails apps cache in three places: fragments of views (`cache @post do ... end`), arbitrary values (`Rails.cache.fetch(key) { ... }`), and HTTP (`fresh_when`, ETags). The hard part in Rails is invalidation: a cache key built from `updated_at` misses a change that did not touch the timestamp, a `touch: true` chain is forgotten, a stale fragment is served. Pure has these pieces, and none needs invalidating by hand.

| Piece | Layer | What it saves |
|---|---|---|
| `(cached NAME F)` | language and runtime (`src/table.c` expands it, `src/memo.c` caches under `pure serve`) | the work: computing a fragment or a value again |
| `(cached NAME F)`, `F` taking a db first (a view) | same | the work of a whole page or query: reading and rendering again while nothing it read has changed |
| `http.etag`, `http.fresh` | web framework (`framework/http.pure`) | the bytes: a body the client already holds is answered `304` |

## `(cached NAME F)`: functions cached by the bytes of their arguments

```
(def post-li (id (author bytes) (body bytes)) html ...)   ; F: int and bytes parameters, no db
(cached post-li-cached post-li)                           ; NAME is F, cached
```

`F` must be defined before the form. Its parameters (up to 6) are `int` or `bytes`, never a `db`, and it returns `int`, `bytes`, or a record of `int` and `bytes` fields (`html` and `json` are such records). The form expands to an ordinary definition:

```
(def post-li-cached (p0 (p1 bytes) (p2 bytes)) html (post-li p0 p1 p2))
```

So tests, traces, test selection and proofs see a call of `F` and nothing else: a cached function means exactly what `F` means, and `app-cached-is-the-function` in the feed app checks it on values.

**Why nothing is invalidated.** Every Pure function is a pure function of its arguments, and `F` has no database parameter, so its result is determined by the bytes of its arguments. The cache key is exactly those bytes (an `int` as 8 bytes; a `bytes` value as its 8-byte length and its contents, so no two argument lists share a key), compared in full on lookup, not by hash. A hit therefore returns what the call would have returned, always. The caller does the reads (`post.get`, `user-name`) and passes what it read, so:

- a changed row is a different key, so the old entry is never hit again (it ages out);
- the transaction's read set stays exact, because the reads happen in the handler on every request, hit or miss. Conflict detection, read-set test selection and `pure test --reads` are unaffected;
- a code change is a new program: the cache lives in the serving process, so a deploy starts empty. There is no way to serve a fragment rendered by old code.

This is Rails' key-based expiration done exactly. A Rails cache key is a summary of the inputs (`posts/1-20261213...`), so it is right only if the summary covers everything the block reads. Here the key is the inputs.

**What the runtime does.** Only `pure serve` caches. After compiling, it points `NAME`'s production slot at a trampoline (`src/memo.c`) that builds the key, looks it up in a per-worker hash table, and on a hit copies the stored result into the request's arena. On a miss it calls `NAME`'s own code and copies the result out of the arena. `NAME` is never inlined into its callers (`inlinable` checks it), so every production call goes through the slot. Workers are forked processes, so each has its own cache, with no locks or sharing. `--cache-mb N` bounds each worker's cache (default 64; `0` turns caching off), counting each entry's malloc blocks with their headers, so the bound is on the heap the cache really holds (before 2026-12-15 only the bytes asked for were counted, and a full cache of small entries held several MB more than its budget). A CLOCK sweep evicts entries that have not been hit since the hand last passed. The health port adds `cache-hits N cache-misses N cache-evicted N cache-bytes N`.

`pure test`, `pure run` and `pure prove` never cache: they run `F`. So a test can never pass because of a cache.

**When it pays.** When `F` costs more than copying its result and hashing its arguments. JSON and HTML escaping are per-byte loops, and the feed renders a post's JSON from the post's fields and its author's name (`post-obj`) and a post's list item from its fields (`post-li`).

Measured on the sandbox Xeon (4 cores shared with the load generator), feed app, 2 workers, durable database, `GET /users/ada/posts?limit=20` with 20 posts of 270 bytes each, full of quotes, `<`, `&` and backslashes to escape, with `bench/http_load.c` (16 connections, 3 s), 2026-12-13:

| | req/s | p50 | p99 |
|---|---:|---:|---:|
| `--cache-mb 0` (no caching) | 3,474 | 4.65 ms | 7.52 ms |
| default (`post-obj` cached) | 9,841 | 1.53 ms | 2.86 ms |

20 misses (one per post), then every request hit: `cache-hits 302040 cache-misses 20`, 19 KB of cache.

**Limits.**

- Arguments are `int` and `bytes`. A record argument has to be passed as its fields (up to 6) or encoded (`(codec S)`, `T.enc`).
- Results are flat records. A result holding an array or a nested record is refused at load.
- The cache is per worker and per process: a restart or a deploy starts cold, and N workers warm N caches. A cache shared between workers (in the shared heap that `dbstore` already maps) would warm once.
- Large argument lists are hashed and compared on every call. A fragment whose inputs are much larger than its output gains little.

## Views: `(cached NAME F)` with a db first

```
(def author-page ((d db) id before limit) json (list-posts d (author-walk d id before limit)))
(cached author-page-cached author-page)
```

`F`'s first parameter may be a `db`; the rest are `int` or `bytes` as above, and the result is the same kind. Such a cached function is a **view**: its result is a function of its other arguments and of the keys it read. The expansion is the same ordinary definition (`(def author-page-cached ((p0 db) p1 p2 p3) json (author-page p0 p1 p2 p3))`), so tests, proofs and selection see `F` and nothing else (`app-views-are-the-functions`).

**Why a hit is exact.** Under `pure serve`, production code already logs what a handler observes of its snapshot as closed key intervals (`db_wlog`, `src/db.c`): a get is `[k, k]`, a seek or next the interval it crossed, a rank everything up to its key, a count everything. That log is what lets a raced commit be rebased instead of rerun (`dbs_rebase`), on the argument that if no commit since wrote inside those intervals, every read returns the same on the new version, so the handler computes the same. A view uses the same argument for a single function:

- a miss runs `F`, takes the intervals its reads added to the log, copies them into the entry, and stores them with the commit number of the snapshot;
- a later call with the same other arguments on a newer snapshot reads the TXN records of the commits in between (the last 1024 are in the file, found through `dbs->roff`, read under the commit lock as `dbs_rebase` reads them) and is a hit only if none of their keys falls inside the intervals. The entry then moves to the new commit, so each commit's record is read once per entry. Anything else (more than 1024 commits behind, a different file generation's record, an in-memory database with a newer commit) is a miss.

Only a call on the request's own snapshot is cached: a handler that wrote first passes a db that has no commit number, and that call simply runs `F`. A hit appends the stored intervals to the request's log, so a handler that goes on to write still conflicts, rebases or ships its read log to the primary (`pure serve --primary`) exactly as if it had made the reads. Entries used by the running request are not evicted until it ends, because its log points into them. `--reload` drops every entry, as for plain cached functions.

`tests/views.py` checks it end to end: a caching feed server (2 workers) and an uncached one get the same 600 random posts, deletes, follows, unfollows and page reads; every page must be equal (timestamps aside). With a deliberately broken check that ignores commits, it finds 100 stale pages in 300 steps.

**Measured.** Sandbox Xeon (4 vCPUs shared with the load generator), durable database, 2 workers, `bench/views.py` (16 connections, 3 s, 20 posts of 270 escape-heavy bytes), 2026-12-15. "Fragments" is main before this change: only `post-obj` and `post-li` cached.

| | `GET /users/ada/posts?limit=20` | `GET /feed?limit=20` | page, someone else posting ~85/s | page, ada posting ~85/s |
|---|---:|---:|---:|---:|
| `--cache-mb 0` | 10,057 req/s, p50 1.50 ms | 10,795 | 9,936 | 8,481 |
| fragments cached | 31,907, p50 0.50 ms | 29,823 | 32,430 | 25,482 |
| pages as views | 56,372–59,949, p50 0.23–0.25 ms | 45,012–55,802 | 43,425–64,167 | 52,039–61,073 |
| views, precise scans | 73,938, p50 0.20 ms | 66,687 | 61,587 | 48,678 |

Pure Draw (`apps/excalidraw`): a room's catch-up frame after a cursor (`xv.framed`, the elements since and their JSON frame) is a view, so every subscriber of a room at the same cursor shares one frame per worker. `bench/live/draw.py 100 40 50`: 100 subscribers, 40 puts of 50 elements, server CPU 0.37 s uncached, 0.05 s cached (wall 0.33 → 0.19 s). 300 clients joining the 2000-element room took the same time either way (about 1.2 s of server CPU): there the cost is sending 256 KB frames, not building them.

**Limits.**

- A view's precision is its read log's. A bare `db-rank` depends on every key before its argument, so code that uses one is invalidated by any write that sorts before it. The generated table scans (`T.before`, `T.after`, `T.nth`, `T.IX.before`/`after`/`nth`, `T.F.before`/`after`/`nth`, rollup `range`/`top`/`place`, `table.span`) therefore go through three helpers in `lib/table.pure`: `table.count-in d lo hi` (keys in `[lo, hi)`), `table.nth-from d p i` (the i-th key from `p` up) and `table.nth-before d q i` (the i-th key below `q`). Their Pure definitions are the same rank and nth arithmetic, so tests, proofs and the Wasm database see what they saw before. Under `pure serve` their production slots hold native copies (`src/db.c`, `dbn_*`) that compute the same values with the same `db_rank`/`db_nth` and log only the range the value depends on: a count is a difference of two ranks, so a key outside `[lo, hi)` moves both or neither; the i-th key from `p` depends on `[p, that key]`. They are never inlined, so every production call reaches the slot. A full page of 20 newest posts then depends on those 20 index entries and the cursor, nothing else. With them, someone else's posts keep ada's page valid (`bench/views.py`: `cache-stale 514 cache-carried 530`, the stale ones from ada's own posts; it was `cache-carried 0`). `tests/views.py` with the native copies and the cache against the Pure definitions without either: 0 differences in 600 steps.
- Hand-written `db-rank` in app code still logs everything below its key; use the helpers for ranges.
- Per worker, like plain cached functions: N workers compute a page N times per change.
- The health port adds `cache-stale` (entries a commit invalidated) and `cache-carried` (entries checked against newer commits and kept).

## Conditional GET: `http.etag`, `http.fresh`

```
(http.fresh inm response)   ; inm: the request's if-none-match
```

A `200` gets an `etag` header, a hash of its body (`blake3`, first 16 bytes, hex). If the request's `if-none-match` names that tag, the answer becomes `304 Not Modified` with no body and no `content-length`. The validator is the body itself, so it changes exactly when the body does, whatever the body was computed from: no `updated_at`, and no `Last-Modified` that misses a change inside the same second. The feed app's `main` applies it to every GET.

The body is still computed (a `304` saves the bytes on the wire and the client's work, not the server's). Pair it with `(cached ...)` for the server's side. A view (above) is the server's side of the same question: whether anything the body was computed from changed since.

## Next steps

- **Views done (above).** Whole handlers are not cached by their input: a request carries `now`, `entropy` and the peer, so two requests never share an input. A view names exactly the part that is a function of the database and a few arguments.
- **Precise scans: done** (the helpers above). The traced code still logs a rank as everything below it, so test selection over table pages is as coarse as before; the same copies in the traced slots would tighten it.
- **A shared cache** across workers in the shared heap.
- **HTTP cache headers** (`cache-control`, `vary`) as framework helpers next to `http.fresh`.
