# Caching

Rails apps cache in three places: fragments of views (`cache @post do ... end`), arbitrary values (`Rails.cache.fetch(key) { ... }`), and HTTP (`fresh_when`, ETags). The hard part in Rails is invalidation: a cache key built from `updated_at` misses a change that did not touch the timestamp, a `touch: true` chain is forgotten, a stale fragment is served. Pure has two pieces, and neither needs invalidating.

| Piece | Layer | What it saves |
|---|---|---|
| `(cached NAME F)` | language and runtime (`src/table.c` expands it, `src/memo.c` caches under `pure serve`) | the work: computing a fragment or a value again |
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

**What the runtime does.** Only `pure serve` caches. After compiling, it points `NAME`'s production slot at a trampoline (`src/memo.c`) that builds the key, looks it up in a per-worker hash table, and on a hit copies the stored result into the request's arena. On a miss it calls `NAME`'s own code and copies the result out of the arena. `NAME` is never inlined into its callers (`inlinable` checks it), so every production call goes through the slot. Workers are forked processes, so each has its own cache, with no locks or sharing. `--cache-mb N` bounds each worker's cache (default 64; `0` turns caching off). A CLOCK sweep evicts entries that have not been hit since the hand last passed. The health port adds `cache-hits N cache-misses N cache-evicted N cache-bytes N`.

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

## Conditional GET: `http.etag`, `http.fresh`

```
(http.fresh inm response)   ; inm: the request's if-none-match
```

A `200` gets an `etag` header, a hash of its body (`blake3`, first 16 bytes, hex). If the request's `if-none-match` names that tag, the answer becomes `304 Not Modified` with no body and no `content-length`. The validator is the body itself, so it changes exactly when the body does, whatever the body was computed from: no `updated_at`, and no `Last-Modified` that misses a change inside the same second. The feed app's `main` applies it to every GET.

The body is still computed (a `304` saves the bytes on the wire and the client's work, not the server's). Pair it with `(cached ...)` for the server's side. A tag derived from the commit sequence would skip computing the body too, but the read set of the handler is what decides whether the body changed, and that needs a cheap test of "nothing I read changed since commit N": a later piece of work (below).

## Next steps

- **Handlers cached by read set.** A `GET` handler is a pure function of the request and the keys it read. Store its response with its read set (key intervals, as `pure test --reads` records them) and the commit it ran at; on the next request, it is still valid if no commit since wrote inside those intervals. This needs the write sets of recent commits in shared memory (the TXN records already hold them) and the read log in production code (today it is only in traced code).
- **A shared cache** across workers in the shared heap.
- **HTTP cache headers** (`cache-control`, `vary`) as framework helpers next to `http.fresh`.
