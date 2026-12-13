# Pure against Ruby: headline numbers

Measured 2026-12-13 on the agent sandbox (Intel Xeon @ 2.1 GHz, 4 vCPUs, KVM, x86-64 Linux, 15 GB). Ruby 3.3.6 built with `--enable-yjit`; Rails 8.1.4.1 with YJIT on (its default), Puma 8.2, SQLite, bootsnap, production mode with `RAILS_LOG_LEVEL=warn`. The two apps serve the same endpoint: `GET /users/ID` reads one row of a 10,000-row users table and answers `{"id":..,"name":..,"email":..,"created":..}`; `GET /` answers `Hello, world!`. Pure: `bench/vsruby/app.pure` on `pure serve --db` (a typed table). Rails: `bench/vsruby/rails` (one model, one `ActionController::API` controller, one test file) on top of `rails new --minimal`.

## Headline

| | Pure | Ruby | Pure's lead |
|---|---:|---:|---:|
| Boot: start the server to its first 200 on the JSON endpoint | **10 ms** (32 ms with no code cache) | Rails **0.89 s**; bare Rack on Puma 0.20 s | **88×** |
| CPU kernels (5 loops: arithmetic, division, calls, branches, strings) | 3–278 ms | YJIT 0.25–6.8 s; CRuby 2.1–6.5 s | **1.2–92× YJIT** (median 23×); **11–635× CRuby** |
| JSON endpoint with a db read, 4 workers: req/s, p99 | **193,000/s, 0.35 ms** | Rails 7,100/s, 6.8 ms | **27×**, p99 19× lower |
| Hello world, 4 workers: req/s, p99 | **252,000/s, 0.29 ms** | Rails 11,100/s, 5.0 ms | **23×** |
| Memory per worker under load (RSS) | **6.9 MB** | Rails 94–98 MB | **14×** |
| Memory of the whole 4-worker server under load (PSS, shared pages split) | **6.0 MB** | Rails 351 MB | **58×** |
| Run the tests an edit affects | **0.08 ms** in the edit loop (2 of 68 tests, picked exactly); 8 ms for a fresh `pure test` of all 68 | Rails 0.65 s for the one test file (2 tests; 0.07 s of it running them) | **~8,000×**; 80× as a fresh process |
| Save a file to the change being live (dev server) | **1.2 ms** asking for the latest version; 20 ms for a plain request (20 ms poll) | Rails 9.2 ms | **7.5×**; Rails 2× faster on a plain request |
| What you deploy | one 0.66 MB static-libc binary | Ruby + gems: 323 MB | ~500× |

Takeaways:

- **Throughput and latency:** on the same 4 cores, one realistic JSON-from-the-database endpoint serves 27× Rails' requests with a p99 under half a millisecond; one Pure worker (55,500 req/s) outserves four Rails workers seven times over.
- **Memory:** a Pure worker is 7 MB, against Rails' 95 MB; a whole 4-worker Pure server fits in what one Rails worker's heap grows by under load.
- **Startup and feedback:** a Pure server is answering in 10 ms and an edit's affected tests rerun in under 0.1 ms; Rails needs 0.9 s to boot and 0.65 s to run a single test file, almost all of it loading the framework.
- **Compute:** compiled Pure is within 1.1× of gcc -O2 on these kernels, so it beats YJIT by 1.2× (64-bit division dominates both) to 92× (calls, which Pure inlines); against CRuby it is 11–635×.

## Details

**Boot** (`python3 bench/vsruby/boot.py PORT /users/42 CMD...`: exec, then a request every 1 ms until a 200; median of 5). Pure 10.1 ms with 1 worker and 19.6 ms with 4 (database opened, 341 definitions loaded from the on-disk code cache); with `PURE_CACHE=off` (compile everything) 31.7 ms. Rails 8.1 in production (eager loading) via `bin/rails server`: 891 ms with bootsnap's cache warm, 1,317 ms without bootsnap (`rails new --minimal` leaves it out). A bare Rack hello world on Puma, no framework: 200 ms.

**Kernels** (`bench/run.sh /opt/ruby-3.3.6-yjit/bin/ruby`, in-process kernel time, best of 3, Ruby warmed 40 calls; kernels described in `docs/design.md`, Benchmarks). Pure against YJIT: nested 22.8×, primes 1.15×, chain 92×, collatz 4.2×, strings 24× (Ruby's `upcase` and `count` are C built-ins there).

| kernel | Pure | C -O2 | Ruby | Ruby YJIT | Node |
|---|---:|---:|---:|---:|---:|
| nested 10000 | 36.6 | 39.5 | 4,247 | 834 | 96.0 |
| primes 1000000 | 217.3 | 213.8 | 2,317 | 251 | 134.7 |
| chain 10000000 | 3.3 | 3.2 | 2,093 | 303 | 23.4 |
| collatz 1000000 | 240.3 | 215.1 | 6,280 | 1,014 | 1,454 |
| strings 100000000 | 279.0 | 287.0 | 6,522 | 6,754 | 505.1 |

**HTTP and memory** (`bench/vsruby/load.sh NAME PORT "/ /users/4242" CMD...`: `bench/http_load.c`, 16 keep-alive connections, one request in flight each, 2 s warm-up then 5 s; memory by `bench/vsruby/rss.sh`, 3 s into the load). Rails workers are `puma -C config/puma.rb -w N --preload` with Rails' default 3 threads.

| server | `/` req/s | p50 / p99 | `/users/ID` req/s | p50 / p99 | memory idle | memory under load |
|---|---:|---:|---:|---:|---:|---:|
| Pure, 1 worker | 68,500–69,300 | 0.21 / 0.46 ms | 55,500–57,200 | 0.26 / 0.55–0.59 ms | 6.7 MB | 6.9 MB |
| Pure, 4 workers | 251,800 | 0.05 / 0.29 ms | 192,900 | 0.06 / 0.35 ms | 5.7 MB PSS (6.8 MB RSS each) | 6.0 MB PSS (6.9 MB each) |
| Rails, 1 worker | 957 | 16.5 / 23.9 ms | 807 | 19.5 / 26.7 ms | 104 MB PSS (85 MB worker) | 123 MB PSS (94 MB worker) |
| Rails, 4 workers | 11,100 | 1.2 / 5.0 ms | 7,100 | 2.0 / 6.8 ms | 118 MB PSS (85 MB each) | 351 MB PSS (98 MB each) |
| Rack hello world on Puma, 1 process × 5 threads (YJIT) | 12,000 | 1.1 / 3.5 ms | | | 31 MB | 41 MB |

One Rails worker serves 1,450 req/s to a single connection (0.64 ms each) and about 850 req/s from 2 connections up: its three threads share one GVL, so 16 connections queue. Four workers do better than 4× one because each sees a quarter of the connections. Pure's worker is single-threaded and event-driven, so its latency stays flat.

**Dev loop.** Save to live (`python3 bench/reload.py PORT / FILE '"Hello, world!"'`, 30 saves by rename): Pure `pure serve --reload` with `pure-want-version: latest` on the request, median 1.2 ms (p90 1.8); Pure with plain requests until the new text appears, 20.4 ms (the reload poll is every 20 ms); Rails development server, median 9.2 ms (p90 12.7), since Rails checks file mtimes on every request. Affected tests: `pure session` on the app with three edits reran 2 of 68 tests per edit, 79 µs median for the whole edit (parse, hash, compile, patch, select, run), with each edit checked against a full rerun; a fresh `pure test` process over all 68 tests takes 8 ms (35 ms with no code cache). Rails: `bin/rails test test/controllers/users_controller_test.rb` takes 650 ms with bootsnap (1,100 ms without), of which the two tests take 70–80 ms; Rails has no selection, so the developer picks the file.

## Caveats

- One noisy 4-vCPU VM; the load generator shares the machine with the server, so every req/s figure is a floor and 4-worker rows compete with the generator's threads. Repeated runs agreed within 3%, except one early 1-worker Pure run taken while Ruby was compiling (94,000 req/s on `/`, not used). Nothing here is from Graviton or the M2.
- Both endpoints read the same row every time, so both databases answer from memory (SQLite's page cache, Pure's mapped file). Rails does more per request (its middleware stack, Active Record, parameter parsing, a request id); that cost is what Rails is, not an unfair handicap, but Rails' per-request info log was turned down to warn.
- Rails at 16 connections is measured past its thread count; with one connection one worker is 1.45k req/s, not 0.8k. Rails 8's default of 3 threads is kept as shipped.
- The apps are tiny. Rails' boot and test start grow with the app (more code to load); Pure's grow too, but its code cache and incremental compile keep the per-edit cost proportional to the edit (`docs/design.md`: 0.21 ms per edit at 100,000 definitions).
- Pure's plain-request reload is slower than Rails' (20 ms against 9 ms) because the host polls; asking for `latest` is how a client gets the 1.2 ms.
- The deploy size compares Pure's whole toolchain binary with a Ruby install plus Rails and its gems (`du -sh` of the prefix), not counting the system libc either needs.

Reproduce: build YJIT Ruby (see `bench/README.md`), `gem install rails puma sqlite3 bootsnap`, `bench/vsruby/setup-rails.sh`, then the commands above. Pure serve command line: first lines of `bench/vsruby/app.pure`.
