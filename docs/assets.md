# Static files: serving a built front end

Status: built. Host hooks `--files NAME=DIR`, `(file-ref NAME path)` and the `out-blob` output field (`src/blob.c`, `src/host.c`); `framework/assets.pure` on top; `examples/signin.pure` serves a React-style build with them. This is gap 1 of `docs/crux-gaps.md`: Crux is a React SPA built by rspack (Shakapacker), plus a service worker, a web manifest and the files in `public/`.

## Where the line is

The JS toolchain stays as it is; Pure only serves its output. Following `docs/architecture.md`, the host knows files and bytes, and the framework knows HTTP.

| Layer | What it does |
|---|---|
| Host (`src/blob.c`) | `pure serve --files NAME=DIR` walks DIR before the workers fork, maps every regular file read-only for the life of the process (names starting with `.` skipped) and hashes it with SHA-256. Two open-addressing tables index the files by `NAME/path` and by content hash. |
| Core primitive | `(file-ref NAME path)` answers the file's blob reference (48 bytes: SHA-256, be64 offset 0, be64 length) or `""`. The reference works with every blob primitive (`blob-read`, `blob-find`, a contract's `body-blob`), and its hash is the file's ETag. Outside `pure serve` there are no directories and the answer is always `""`, so tests stay pure functions of the code (they use `blob-of` in place of a file). In SMT it is an uninterpreted function. |
| Host output | Any output record may have `(out-blob bytes)`: a reference whose slice is sent right after `out`. A file slice over 16 KB is queued by pointer into its mapping (a `Tail` behind the bytes before it on the connection) and written with `send` from the page cache, never copied into the arena or the connection's buffer; smaller slices, and blobs from the blob directory, are copied in (one `send` instead of two). Pipelined responses keep their order. |
| Framework (`framework/assets.pure`) | Content types, `nosniff`, precompressed variants, ETags and `304`, cache policy, byte ranges, `HEAD`, the service worker alias, SPA fallback, build manifests. `http.response` gained a `blob` field (the body is the blob's slice) and `http.out`/`http.dbout` an `out-blob` field, which `http.send` fills. |

A path reaches a file only by lookup in the startup index, so `../`, symlinks out of the tree added later, or files created after startup are never served. Paths are used as sent (no percent-decoding): built asset names are plain ASCII.

## The framework API

```
(assets.try req "public")                -> (hit res) | (miss): GET/HEAD of the file at the request's path
(assets.alias req "public" file cache)   -> one file at a fixed URL, e.g. /serviceworker.js from its fingerprinted pack
(assets.spa req "public" "/app")         -> index.html for page URLs under /app (a plain SPA build)
(assets.page req "/app") + (assets.shell res)  -> the same test, for an app that renders its own shell (Crux does: SEO tags, boot data)
(assets.pack dir "packs/manifest.json" "serviceworker.js")  -> "/packs/js/serviceworker-1a2b.js" (Shakapacker or Vite manifest)
(assets.entry doc "application" "js" k), (assets.entry-count ...)  -> the entry's chunks, for <script> tags
```

What a response carries:

- **Content type** by extension (JS, CSS, HTML, JSON and source maps, `webmanifest` as `application/manifest+json`, images, fonts, wasm, video, audio, PDF; anything else `application/octet-stream`), always with `x-content-type-options: nosniff`.
- **Precompressed variants.** `PATH.br` and `PATH.gz` beside `PATH` (Crux's build writes both, `config/rspack/compress.js`) are chosen by `accept-encoding`, brotli first, with `content-encoding` and `vary: accept-encoding`. A token with `q=0` is refused.
- **Compression at run time** (December 2026). A compressible file (`text/*`, JSON, JavaScript, XML, SVG, manifests, Wasm) of 1 KB to 16 MB with neither variant is compressed on its first request in each worker and kept in a `(cached ...)` table (`assets.br` or `assets.gz`, keyed by the file's reference, so a new file is a new key): Brotli quality 11 (5 past 1 MB) when the client accepts `br`, else gzip level 9. Its ETag is the file's with `-br` or `-gz`, it has `vary: accept-encoding`, and it has no byte ranges. A 91 KB SVG goes out as 39 KB; serving it raw cost a page 220 ms of Lighthouse LCP (`docs/porting.md`). Dynamic responses: `(http.compress q r)` in `framework/http.pure` (Brotli quality 3 when the request accepts `br`, else gzip level 1, when the body is 1 KB or more of a compressible type and nothing set `content-encoding`; `http.compress-at` takes a level and a quality; an ETag gets `-br` or `-gz`). Sizes and times: `docs/compression.md`, Brotli.
- **ETag**: the chosen variant's content hash (strong, different per encoding). `if-none-match` holding it gives `304` with no body.
- **Cache policy.** A fingerprinted name (a run of at least 8 lower-case hex digits after `-` or `.` and before a `.`, which is how rspack and Vite name chunks) gets `public, max-age=31536000, immutable`. HTML, JSON, the web manifest and unfingerprinted JS (the service worker) get `no-cache`, so a deploy shows on the next load and revalidation is a 304. Everything else (icons, images in `public/`) gets `public, max-age=3600`, as Crux's Rails config does.
- **Ranges** (Safari's video player needs them): one range of `bytes=a-b`, `a-` or `-n` gives `206` with `content-range` and a reference to the sub-slice (no copy); an unsatisfiable one `416`; several ranges, or an `if-range` that is not the current ETag, the whole file. Only for the identity encoding.
- **HEAD** gives the GET's head, `content-length` included, and no body (`http.render` keeps an explicit `content-length` on a bodiless response).
- **The service worker** is served from the site root (its scope) with `no-cache` and `service-worker-allowed: /`; `/manifest.json` redirects to `/site.webmanifest` as in Crux.

## Proofs and tests

`framework/assets.pure` has 15 tests (blob-backed files: negotiation, ETags, 304, ranges in every form, HEAD, SPA page detection, manifests) and three claims: `assets-immutable-only-fingerprinted` (only a fingerprinted name can be cached as immutable), `assets-identity-unless-accepted` (a client that names no encoding never gets a compressed body), and the deliberately false `wrong-assets-upper-hex-fingerprints`.

## Measurements

Sandbox Xeon (4 vCPUs), one worker, `examples/signin.pure` serving `--files public=DIR`, `build/http_load PORT PATH 16 4` on the same machine (so the load generator shares the CPUs), 2026-12-13:

| Path | req/s | p50 | p99 |
|---|---:|---:|---:|
| `/favicon.png`, 1,000 bytes (copied into the response) | 51,200–52,800 | 271–282 µs | 673–686 µs |
| `/mid-0a1b2c3d4e.bin`, 40,000 bytes (sent from the mapping) | 32,300–33,700 (1.3 GB/s) | 423–438 µs | 1.09–1.17 ms |
| `/login`, a page rendered by `framework/html.pure`, for comparison | 42,800 | 331 µs | 835 µs |

A 405 KB gzipped bundle downloads in 0.60–0.71 ms with curl. Checked by hand with curl: the gzip variant and the plain file come back byte-identical to the files on disk, a range is the right 10 bytes, and the shell lists the entry's chunks from `packs/manifest.json`.

## Not done

- Files are indexed once at startup; a deploy restarts the server (as with Rails' asset manifest). Under `--reload` (development) each worker looks at its `--files` directories again at most every 100 ms, between messages. A changed file becomes a new entry: its name points at the new content, with a new hash and ETag. The old entry keeps its mapping and can still be found by hash, so a reference already handed out reads the bytes it named. Writers should replace a file by rename, as `pure wasm` does, because a file rewritten in place changes under its mapping. Old mappings are never unmapped, which is fine for development.
- Unfingerprinted `.wasm` files are `no-cache`, like JS: a server-rendered page and its module must come from the same build, so a browser revalidates the module (a 304 when it is unchanged) instead of keeping it for an hour.
- `sendfile(2)` itself is not used: `send` from a shared read-only mapping costs one kernel copy out of the page cache, as `sendfile` would, and needs no Linux/macOS split.
- Paths are not percent-decoded.
