# AGENTS.md

Instructions for AI agents developing Pure. Agents write essentially all of the code here, so this file, `docs/PROMPTS.md` and `docs/design.md` are the onboarding.

## Current phase: rapid development

These rules come from Nat and override anything below that conflicts with them, until Nat says the phase is over.

- **No CI.** Nothing runs automatically in GitHub Actions: do not add workflows or anything else that spends Actions minutes.
- **Minimal testing.** Do not write or run tests during development, except to validate behaviour relevant to what you just wrote. Never run the full suite (`make check`, `make test` or `make prove` across all examples); run only the specific test or proof that covers your change.
- **Open a PR for all work and merge it immediately.** Resolve merge conflicts if they arise. Never ask Nat for permission to merge.

## What we are building

A programming language, toolchain and eventually a web framework (the long-term target is replacing Rails), designed from the ground up for agents rather than humans. Read `docs/PROMPTS.md` before doing anything substantial; prompt 3 is the current brief. The current implementation is the native prototype in `src/` (the `pure` binary; source files use `.pure`). It is described in `docs/design.md`.

**Two layers (Nat):** the language (`src/`, `lib/`) provides the base functionality, and the web framework (`framework/`) is a separate layer built on it. The core never speaks HTTP for serving: no request line, header, status code or route in `src/host.c`. Web features go in `framework/` as Pure, or need a generic host hook named in `docs/architecture.md`. See that file for the line and its one exception (the outgoing transport for contracts).

Optimise, in this order of concern:

1. **Correctness.** Program behaviour should be provable, fast enough to run many proofs in CI and during development.
2. **Traceability.** For any change, compute the exact set of tests (proofs, unit, integration, later browser tests) whose result could have changed, and run only those. Selection must be sound: never miss an affected test.
3. **Compile/build time.** A one-line change should rebuild only what it touches. Over 1 s for a small edit is a failure; the target is well under 1 ms per edit.
4. **Execution speed.** Ruby is the hard upper bound; aim for close to C/Rust.
5. **Build and memory size.** Small on disk and in memory.

Two conventional concessions are deliberately dropped:

- **Human ergonomics.** The surface syntax is an interchange format for agents. Do not add sugar, readability features or convenience syntax that costs any of the goals above. Documentation, not syntax, is what makes the language usable.
- **Portability.** Target only these machines, and hyper-optimise for them:
  - Production: AWS Graviton4 (Neoverse V2, Armv9.0-A), AArch64 Linux.
  - Developer: Apple M2 Pro, arm64-apple-darwin.
  - Agent sandbox: x86-64 Linux (Intel Xeon, KVM). x86-64 exists for development and testing here; ARM64 is the real target.

Avoid dependencies. Code is cheap, so implement things in-tree (hashing, solver, binary writers, eventually the database). The one deliberate exception is cryptography and TLS (Nat, 2026-12-14): unreviewed home-made crypto is the larger risk, so they come from AWS-LC behind a contract-checked boundary (`docs/foreign.md`); keep other code off that boundary. Z3 is a temporary external dependency: every claim in the repository is answered by the own solver (`src/solver.c`, `src/theory.c`); Z3 remains the fallback for queries the own solver leaves `unknown` and the `PURE_SOLVER=check` oracle. Nothing in prior literature is assumed true: question it and test it with experiments.

## Repository map

| Path | Contents |
|---|---|
| `src/pure.c` | Entry point of the native compiler/runtime in C. A unity build: it `#include`s the section files below in order, so there is one translation unit. |
| `src/base.c` | Utilities, buffers, hashing, symbol table, s-expression reader. |
| `src/os.c` | The only place Linux and macOS differ (apart from the `MAP_JIT` path in `runtime.c`/`pack.c`): epoll/kqueue, `fdatasync`/`F_FULLFSYNC`, `fallocate`, `accept4`. |
| `src/blake3.c` | In-tree BLAKE3 (`hbytes`, the 128-bit content hash); checked by `make blake3-check`. |
| `src/ast.c` | AST, types, definitions, conversion from s-expressions, Merkle hashing. |
| `src/types.c` | Local type check (int, bytes, (arr T), records, sums); codegen only uses the field indices and tags it resolves. |
| `src/codegen.c` | x86-64 and ARM64 code generators (register allocation, emission). |
| `src/wasm.c` | WebAssembly back end for browser front ends (`docs/frontend-wasm.md`): `pure wasm FILES -o OUT.wasm FN...` writes one module (no imports, MVP + bulk memory) with the same block layout and ARM64 arithmetic as natively; `pure wasm-check FILES` runs every test natively and in Wasm under node and compares results. `--step ENTRY` makes the module a browser host's program (state/in/now/step in, state/out out, state copied between messages); floats are Wasm `f64` operations plus `lib/fm.pure`, loaded for the elementary functions and decimal text, and compression is `lib/zl.pure`, loaded the same way; `--watch` rebuilds on every save (each build in a fresh child; written by rename); `--gzip` writes `OUT.gz` (in-tree deflate) for assets to serve, `--sizes` prints code bytes per prefix and the largest functions; a `(with R r ...)` keeping 3+ fields is one `memory.copy`; `src/wasm-host.js` is its JS half (no DOM). |
| `src/runtime.c` | Code region, code cache, slot tables. |
| `src/pack.c` | On-disk code cache (`$PURE_CACHE`): persisted symbol ids, code pack executed in place. |
| `src/store.c` | Definition store: atomic `put_def`, reverse deps, file loading. |
| `src/generic.c` | `(generic (T ...) FORM)` templates and their instances, named `NAME<A,...>` wherever a name goes: instantiated by text substitution into ordinary definitions before the form that names them; `(zero T)` (`docs/generics.md`). |
| `src/table.c` | `(table ...)` (fields `int`, `bytes`, `option<int>`, `option<bytes>` (indexable: none sorts first, unique indexes allow many nones); with `(check ...)` validations, `(references ...)` and `(has ...)` (checked references, cascading deletes), `(search ...)` text indexes and `(rollup ...)` maintained aggregates), `(migration ...)` (with `(batch N)`: copied N rows per transaction by `pure migrate`, resumable), `(codec S)` (stable encodings of sums: job kinds) and `(cached NAME F)`: expanded at load into ordinary definitions (record, codec, save/del keeping indexes and checks, lookups, pages, `T.valid`, claims). `docs/tables.md`, `docs/caching.md`. |
| `src/memo.c` | `(cached NAME F)` under `pure serve`: NAME's production slot goes to a per-worker cache keyed by the bytes of its int/bytes arguments, CLOCK eviction under `--cache-mb`. `docs/caching.md`. |
| `src/migrate.c` | Layout stamps and `pure migrate FILES --db DIR [--check]`: runs pending migrations, `T.valid`, one durable commit; `pure serve --db` refuses mismatched layouts. `pure load FILES --db DIR --rows FN=PATH...`: rows exported from Postgres saved through the program's row functions in batches (`docs/import.md`). |
| `src/query.c` | `pure query FILES --db DIR [--at SEQ] [EXPR...]` (`docs/query.md`): expressions over one read-only snapshot of a live store (`d`), in production code beside a running server; a console on stdin, `(def ...)` helpers, each form tried in a forked child; `--write EXPR`: an audited change (the keys it changes; `--commit --why` commits it with an audit entry, locally or through `--primary`), `--audit`. |
| `src/tests.c` | Test tracing (closure-sized) and the selection rule. |
| `src/session.c` | `pure session`: the edit loop, per-edit timing, early cutoff, full-rerun soundness check. |
| `src/solver.c` | Own SMT solver for QF_BV: SMT-LIB parsing, rewrites, bit-blasting, CDCL; serves `smt.c` in-process (`PURE_SOLVER`). |
| `src/theory.c` | Datatypes, arrays and lambdas for the own solver (`#include`d by `solver.c`): tuples, read-over-write, beta reduction, Ackermann and extensionality closure at check-sat, width reduction of order-only values. |
| `src/smt.c` | Proof bridge: emits SMT-LIB (64-bit bit-vectors, arrays, datatypes) to the own solver or Z3. |
| `src/deflate.c` | DEFLATE both ways and CRC-32 for the `inflate`, `deflate` and `crc32` primitives (`docs/compression.md`): table-driven inflate that reports corrupt/too-big/truncated, a deterministic hash-chain deflate (lazy matching, per block the cheapest of dynamic, fixed and stored), slice-by-8 CRC-32. |
| `src/float.c` | Deterministic elementary functions for `float` (`docs/float.md`): exp, log, sin, cos, tan, atan, atan2, pow from fdlibm's algorithms with IEEE operations only (no libm), Payne-Hanek reduction; the float primitives themselves are in the P table of `src/db.c`. |
| `src/db.c` | The database as a persistent value: `db` primitives (C code in the slot tables), persistent B+tree, commit/release, read-set log, SMT encoding. Design in `docs/db.md`; checked on 1M keys by `make db-check` (`tests/db-check.c`). |
| `src/dbfile.c` | The database on disk (append-only node log read in place, crash recovery), fixtures as data, `db_diff`, per-test read sets for selection; checked by `make dbfile-check` (`tests/dbfile-check.c`). |
| `src/backup.c` | `pure backup`: logical full and incremental backups, and `import` (an initial load from entries in any order) of a database directory (`--db`) or node log (frames hashed and chained, state sums), verify, restore by k-way merge and bulk load. Format and operations in `docs/backup.md`; checked on 1M keys by `make backup-check`. |
| `deploy/` | Single-node deployment: systemd units for the server, the backup timer and shipping backups to S3, `install.sh`. |
| `src/dbstore.c` | The production database behind `pure serve --db DIR`: hash-chained TXN/CKPT records in one file, group commit, checkpoints, per-segment live accounting with cleaning and hole punching, compaction, forward-replay recovery, scrub, shared heap and snapshot pins for worker processes; checked by `make dbstore-check` (`tests/dbstore-check.c`). |
| `src/dbnet.c` | The database over the network (`docs/db-server.md`; `#include`d by `host.c`): `pure db serve` (the primary: optimistic commits validated by the handler's read log, group commit, the commit lock for hot keys), `pure db replica` and `pure serve --db DIR --primary HOST:PORT` (a local copy fed by the primary's TXN records, reads local, linearizable by default), copies by snapshot, key-authenticated frames, TLS, `pure migrate`/`pure db deploy` against a live primary, clusters (`--cluster`: synchronous members, commit point, leases, elections with pre-votes). |
| `src/elf.c` | Static ARM64 Linux ELF writer for `pure build` (no libc, no relocations); lays out the Mach-O image too. |
| `src/macho.c` | ARM64 macOS Mach-O for `pure build --target macos` (the default on a Mac): load commands, in-tree SHA-256, ad-hoc code signature. |
| `src/host.c` | `pure serve`, the language's host: runs a Pure entry over byte streams and knows no protocol. Binds an input record (`in`, `now`, `entropy`, `blob`) and an output record (`used`/`out`/`close`/`need`) by field name; `--frame FN` (a Pure framer finds each message), `--trap FN`, `--config FILE` (a settings record), `--tick FN` (timed db transactions with an outbox for contract calls; `docs/jobs.md`), `--health-port N`, spooled bodies (the framer's `spool` field, `--blobs DIR`; `docs/storage.md`); epoll/kqueue loop, workers, per-call arenas, db transactions and group commit; flows that call other services through `contract`s (`docs/effects.md`). The host contract is in `docs/architecture.md`. |
| `src/reload.c` | `pure serve --reload` (`#include`d by `host.c`; `docs/reload.md`): each worker watches its files (inotify, or a stat poll) and applies a save as one incremental edit (only the changed forms parsed, changed definitions only, `put_group`, code cache, slot stores) between calls; refused saves keep the old version; the app version (`pure version FILES`), the framer's `want`, a version history shared by the workers, parked messages. |
| `src/watch.c` | `pure watch FILES`: on every save, the reload of `src/reload.c` (file events, only changed forms parsed, one `put_group`), then the tests whose trace holds a changed definition rerun and the claims that reach one re-proved in a forked child (`docs/reload.md`). |
| `src/hostlog.c` | Logs and traps for `pure serve` (`#include`d by `host.c`; `docs/logging.md`): `(log bytes)` results queued until their answer leaves, `--log FILE`, `--log-rate N`, `--log-format FN` (line, peer, µs, bytes sent), the peer address, why a call trapped (`error`). |
| `src/limit.c` | `pure serve --limit NAME=N/MS` (`#include`d by `host.c`; `docs/logging.md`): rate limits counted in a shared-memory table (CAS, no locks) from the framer's `(limit bytes)`, the verdict passed as the input's `(limited bytes)`. |
| `src/live.c` | Long-lived connections for `pure serve` (`#include`d by `host.c`; `docs/live.md`): per-connection `state`, `topics` indexed per worker, `notify` published through a shared-memory ring and per-worker pipes, `--push FN` run on woken connections. Protocol-neutral. |
| `src/foreign.c`, `src/foreign_tls.c` | The foreign boundary (`docs/foreign.md`): every crypto primitive and TLS goes through AWS-LC (fetched and pinned by `tools/aws-lc.sh`, built into `build/aws-lc/`), each call checked against the contract the prover assumes (`fx_smt_call` in `src/db.c`); `PURE_CRYPTO=vetted|own|check`; `-DPURE_OWN_CRYPTO` builds without the library. `make foreign-check`: Wycheproof on both. |
| `src/crypto.c` | The in-tree crypto, now the oracle behind `src/foreign.c` (`own_*`): SHA-2, HMAC and HKDF over SHA-256/384, AES-128/256-GCM (hardware AES), X25519, RSA/ECDSA verification, constant-time P-256 (ECDH, ES256 signing with RFC 6979), RS256 signing, PEM private keys. |
| `src/tls.c` | The in-tree TLS 1.3 client (sans-I/O engine; `PURE_CRYPTO=own`, otherwise `src/foreign_tls.c` serves the same interface over AWS-LC): handshake, records, X.509 chain and host checks against a PEM trust store. `make tls-check`. |
| `src/sign.c` | AWS SigV4 request signing (runtime-side: keys and clock never become values). |
| `src/client.c` | Outgoing HTTP(S) for contracts: endpoints, non-blocking pooled connections in the serve loop, response framing, OAuth 2 and Google service-account tokens, public endpoints (hosts from data: address policy, non-blocking DNS, pinned IPs, per-host pools), a blocking client for runtime calls. |
| `src/blob.c` | Blobs (`docs/storage.md`): content-addressed files in the blob directory (memory under test), the `blob-of`/`blob-read`/`blob-find` primitives, spooling a body as it arrives (the framer's `spool` field), and `presign` (SigV4 presigned URLs with a runtime-held key). |
| `src/cli.c` | `pure run` on a program entry (`docs/programs.md`): binds an input record (`args env stdin now entropy step state files wrote dirs removed made renamed stats ran chunk eof fetched done`) and an output record (`out err code again state read write list remove mkdir rename stat exec jobs pull fetch work`; processes run in parallel up to `jobs`, with `env`, `dir`, `timeout`; `work` is mapped by `ENTRY.work` in forked workers, results in order as `done`) by field name; `pure build` of a program writes a bundle, performs the effects a step returns, copies the typed state out of the arena between steps. |
| `src/fmt.c` | `pure fmt` (`docs/tooling.md`): one canonical layout so indentation shows nesting, checked token for token; `--parens` and the hint after every load error: lines whose indentation contradicts the parens (where a paren slipped). |
| `src/lsp.c` | `pure lsp` (`docs/tooling.md`): the language server. Names resolved from the text (exact references and rename, module-aware); diagnostics, signatures and local types from a forked child that loads the document's files; tests and claims on save. `editors/vscode/` is its VS Code client. |
| `src/debug.c` | `pure debug` (`docs/tooling.md`): replays an expression, a test or an input recorded with `PURE_RECORD=DIR` (serve and run), showing calls, bindings, branches and loop iterations, each value from compiled code. |
| `src/dap.c` | `pure dap` (`docs/tooling.md`): the Debug Adapter Protocol over `src/debug.c`'s replay, kept as a list of steps with their frames and bindings, so stepping goes both ways; breakpoints, evaluate in a frame. `editors/vscode/` registers it as the `pure` debug type. |
| `src/drivers.c` | CLI drivers (`run`, `test`, `prove`, `disasm`, `build`, `session`, `serve`); `#include`d by `pure.c`, not compiled separately. |
| `bench/` | Benchmarks: kernels in Pure, C, Ruby, Python and JS (`run.sh`), byte workloads of served requests (`bytes.sh`: JSON, HTML escaping, concatenation, HTTP), code size (`size.sh`), the 100k-definition scale driver (`gen_scale.py`, `scale.c`), and HTTP req/s vs Puma/WEBrick (`http.sh`, `http_load.c`, `hello.ru`). Results are in `docs/design.md`. `bench/db/`: the database against Postgres and MySQL on one web-app workload (results in `docs/db.md`; for a MySQL engineer, with a feature matrix, `docs/db-vs-mysql.md`). `bench/vsruby/`: Pure against Ruby and Rails 8 (boot, req/s, memory, dev loop; results in `docs/vs-ruby.md`). |
| `framework/` | The web framework, a separate layer in Pure on top of the language (`docs/architecture.md`): `http.pure` (HTTP/1.1 framing, parsing, headers, responses, forms, percent-decoding), `html.pure` (templates: sealed `html`, escaping by construction), `session.pure` (cookies, signed cookie sessions, CSRF), `mailer.pure` (mail through background jobs), `multipart.pure` (multipart forms over blobs), `storage.pure` (Active Storage: files in S3, upload jobs, direct uploads, signed links; `docs/storage.md`), `websocket.pure` (RFC 6455 handshake with SHA-1, frames), `assets.pure` (static files of a built front end: types, br/gz variants, ETags, immutable caching, ranges, SPA fallback; `docs/assets.md`), `oidc.pure` (Sign in with Google and Apple; `docs/signin.md`), `i18n.pure` (catalogs, plurals, locales, localized dates; `docs/i18n.md`), `email.pure` (HTML mail over Postmark: layout, translated markup, derived text part, unsubscribe, suppression; `docs/mail.md`) and `live.pure` (Action Cable: connection state, channels, subscriptions with cursors, `live.framer`; `docs/live.md`), `route.pure` (route patterns: `:params`, `*globs`, segments), `view.pure` (views as a flat tree of nodes: claims read fields such as `disabled`, about the whole page through a free position (`view.nth`, `view.is`); rendering to sealed `html`; accessibility checks `view.a11y`), `nav.pure` (routing between screens: links as `<a href>`, pushState, back/forward, title and heading focus on arrival; `examples/screens.pure`, `tests/nav-browser.cjs`), `form.pure` (forms on views: typed fields, validation codes, errors tied to fields, focus on the first invalid one, JSON posts; proved never to send an invalid form; `examples/signup.pure`, `tests/form-browser.cjs`), `ui.pure` and `ui.js` (browser front ends compiled to WebAssembly: events, effects, the DOM shim, server rendering by the app's first step (`ui.mount`, `ui.doc`), hot reload (`ui.mount-hot` with `pure wasm --watch` and `pure serve --reload --files`: the new module replays the page's messages); `docs/frontend-wasm.md`, `tests/ui-browser.cjs`, `tests/ui-hot.cjs`) and `framework/ops.pure` (client address behind proxies, access lines, 429s), `framework/cors.pure` (CORS), `framework/report.pure` (traps as error reports; `docs/logging.md`) and `examples/web.pure`. Apps load it with `; load: lib/bytes.pure framework/http.pure` (plus `framework/html.pure framework/session.pure` as needed). |
| `apps/crux/` | The port of Crux (`d12/crux-app`) to Pure: tables and JSON shapes generated from Crux's repository (`gen.sh`), the app (`crux.pure`), its tests, and `ROUTES.md`, the checklist of Crux's routes (`routes.py`). `apps/crux/README.md`. |
| `apps/crux/wasm/` | Crux's screens as Pure front ends compiled to WebAssembly (`docs/frontend-wasm.md`, stage 5): `climbs.pure` (the climbs list), `climb.pure` (the climb page, Mark as sent, comments), `gyms.pure` (gym search), `gym.pure` (the gym page), `serve.pure` (`cw.main`: the port's `handle` plus the server-rendered screens), `strings.py` (writes `strings.pure` and `strings.LANG.pure`, Crux's words in its 10 languages: generated, never edit), `crux.css`; `tests/crux-wasm.cjs` runs them in Chromium on the demo database. `apps/crux/wasm/README.md`. |
| `docs/tooling.md` | Developer tooling: `pure fmt`, the misplaced-paren hint, the language server, the debugger. |
| `docs/logging.md` | Logging: the `(log bytes)` field of any result the host reads, `--log FILE`, `--log-rate N`, the framework's access line (`http.access-line`), `examples/logging.pure`. |
| `docs/modules.md` | Modules: `(module P)` as a file's first form makes `.x` mean `P.x` there and keeps every definition in `P`; a text rewrite before parsing (`mod_rewrite` in `src/store.c`), so hashes and selection are unchanged. |
| `docs/float.md` | The float type: literals, primitives, determinism across machines (no libm, no fma contraction), accuracy measured against glibc, proofs. |
| `docs/db-server.md` | The database as a network server: primary, replicas, application servers on local copies, commits validated by read logs, read rules, wire protocol, measurements. |
| `docs/generics.md` | Generics: templates, instance names, `(zero T)`, how instances stay ordinary definitions, `lib/list.pure`, limits. |
| `docs/programs.md` | Command-line programs: the step entry, effects as values (files, writes, listings), state between steps, `lib/sys.pure`, `examples/wc.pure` and `tree.pure`. |
| `docs/time.md`, `docs/i18n.md` | Time (instants, calendar, strftime, ISO 8601, zones over the pinned tz database) and internationalisation (catalogs as sums of keys, templates through `html`, plural rules, locale negotiation, localized dates and numbers). |
| `tools/` | `tzgen.py`: regenerates `lib/tzdata.pure` from compiled zoneinfo and checks it against Python's zoneinfo. `foldgen.py`: regenerates `lib/folddata.pure` (search's fold) from `unaccent.rules` (Postgres) and Python's Unicode data. `railsschema.py`: typed tables, row functions and an export/load script from a Rails `db/schema.rb` (`--options`: nullable columns as `option<T>`) (`docs/import.md`). `tsshapes.py`: JSON shapes (record, default, encoder) from TypeScript interfaces (`--options`: nulls as `option<T>`; `--dec I.F`: exact decimals) (`apps/crux/README.md`). `wasmfuzz.py`: random well-typed programs run natively and in Wasm, results compared (`make wasm-fuzz`). `erb2pure.py`: ports Rails mail templates and their YAML translations to Pure over `framework/email.pure` (`docs/mail.md`). |
| `docs/payments.md`, `docs/mail.md` | Stripe (`lib/stripe.pure`, `examples/billing.pure`) and mail (`lib/postmark.pure`, `framework/email.pure`, porting templates). |
| `docs/assets.md`, `docs/signin.md` | Serving a built front end (`--files`, `file-ref`, `out-blob`, `framework/assets.pure`) and Google/Apple sign-in (`sig-verify`, `lib/jwt.pure`, `framework/oidc.pure`, `examples/signin.pure`). |
| `docs/storage.md` | File uploads and storage: blobs and spooled request bodies in the host, multipart, `framework/storage.pure`, presigned URLs, proofs, limits. |
| `docs/reload.md` | Hot reload in development and app versions: what a reload does and refuses, `pure-want-version`/`pure-version`, waiting without hanging, measurements. |
| `docs/frontend-wasm.md` | Evaluation of a front end in Pure compiled to WebAssembly (Elm architecture, JS shim): which guarantees carry over, browser support, download size against React, performance, SSR; the prototype `examples/ui.pure`. |
| `docs/live.md` | Live updates: the host's `state`/`topics`/`notify`/`--push`, WebSockets and channels in `framework/`, broadcast on commit in the feed app, measurements (`bench/live/`). |
| `docs/jobs.md` | Background jobs, schedules, mailers and config: the `--tick` and `--config` host hooks, `lib/jobs.pure` (durable queue in the db), `framework/mailer.pure` (at-most-once mail over the Gmail contract). |
| `docs/web.md` | The framework's templates, JSON, forms, cookies, signed sessions and CSRF: API, guarantees, proofs, and the two core pieces they rest on (sealed `_` fields, the `mac` primitive with `pure serve --key`). |
| `docs/architecture.md` | The divide between the language and the web framework: what belongs where, the host contract, the rules for keeping the line. Read before touching `pure serve`, `src/host.c` or `framework/`. |
| `examples/` | `.pure` programs with tests and proofs. Every file here is run by `make check`; a first line `; load: FILES` names library files to load with it. |
| `examples/app/` | `feed.pure`: a social-feed JSON API plus HTML pages (sessions, posts, follows, paginated feed; signed cookie, CSRF, templates, JSON bodies) built to dogfood Pure; run by `make check`. |
| `docs/dogfood.md` | What building the app found missing, ranked, and the Rails-parity roadmap. |
| `docs/crux-gaps.md` | What Pure lacks to host Crux (`d12/crux-app`, read-only) with the same user-facing experience: feature inventory and ranked gaps. |
| `docs/caching.md` | `(cached NAME F)` (content-keyed function caching, nothing to invalidate) and ETags (`http.fresh`): design, guarantees, measurements. |
| `docs/tables.md` | Typed tables and migrations: the form, generated definitions, key layout, claims, `pure migrate`, limits. |
| `docs/encryption.md`, `docs/import.md` | Encrypted fields (`encrypt`/`decrypt` with runtime-held keys, the `(encrypted ...)` table clause, key rotation) and importing a Postgres database (`pure load`, `lib/pgcopy.pure`, `lib/lockbox.pure`, `tools/railsschema.py`). |
| `lib/` | The standard library in Pure (`bytes`, `text` (replace, split/join on strings, padding, bases, templates, edit distance), `utf8` (code points), `math` (integer math, overflow checks, bits, primes), `random` (counter-based PRNG, shuffles), `uuid` (v4/v7), `csv`, `path` (POSIX paths, normalize, within), `glob` (wildcards, `**`), `sets` (sorted-array sets, dedupe, tallies), `binary` (fixed-width ints, varints), `regex` (linear-time regular expressions with capture groups), `qr` (QR codes: encode, SVG, text), `ics` (iCalendar feeds), `image` (image sizes, orientation, metadata stripping), `mmdb` (MaxMind DB files: IP to country/city/ASN), `svg` (SVG drawings from sealed builders: shapes, paths, text, wrapping; `examples/poster.pure`), `map` (typed generic maps `map<V>`, `imap<V>`), `pq` (persistent priority queues over a db value), `bigint` (arbitrary-precision integers), `ints`, `hash`, `codec`, `json`, `jwt` (JWS verify against a JWKS, ES256 signing), `jobs`, `blob`, `table` (encodings behind typed tables), `search` and `folddata` (accent-insensitive text search, `docs/search.md`), `decimal` (exact decimals for money: 128-bit multiply/divide, rounding modes), `xml` (tolerant XML/HTML reading: elements, attributes, text, entities, titles and meta tags; `docs/xml.md`, `examples/xlsx.pure`), `zip` (raw DEFLATE, gzip, zlib, ZIP archives read and written (ZIP64, written in pieces), with limits on output; `docs/compression.md`, `examples/ziptool.pure`), `float` (helpers over the float type: trig, rounding, Kahan sums, great-circle distance, JSON; `docs/float.md`), `fm` (the float primitives that are not one IEEE operation, in Pure: fdlibm's functions and exact decimal text, bit-identical to the C; what `pure wasm` compiles them to), `zl` (`deflate`, `inflate` and `crc32` in Pure, the same bytes and statuses as `src/deflate.c`; what `pure wasm` compiles them to), `list` (generic arrays, `option<T>`, `result<T,E>`; `docs/generics.md`), `sort` (sorting any array by key: stable permutations, binary search, unique), `sys` (command-line programs: the records `pure run` binds, HTTP requests and responses, arguments, environment, splitting lines and words; `docs/programs.md`), `log` (logfmt lines, the `log.stamp` formatter), `ip` (IPv4/IPv6, CIDR ranges), `ratelimit` (fixed-window limits in the db, proved), `sentry` and `errors` (bounded error reports delivered to Sentry by a job; `docs/logging.md`), `time` and `tz` (calendar, formatting, parsing, time zones; `docs/time.md`), `pgcopy` and `lockbox` (Postgres COPY rows and Lockbox columns for `pure load`; `docs/import.md`); `s3` and `gmail` contracts; `webhooks`, `webpush` and `fcm` for signed webhooks (sending, and receiving HMAC-MD5/SHA1-signed ones such as Patreon's) and push notifications; `stripe` (`docs/payments.md`), `postmark` (`docs/mail.md`) `cloudflare` (Images uploads and signed URLs, Stream uploads, status and signed webhooks, Browser Rendering PDFs; one contract) and `turnstile` (Cloudflare Turnstile bot checks, the secret sent by `--sign NAME=form:secret:ENV`)), with tests and proofs; run by `make check` too. Several files load into one store: `pure test lib/bytes.pure my.pure`. `lib/tzdata.pure` is generated by `tools/tzgen.py` from a tzdata release and `lib/folddata.pure` by `tools/foldgen.py`: never edit them by hand. |
| `docs/PROMPTS.md` | Nat's prompts, verbatim. The source of truth for goals. |
| `docs/macos.md` | Building and running on Apple silicon: what was ported, how it was checked without a Mac, the steps to confirm on the M2. |
| `docs/foreign.md` | Vetted crypto behind a foreign boundary: why AWS-LC, the build, contracts and how the prover models them, determinism, TLS policy, Wycheproof results, sizes and speeds. |
| `docs/effects.md` | Outgoing calls: contracts, molds, flow handlers, how tests, selection and proofs cover external services. |
| `docs/design.md` | Language reference, guarantees, measurements, known limits and the roadmap. |
| `docs/fuzz.md` | Sanitizers and the in-tree fuzzer (`tests/fuzz.c`): targets, the hash-fixup boundary, findings. |
| `docs/verify.md` | Whether the C implementation can be proved free of memory bugs (CBMC with SAT or Z3): what was proved, the limits, a costed plan. Harnesses on the shipped code in `tests/verify/` (`make verify`, needs `apt-get install cbmc`); first-round copies in `research/verify/`. |
| `docs/rust.md` | Why the implementation stays in C rather than Rust: measured port of the SAT core, memory-bug history, what would change the decision. |
| `research/reports/` | Two research reports on precise test selection that led to this design. |
| `research/notes/` | Sourced notes behind the reports. |
| `research/python-prototype/` | The earlier Python prototype and experiments, plus `postgres/` hermeticity experiments. Frozen reference material; do not extend it. |
| `build/` | Build output (git-ignored). |

## Build, test, prove

```bash
make            # build/pure (the first build fetches and builds AWS-LC: needs cmake, docs/foreign.md)
build/pure fmt FILES      # canonical layout; --check, --parens (docs/tooling.md)
make test       # run tests in every examples/*.pure
make prove      # run proofs; own solver, z3 on PATH only as a fallback for unknowns
make check      # test + prove over every example (not during rapid development)
make arm64      # static ARM64 build at build/pure-a64 (needs gcc-aarch64-linux-gnu)
make wasm-check # every example's tests natively and as WebAssembly under node, results compared (needs node)
make wasm-fuzz  # random programs natively and as WebAssembly, results compared (tools/wasmfuzz.py; SEED=N)
make macos      # cross-compile and link for Apple silicon at build/pure-macos (needs zig; cannot run here)
make blake3-check  # BLAKE3 against the official test vectors
make tls-check     # crypto/TLS/SigV4 vectors on AWS-LC, in-tree and check modes, then TLS interop against OpenSSL (tests/tls-interop.sh)
make foreign-check # Wycheproof vectors on AWS-LC and the in-tree oracle (docs/foreign.md)
tests/billing.sh   # examples/billing.pure live: Stripe Checkout, idempotent retry, verified webhooks, events once, Postmark mail against stand-ins (python3 only)
tests/push.sh      # examples/notify.pure live: webhooks, Web Push, FCM and the address policy against stand-ins (needs cryptography)
tests/services.sh  # examples/receipts.pure and backup ship/fetch live against HTTPS stand-ins for S3, Gmail, OAuth, IMDS (needs botocore)
make db-check      # src/db.c on 1M keys against a reference, with timings
make dbfile-check  # src/dbfile.c: durable commits, reopen in place, crash recovery, diff
make dbstore-check # src/dbstore.c: kill -9 crash recovery, torn/corrupt copies, concurrent workers
make backup-check  # src/backup.c: export -> restore round trips on 1M keys, damage refused
make verify        # CBMC memory-safety proofs of the shipped C (tests/verify/, docs/verify.md)
make asan          # build/pure-asan: ASan + UBSan, for the tests you touch in parsers, recovery, allocator, arenas
make fuzz          # coverage-guided fuzzing under ASan: the host with the framework's HTTP framer, node log, dbstore, backup restore (docs/fuzz.md)
```

`make prove` treats claims named `wrong-*` as deliberate counterexamples that must be refuted; every other claim must be proved.

Sandbox setup, if missing: `pip install z3-solver` puts `z3` on PATH (for array/datatype proofs and `PURE_SOLVER=check`, which cross-checks every query against Z3). For ARM64 under emulation: `apt-get install qemu-user gcc-aarch64-linux-gnu`, then `make arm64 && qemu-aarch64 build/pure-a64 test examples/basics.pure`. On macOS (arm64 only) plain `make` builds natively with clang; `sh tests/macos-smoke.sh` is the one-shot confirmation (`docs/macos.md`). From the sandbox, `make macos` checks that the port still compiles and links (zig: download a release tarball from ziglang.org, e.g. 0.14.1, and put `zig` on PATH).

## Invariants that must hold

The guarantees depend on these. A change that weakens one must say so explicitly, in the PR and in `docs/design.md`.

- **Tests are pure functions of the code they execute.** No globals, I/O, load-time code or dynamic dispatch. Calls resolve statically by name. Anything that breaks this breaks exact test selection.
- **Every program terminates.** No recursion; loops have explicit bounds.
- **Total, hardware-defined semantics.** Arithmetic is ARM64's: wrapping 64-bit, `x/0 = 0`, `x%0 = x`, `MIN/-1 = MIN`, shift amounts mod 64. Every primitive is defined on every input, and the SMT encoding must match the generated machine code exactly.
- **Codegen of a definition depends only on its own body**, except that production code inlines small callees: then it depends on its body and the inlined bodies, all named in its `code_key`, and an edit marks the inlining callers for rebuild (`reinline`/`prod_sync`, see `docs/design.md`, Inlining). Traced code (what tests run) never inlines. Calls go through the slot table, so an edit recompiles one definition in the edit loop and relinking is one pointer store.
- **Content addressing.** Definitions are identified by Merkle hash; code and proofs are cached under it.
- **Edits are atomic.** A rejected edit leaves the definition store untouched and well-formed.
- **Selection is sound.** Any optimisation to test selection (e.g. proof-driven early cutoff) must be checked against a full rerun before it is trusted.

## Working rules

- **Measure, don't assert.** Claims about speed, size or compile time come with numbers, the command that produced them, and the machine (sandbox Xeon, qemu ARM64, M2, Graviton). Benchmarks compare against C (-O0/-O2), Ruby (with and without YJIT), Python and Node where relevant.
- **Test both back ends.** A codegen change should be checked on the tests it affects, on x86-64 and, when the toolchain is available, on ARM64 under qemu.
- **Keep docs current.** When a roadmap item lands or a measurement changes, update `docs/design.md` in the same change. When Nat gives a new brief, append it verbatim to `docs/PROMPTS.md`.
- **Add an example for each new feature,** with tests and, where the feature is in the provable fragment, proofs. Put deliberately false claims under a `wrong-` name.
- **Code style:** the C is dense and comment-light by design; match the existing style. Comments explain why something guarantees a property, not what the line does.
- **Git:** small, focused commits. Do not commit build output, `__pycache__`, or binaries.
