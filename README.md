# Pure

Pure is a programming language, toolchain and web framework designed for agents rather than humans. Agents write almost all of its code, so it optimises for what an agent needs from a language. Its priorities, in order:

1. **Correctness.** Program behaviour can be proved, fast enough to prove claims on every edit.
2. **Traceability.** For any change, Pure knows exactly which tests could have changed their result, and runs only those. That selection is sound: it never skips an affected test.
3. **Build time.** A one-line edit recompiles only the definition it touches, in microseconds.
4. **Speed.** As close to C as possible. Today Pure is within 1.1× of `gcc -O2` on four of five CPU kernels.
5. **Size.** The binary, the deploy and each running process are small.

Two usual goals are dropped on purpose. The syntax is an interchange format for agents, not something tuned for human reading or writing, so there is no sugar: one spelling per construct. And Pure targets only the machines it runs on: AArch64 Linux in production (AWS Graviton4), Apple M2 for development, and x86-64 Linux for the agent sandbox.

This README describes what exists today. [`docs/design.md`](docs/design.md) is the full reference. [`docs/PROMPTS.md`](docs/PROMPTS.md) holds the brief, verbatim. [`AGENTS.md`](AGENTS.md) explains how to work in this repository.

## Why not Rust?

Rust is becoming the default answer to "which language should agents write?", and for good reasons: a strict compiler catches a class of mistakes before anything runs, and it is as fast as C. Pure starts from the same observation and goes further. An agent's loop is *edit, check, repeat*, thousands of times a day, and the language decides how much each turn of that loop can tell the agent and how long it takes. Rust's checks stop at memory and types. Pure's checks reach the program's behaviour, and every one of them is fast enough to run on every edit.

What Pure gives an agent that Rust does not:

- **Proofs, not only types.** A `(prove ...)` claim is checked for *every* input by an SMT solver, on save, usually in milliseconds: "every request gets a 200 or a 404", "no S3 answer makes this endpoint return 500", "a mail that may have gone out is never sent again", "the Add button is disabled while a save is in flight". A false claim comes back with a counterexample the agent can turn into a test. In Rust this needs an external verifier (Kani, Prusti, Creusot) and annotations, and few projects run one.
- **Sound test selection.** Every test is a pure function of the definitions it executes, so after an edit Pure reruns exactly the tests whose result could have changed, and never skips one. `cargo test` rebuilds the crate and reruns whatever the agent names.
- **Recorded results.** Test and proof results are cached under the content hash of the code they ran, so a result that cannot have changed is never recomputed, across runs and machines.
- **An edit costs microseconds.** A one-line edit at 106,000 definitions parses, hashes, compiles, patches the running code and reruns the affected tests in about 13 µs. A Rust incremental rebuild is measured in seconds.
- **No hidden state in handlers.** A request handler is a function `(db, request) -> (db', response)`: no globals, no I/O, no clock or randomness except as inputs. Tests need no mocks, no fixtures that leak between tests, and no test database to reset.
- **The database is a value.** Tests start from a seed function or fixture, proofs quantify over every possible database, and old versions stay readable. Rust apps talk to Postgres over a socket, where none of that holds.
- **Every call outside is a contract.** There is no I/O primitive. An outgoing call is a declared contract whose outcome sum must include `nonconforming`, so proofs cover every possible response, and the crypto library (AWS-LC) is checked against its contract on every call.
- **Everything terminates and every operation is defined.** No recursion, bounded loops, wrapping arithmetic, `x/0 = 0`. A Pure program cannot hang, panic on overflow, or hit undefined behaviour, so "it type-checks" and "it runs to an answer" are the same thing. Rust can still loop forever, panic, or deadlock.
- **One spelling per construct.** The syntax is s-expressions with no sugar, macros or traits to resolve, so what an agent writes is what runs, and a generated edit is easy to check.

What Rust has that Pure does not: a decade of production use, a large ecosystem of crates, recursion and general-purpose data structures, threads, and a stable language. **Pure has no production deployment yet**, has not been timed on its production hardware (Graviton), and changes weekly. See [Limits](#limits).

### Languages: Pure, C, Rust, Python

| | Pure | C | Rust | Python |
|---|---|---|---|---|
| Who writes it | agents | people | people | people |
| Speed, CPU kernels (sandbox Xeon) | within 1.1× of `gcc -O2` on 4 of 5 kernels | 1× (`gcc -O2`) | ≈ C (not measured on these kernels; safe Rust +10% in the SAT core of [`docs/rust.md`](docs/rust.md)) | 7–125× slower than Pure on the same kernels |
| Rebuild after a one-line edit | ~13 µs at 106,000 definitions, code patched live | seconds (make) | seconds (incremental cargo) | none (interpreted) |
| Which tests rerun after an edit | exactly the affected ones, checked sound | the ones you name | the ones you name | the ones you name |
| Test results reused across runs | yes, keyed by code hash | no | no | no (pytest caches only failures) |
| Proofs of behaviour for every input | built in, on save (own SMT solver) | external (CBMC, Frama-C) | external (Kani, Prusti, Creusot) | no |
| Memory safety | yes (no pointers; bounds-checked, total primitives) | no | yes, outside `unsafe` | yes |
| Undefined behaviour, panics, overflow traps | none: every operation is total | many | panics; UB in `unsafe` | exceptions |
| Termination | guaranteed (no recursion, bounded loops) | no | no | no |
| Hidden I/O and globals in functions | impossible | possible | possible | possible |
| Static binary size | 848 B for a numeric kernel (ARM64, no libc) | ~1 KB with `-nostdlib`; 530 KB static glibc | ~400 KB with std | needs an interpreter |
| Ecosystem and production use | none yet | vast | large | vast |

Pure, C and Python kernel numbers are from [`docs/design.md`](docs/design.md) (Benchmarks); Rust's from [`docs/rust.md`](docs/rust.md). The Rust and C rebuild times are typical figures, not measured here.

### Web backend: Pure vs Rails vs Axum vs Express

| | Pure (`pure serve` + `framework/`) | Rails 8 | Axum (Rust) | Express (Node) |
|---|---|---|---|---|
| JSON endpoint with a database read, 4 workers (sandbox) | 193,000 req/s, p99 0.35 ms | 7,100 req/s, p99 6.8 ms (YJIT) | not measured here | not measured here |
| Memory per worker under load | 6.9 MB | 94–98 MB | not measured (typically a few MB) | not measured (tens of MB) |
| Boot to first response | 10 ms | 0.89 s | not measured (milliseconds) | not measured (~100 ms) |
| Save to live in development | 1.2 ms (hot reload, one atomic edit) | 9.2 ms (reload on request) | full rebuild and restart | restart (nodemon) |
| Rerun the tests an edit affects | 0.08 ms, 2 of 68 tests, chosen soundly | 0.65 s for one file, chosen by hand | rebuild + `cargo test` | `jest --watch`: by import graph, not sound |
| Proofs about handlers over every request | yes ("never 500", "only GETs are public") | no | no | no |
| Database | built in, a persistent value: snapshots, serializable writes, proofs | Postgres/MySQL via Active Record | external (sqlx, Diesel) | external |
| Outgoing calls | declared contracts; every response mold-checked, tested as values | any library, mocked in tests | any crate | any package |
| HTML escaping | by construction (sealed `html`, no raw strings) | by default, `html_safe` escape hatch | template crate dependent | template engine dependent |
| Jobs, mail, uploads, live updates, i18n, sign-in | in the framework, in Pure | yes, mature | assembled from crates | assembled from packages |
| Production use, ecosystem | none yet | huge | growing | huge |

Pure and Rails figures are measured on the same machine in [`docs/vs-ruby.md`](docs/vs-ruby.md). Axum and Express were not benchmarked here; their entries are typical published figures, not measurements.

### Web frontend: Pure (Wasm) vs React vs Vue vs Angular

| | Pure (`pure wasm` + `framework/ui.pure`) | React 19 | Vue 3 | Angular |
|---|---|---|---|---|
| Todo app download, gzipped | 10.3 KB (7.2 KB module + 3.1 KB shim) | 69.1 KB (measured, React 19.3) | ~25–35 KB (estimate) | ~50–70 KB (estimate) |
| Testing a button press | an ordinary test, microseconds, no browser | Testing Library in jsdom, or a browser | Vue Test Utils in jsdom, or a browser | TestBed in a browser (Karma) or jsdom |
| Which UI tests rerun after an edit | the affected ones (1 of 71 for an edit to the event decoder) | Jest/Vitest: by import graph, not sound | Vitest: by import graph | by file |
| Proofs about the page after any event | yes ("at most one save in flight", "the button is disabled while saving") | no | no | no |
| Server rendering | the same code compiled natively, same bytes, nothing to hydrate | hydration, mismatches possible | hydration, mismatches possible | hydration |
| One event (step + patch) | 0.11–0.13 ms (Chromium) | not measured here | not measured here | not measured here |
| Type safety from server to page | one language, same records and `html` type on both sides | TypeScript, types generated from the API | TypeScript | TypeScript |
| Ecosystem, components, devtools | small framework, no third-party components | vast | large | large |

Pure and React figures are measured in [`docs/frontend-wasm.md`](docs/frontend-wasm.md) (Chromium 158, esbuild 0.28). Vue and Angular sizes are estimates from published bundle sizes, not measured here. Size on a very large app is still unmeasured for Pure.

## Contents

- [Why not Rust?](#why-not-rust)
- [Quick start](#quick-start)
- [The language in one screen](#the-language-in-one-screen)
- [How the guarantees are bought](#how-the-guarantees-are-bought)
- [Tests](#tests)
- [Test selection](#test-selection)
- [Proofs](#proofs)
- [Backend: the host and the web framework](#backend-the-host-and-the-web-framework)
- [Network requests: contracts and flows](#network-requests-contracts-and-flows)
- [The database](#the-database)
- [Frontend: Pure compiled to WebAssembly](#frontend-pure-compiled-to-webassembly)
- [Numbers](#numbers)
- [Limits](#limits)
- [Repository map](#repository-map)

## Quick start

You need a C compiler and cmake. The first `make` fetches AWS-LC, a pinned and hash-checked crypto library, and builds it, which takes about 35 s. `z3` is optional: Pure has its own solver, and Z3 is only a fallback (`pip install z3-solver`).

```bash
make                                              # build/pure
build/pure test  examples/basics.pure             # run the tests, recording which definitions each one executed
build/pure prove examples/basics.pure             # prove the claims
build/pure run   examples/basics.pure count-primes 200000
build/pure session examples/basics.pure examples/basics.edits   # the edit loop: apply edits one at a time, rerun only what they affect
```

Output on the sandbox:

```
$ build/pure test examples/basics.pure
8 tests, 0 failed; compile 0.138 ms, run 0.087 ms, mean 2.6 definitions executed per test; ...

$ build/pure prove examples/basics.pure
penalty-bounded              proved  (2.2 ms)
points-rewrite               proved  (0.3 ms)
wrong-claim                  REFUTED ((a0 #x7fffffffffffffff)) (1.4 ms)
```

`wrong-claim` says `x + 1 > x` for every 64-bit integer. Arithmetic wraps, so it is false, and the prover gives the counterexample `x = 2^63 - 1`. By convention, claims named `wrong-*` are deliberately false and must be refuted.

## The language in one screen

A program is a set of definitions. Each is an s-expression, and each is stored and identified by a content hash.

```lisp
(def clamp (x lo hi) (max lo (min x hi)))                 ; params default to int
(def penalty (attempts) (clamp (* (- attempts 1) 10) 0 50))
(def sum-to (n) (for i 0 n acc 0 (+ acc i)))              ; loops always have explicit bounds
(def grade (score) bytes (if (>= score 90) "A" (if (>= score 80) "B" "C")))

(rec item (name bytes) (qty int) (cents int))             ; a record type
(def line-total ((it item)) (* (. item qty it) (. item cents it)))  ; typed params; (. R field e) reads a field

(test penalty-cap (== (penalty 9) 50))                    ; passes if the expression is nonzero
(prove penalty-bounded (a)                                ; holds for EVERY 64-bit a
  (and (>= (penalty a) 0) (<= (penalty a) 50)))
```

What the language has:

- **Types:** `int` (64-bit), `bytes`, arrays `(arr T)`, records `rec`, sum types `sum` with exhaustive `case`, the database `db`, and generic templates `(generic (T) ...)` ([`docs/generics.md`](docs/generics.md)).
- **No recursion, and every loop is bounded** (`for`, `while` with an upper bound), so every program terminates.
- **No I/O, globals or dynamic dispatch.** Calls resolve statically by name. Effects are returned as values and carried out by the runtime (below).
- **Total, hardware-defined semantics.** Arithmetic follows ARM64: it wraps at 64 bits, `x/0 = 0`, `x%0 = x`, and shift amounts are taken mod 64. Array reads take an explicit default for out-of-range indices. Every primitive is defined on every input, and the solver's encoding matches the machine code exactly.
- **No garbage collector.** Every top-level call (a test, a request, a step) gets a fresh bump arena. Values are immutable blocks, and nothing but the result outlives the call. A loop that owns its accumulator updates it in place.

The standard library ([`lib/`](lib/)) is written in Pure, with tests and proofs. It has 41 files: bytes, text, UTF-8, integer math, sorting, regular expressions (linear time), JSON, CSV, time and time zones, decimals, big integers, maps, priority queues, UUIDs, paths, globs and more. Command-line programs are first-class too ([`docs/programs.md`](docs/programs.md)): a program returns the file reads, writes and exit code it wants as values, so its tests need no file system.

## How the guarantees are bought

The rest of this README follows from a few design decisions.

| Decision | What it buys |
|---|---|
| A test is a pure function of the code it executes: no globals, I/O or load-time code, and calls resolved by name | A test's result can only change if a definition it executed changed. That is the whole basis of test selection. |
| Definitions are content-addressed (BLAKE3 Merkle hashes over a definition and its callees) | Code, test results and proof verdicts are cached by hash and are never stale. |
| Every call goes through a slot table at a fixed address | An edit recompiles one definition, and relinking is one pointer store. |
| Code generation of a definition depends only on its own body | The edit loop never rebuilds a caller. (Production code inlines small callees. Their bodies are part of its cache key, and it is rebuilt before production code next runs.) |
| No recursion, bounded loops, total primitives | Every program terminates, and every claim is about a well-defined function the solver can model. |
| Edits are atomic | A rejected edit (a type error, recursion, an arity mismatch, an unhandled sum variant) leaves the store untouched and well-formed. |

## Tests

A test is a named closed expression that passes when it evaluates to nonzero:

```lisp
(test points-flash (== (send-points 3 1) 450))
```

Because a test cannot reach a clock, a file, a socket or a global, a test that "touches the database" or "calls S3" is still a pure computation:

- **The database is a value.** A test builds its starting state with code, `(handle (seed) req)`, or loads a fixture file ([The database](#the-database)).
- **External services are contracts.** A test feeds the outcome straight to the handler as a value, for example "S3 throttled us on attempt 1". There are no mocks ([Network requests](#network-requests-contracts-and-flows)).
- **HTTP handlers are functions** from `http.request` to `http.response`, so integration tests call them directly on request values. They run exactly the code a live request runs.
- **The clock and randomness are inputs** (`now`, `entropy` fields that the host fills in), so a test passes literal values.
- **A front end's "type, then press Add"** is a fold of events through `update`, checked on the resulting model and view, with no browser ([Frontend](#frontend-pure-compiled-to-webassembly)).

When tests run, they run **traced** code. Each function entry does one extra byte store (`mov byte [TRACE+sym], 1`), and the runner records the set of definitions each test executed. That set is the test's trace. Records and sum types are marked as well, so a layout change selects the tests that built or read that type. The runner clears and scans only the test's static call closure, not the whole table, so tracing costs O(closure). Traced code never inlines; production code, compiled separately from the same definitions, does.

## Test selection

**The rule:** a test reruns if and only if some definition in its trace has a different hash, or no longer exists. That is sound because a test's result is a function of exactly the code it executed (`stale()` and `run_test()` in [`src/tests.c`](src/tests.c)).

Where it applies:

- **`pure session FILES EDITS`** is the edit loop. It applies one top-level form at a time and prints, per edit, the microseconds spent parsing, hashing, compiling, patching, selecting and running. Unless `--no-check` is given, it then reruns *every* test from scratch and checks two things: each result matches, and each executed definition is in the recorded trace. Every optimisation of selection is trusted only after passing this check. On a generated 106,000-definition program with 6,000 tests, 200 random edits reran 62 tests where full reruns would have run 1,200,000, and selection was sound on all 200.
- **Recorded results.** `$PURE_CACHE/tests` stores each test's result and trace under the Merkle hash of the test's closure. So a fresh `pure test` process reruns only the tests whose code changed since any earlier run.
- **`pure watch FILES`** reruns the affected tests on every save and re-proves the affected claims in a forked child, so tests answer in milliseconds while proofs catch up ([`docs/reload.md`](docs/reload.md)).
- **Proof-driven early cutoff.** After an edit to `f`, the session may ask the solver whether the new `f` equals the old one on every input. If it does, none of the selected tests reruns, and their traces take in the new body's closure. A cost model decides whether to try a proof at all: it tries one only when the proof is predicted to finish before the reruns would. The proof also runs on a second thread while the tests rerun, and whichever finishes first decides.
- **Database read sets.** When a test reads a fixture database, each `db-*` primitive logs the key intervals it observed (`pure test --reads` prints them). When the fixture changes, a test reruns only if its read set meets the diff between the old and new data. The diff costs what changed: 10 changed keys out of 1M take 604 steps.
- **Contracts fall along seams.** Flow tests feed outcomes, and mold tests feed raw responses. So an edit to a service's error mapping reruns only the mold tests: 5 of 33 in `examples/effects.edits`.

An excerpt from `pure session examples/basics.pure examples/basics.edits`:

```
#3 base-points: parse 0.6 hash 56.1 codegen 11.0 patch 0.04 select 0.2 (2 of 8) run 2.4 us; proof skipped (reruns 8.4 us <= predicted proof 1040.9 us); ...; full rerun 36.3 us agrees
#7 clamp: rejected (recursion is not allowed); store unchanged
11 edits (2 rejected): reran 12 tests where a full rerun would run 75; ...; selection sound on every edit
```

What is not finer than a definition yet: a test that ran one arm of a `case` is still selected when another arm of that function changes. Per-arm marks are designed in [`docs/effects.md`](docs/effects.md) but not built.

## Proofs

```lisp
(prove NAME (params...) expr)          ; expr != 0 for ALL values of the parameters
(summary NAME f (params...) r post)    ; a proved contract of one function, used by every other proof
```

Parameters can be ints, bytes, arrays, records, sum types (a sum parameter ranges over every variant) and databases. `pure prove` encodes the claim and its call closure in SMT-LIB (64-bit bit-vectors, arrays, datatypes) and answers one of four verdicts:

- **proved:** true for every input.
- **REFUTED:** with a counterexample. Every counterexample is rebuilt in memory and *run on the compiled code* of the claim. A refutation is reported only when the real machine code returns 0, so an encoding bug can never produce a false refutation.
- **bounded:** proved only for inputs whose arrays and strings are at most 8 long. `make prove` accepts this only for claims named `bounded-*`.
- **unknown:** the solver gave up. This is never reported as success.

**The solver is in-tree** ([`src/solver.c`](src/solver.c), [`src/theory.c`](src/theory.c)). It is a QF_BV solver with datatypes, arrays and lambdas eliminated up front. It runs rewrites first (a linear normal form, canonical min/max), then random simulation (most false claims are refuted here without a SAT call), then bit-blasting to an and-inverter graph, Tseitin, and CDCL. Every `sat` model is re-checked against the assertions. Every claim in `lib/` and `examples/` is answered without Z3. Z3 remains a fallback for queries the own solver leaves `unknown` (`PURE_SOLVER=auto`, the default) and a differential oracle (`PURE_SOLVER=check` runs both on every query and stops on any disagreement).

**How proofs scale to whole apps:**

- **Loops with symbolic bounds** are encoded as their first 8 iterations exactly. The rest of the loop becomes an uninterpreted function of what it reads. Inferred interval invariants bound that function, which is what lets claims like "a count never exceeds the length" prove for every length.
- **Function summaries.** Once a summary of `f` is proved against `f`'s body, every other proof sees `f` only through its summaries. In the feed app (`examples/app/feed.pure`), each handler has a status summary and the routers are proved from those. So "no request can produce a 5xx" is proved through the full `handle` without re-reading any handler. Expanding everything instead builds a 13.6 GB query.
- **Caches.** A proof key names the claim's visible closure, and for a summarised function only its summaries, so a verdict is a fact about exactly that code (`$PURE_CACHE/proofs`). A second cache stores the solver's answers under a structural hash of each bit-vector query. That way an edit only re-solves the queries it actually reached. After an edit to one HTTP helper that 29 of the feed app's 170 claims reach, re-proving took 3.3–5.9 s instead of 30 s.

**What proves today (sandbox Xeon, own solver):**

- In the standard library: slicing, concatenation and case-mapping lengths and contents for every length, hex round trips, UTF-8 encode/decode for every code point, and UUID format and parse.
- In the feed app: all 34 `app-` claims, in 25 s. Among them: no request produces a 5xx; a private route without a session answers 401; the public profile never depends on the user's email (non-interference); ending a session leaves no session for that token.
- For outgoing calls: properties that hold for every response a service could send (below).

**What doesn't prove (be aware):**

- Claims through 64-bit multiplication and division chains usually time out in both solvers. Examples are division-heavy calendar round trips, `parse(format n) = n` beyond 0–99, and the decimal library. These are tested on grids and against Python instead.
- Whole-sort properties (sortedness and permutation of a full insertion sort) are `unknown` beyond a handful of elements. The pattern that works is proving the fold's step and inducting by hand.
- Per-element facts about a loop's output ("no `<` survives `html`") need induction, so a few remain `bounded-*`.
- A summary hides its function. A claim needing more of `f` than its summaries say must itself be a summary of `f`.
- Counterexamples whose inputs include a database, or that pass through an opaque call, come back `unknown` rather than `REFUTED` unless the machine run confirms them.

## Backend: the host and the web framework

There are two layers, and the line between them is kept on purpose ([`docs/architecture.md`](docs/architecture.md)):

- **The language** (`src/`, `lib/`) includes `pure serve`, a host that runs a Pure entry over byte streams and **knows no protocol**. It binds an input record (`in`, `now`, `entropy`, ...) and an output record (`out`, `close`, ...) by field name. It owns what cannot be a pure function: sockets, the epoll/kqueue loop, worker processes, per-call arenas, trap recovery, database commits, and the operations port.
- **The web framework** (`framework/`) is written in Pure. It covers HTTP/1.1 framing, parsing and rendering, HTML templates that escape by construction, cookies, signed sessions, CSRF, forms, multipart uploads, storage in S3, mail, WebSockets and live channels, i18n, routes, static assets, and Google/Apple sign-in.

A whole web app, tested and proved:

```lisp
; load: lib/bytes.pure framework/http.pure
(def handle ((r http.request)) http.response
  (if (bytes.eq (. http.request path r) "/")
    (http.text 200 "Hello, world!\n")
    (http.text 404 "not found\n")))
(def main ((x http.in)) http.out (http.send (handle (http.parse x))))

(def get-path ((p bytes)) http.request (new http.request "GET" p "" "" "" 0 "" ""))
(test hello-root (== (. http.response status (handle (get-path "/"))) 200))

(prove hello-status-known ((r http.request))            ; every possible request: 200 or 404
  (let s (. http.response status (handle r)) (or (== s 200) (== s 404))))
```

```bash
build/pure serve lib/bytes.pure framework/http.pure hello.pure main --frame http.framer --trap http.trap --port 8080 [--workers 4] [--db DIR] [--reload]
```

`hello-status-known` proves in about 20 ms. A `wrong-` variant claiming "always 200" is refuted with the empty path as its counterexample.

What the host gives an app:

- **Workers** are forked processes with one `SO_REUSEPORT` socket each. Keep-alive and pipelining follow the framer's decisions. A trap in a handler becomes `--trap FN`'s answer (`http.trap`: 500 and close) instead of a crash.
- **Database transactions:** `(def main ((d db) (x I)) O ...)`. The host commits the result's `db` durably before the response leaves ([The database](#the-database)).
- **Background work:** `--tick FN` runs timed database transactions. `lib/jobs.pure` is a durable job queue built on it, and mailers are at-most-once ([`docs/jobs.md`](docs/jobs.md)).
- **Live connections:** per-connection `state`, `topics`, and `notify` on commit, with `--push FN` run for the connections it wakes ([`docs/live.md`](docs/live.md)).
- **Uploads:** bodies over 1 MiB are spooled to content-addressed blob files and never buffered whole: 200 MB took 2.1 s at 4.9 MB RSS ([`docs/storage.md`](docs/storage.md)).
- **Typed tables and migrations:** `(table ...)` expands at load into a record, codec, indexes kept in step, lookups, pages, validations and proved claims. `pure migrate` applies migrations in one durable commit ([`docs/tables.md`](docs/tables.md)).
- **Hot reload:** `--reload` applies a save as one atomic incremental edit between calls. The median reload was 0.44 ms on the web example and 1.75 ms on the feed app. A request carrying `pure-want-version: latest` waits for the newest version ([`docs/reload.md`](docs/reload.md)).
- **Native output:** `pure build` writes a static ARM64 ELF with no libc (a numeric kernel builds to 848 bytes) or an ad-hoc-signed Mach-O.

## Network requests: contracts and flows

Pure has **no I/O primitive**. The only way out to another service is a declared contract ([`docs/effects.md`](docs/effects.md)):

```lisp
(contract C REQ OUT MOLD)
```

- `REQ` is a request record. The runtime binds its fields by name to HTTP: `method`, `path`, `query`, `body`, `timeout-ms`, and any other bytes field is sent as a header.
- `OUT` is a sum of outcomes. It **must** include a `nonconforming` variant.
- `MOLD` is ordinary Pure: a total function from a raw response record (`transport`, `status`, `body`, any headers it names) to `OUT`. It is the only code that ever sees bytes from outside.

```lisp
(sum store.put-out (stored) (throttled) (moved (to bytes)) (denied (status int)) (unreachable (transport int))
  (nonconforming (status int) (body bytes)))
(contract store.put store.req store.put-out store.put-mold)
```

**A handler doesn't make the call. It returns it.** A flow step maps an event to the next action: a reply, or a contract variant holding the flow's state and the outgoing request. The runtime makes the call, runs the mold, and calls the step again with the outcome. There are no closures: a multi-step flow is a state machine whose state is a value. While a call is in flight, the flow is **parked**, and its connection joins the worker's event loop. The worker keeps serving other requests, and connections are pooled with keep-alive per endpoint.

**Testing without mocks:**

1. Flow tests feed outcomes as values, including ones that are hard to produce live (a timeout after sending, a nonconforming reply).
2. Mold tests feed raw responses.
3. In production, every `nonconforming` response is appended to a violation log as a line of Pure source, ready to paste into a mold test.

**Proving over every possible response.** A sum parameter ranges over every variant, so a claim quantifies over the contract, not over the responses someone recorded. Proved in `examples/effects.pure` and `examples/receipts.pure`:

- `put-never-500`: no S3 answer makes the endpoint return 500.
- `put-retries-bounded`: a flow makes at most 3 puts.
- `maybe-sent-never-resent`: a mail that may have gone out is never sent again.

The S3, Gmail, Stripe, Postmark, webhook, Web Push and FCM libraries all follow this pattern.

**Configuration, not code.** Addresses (`--endpoint store=https://...`) and credentials (`--sign NAME=aws4:REGION:SERVICE`, `oauth2:`, `gcp-sa:`, `bearer:`) are given to the runtime. Signing happens in the runtime (SigV4, OAuth 2 refresh, service-account JWTs), so keys and the clock never become values that could reach a response, a log or a test. The same program runs against a local stand-in and against AWS.

**Addresses from data, and SSRF.** `--endpoint NAME=public` lets requests name their own origin, as webhook URLs and push services need. The runtime guards these calls:

- It refuses malformed origins and obfuscated IP forms (`0x7f.1`, `2130706433`).
- It resolves the host without blocking and refuses the call if *any* answer is in a private or reserved range (loopback, RFC 1918, link-local including 169.254.169.254, CGNAT, multicast, documentation ranges, ...).
- It connects to the exact address it checked, so there is no DNS rebinding.
- It never follows redirects.
- It reports a refusal as its own transport outcome, so molds handle it and proofs show it is never retried.

`--allow-net CIDR` opens a range for development.

**Crypto and TLS sit behind a foreign boundary** ([`docs/foreign.md`](docs/foreign.md)). Every primitive and the TLS client run in AWS-LC (1.73.0, pinned and hash-checked, linked statically). Pure doesn't trust it any more than a remote service:

- Proofs treat each primitive as an uninterpreted function bounded by a declared contract: lengths, leading bytes, and the sign/verify and encrypt/decrypt laws.
- Each call checks that contract at run time, so a library bug stops the process instead of falsifying a proof.
- The earlier in-tree implementations remain as an oracle. `PURE_CRYPTO=check` runs both and compares results.
- `make foreign-check` passes all 3,616 Wycheproof vectors on both implementations.

Outgoing TLS is 1.3 (or 1.2 with ECDHE and an AEAD only). X25519MLKEM768 is offered first, and certificates and host names are checked against a PEM trust store.

## The database

The database is an **immutable value** of type `db`, and a transaction is a function `(db, request) -> (db', response)` ([`docs/db.md`](docs/db.md)). That one choice gives:

- **Selection still works:** a test's start state is code (a seed function) or a fixture with read sets.
- **No half-applied writes:** a handler returns a new database or traps, and a trap commits nothing.
- **Snapshots, diffs and time travel:** any old version stays readable while someone holds it.
- **Proofs about data:** `db` has a simple SMT model, an array from keys to present-or-absent values.

The core is eleven total primitives over bytes keys and values: `db-empty`, `db-put`, `db-del`, `db-get`, `db-has`, `db-seek`, `db-next`, `db-prev`, `db-count`, `db-rank` and `db-nth`. They sit on a persistent B+tree with path copying and per-node subtree counts, so counting a range or jumping to page 5,000 costs O(log n). Typed tables, unique and secondary indexes, text search and maintained aggregates are built on top in Pure ([`docs/tables.md`](docs/tables.md), [`docs/search.md`](docs/search.md)). They are not built into the engine.

**In production,** `pure serve --db DIR --workers N` serves one durable database from N worker processes ([`src/dbstore.c`](src/dbstore.c)):

- **Storage:** one append-only file of hash-chained records. Each commit writes only its logical write set, about 150 bytes for a small insert. Periodic checkpoints write the tree's changed nodes, and the file is mapped and read in place, so data can exceed RAM.
- **Reads never block.** A request pins a version and runs without a lock.
- **Writes are serializable by rerunning.** If anything committed since a handler's snapshot, the handler reruns on the current version under the commit lock. This is sound only because handlers are pure: no read sets, write locks or validation are needed.
- **Group commit:** one `fdatasync` covers every worker's pending records, and no response leaves before its data is durable. A read waits too if the version it saw isn't durable yet.
- **Recovery** replays forward from the last good checkpoint and stops at the first bad hash or chain link. `make dbstore-check` kills writers with SIGKILL at random moments and corrupts copies. Every acknowledged commit came back every time.
- **Space** is reclaimed by per-segment live accounting, cleaning and hole punching, with compaction as a fallback.
- **Backups:** `pure backup` takes full and incremental logical backups from a live server, with hashed, chained frames, and ships them to S3 ([`docs/backup.md`](docs/backup.md)).
- **Import:** `pure load` brings in rows exported from Postgres ([`docs/import.md`](docs/import.md)).

Today the database runs inside the `pure serve` process on a single node. Its primitives are proved over (put/get/has/del exactly; the ordered queries as functions of the key set). In `examples/db.pure`, "create never removes an existing user" is proved for every database.

## Frontend: Pure compiled to WebAssembly

`pure wasm FILES -o OUT.wasm FN...` is a third code generator ([`src/wasm.c`](src/wasm.c)). It produces one module with no imports, using the same block layout and ARM64 arithmetic as the native back ends. **`pure wasm-check`** runs every test both natively and in Wasm under node and compares the results word for word. Over 83 files and 4,482 tests, 3,863 agree and none differ. The other 619 reach server-only primitives (the database, blobs, keyed crypto) and trap in Wasm by design.

A front end follows the Elm architecture ([`docs/frontend-wasm.md`](docs/frontend-wasm.md), [`framework/ui.pure`](framework/ui.pure)):

- **`update`** maps `(model, event)` to `(model', effects)`. Effects such as `fetch`, `go`, `after`, `focus` and `store` are values.
- **`view`** maps the model to `html`, the same sealed type the server uses, so text is escaped by construction.
- **JavaScript is a fixed shim** ([`framework/ui.js`](framework/ui.js)) that is the same for every app. It delivers events, patches the DOM in place by key, preserves focus and IME composition, and performs the effects. It is 1.8 KB minified and gzipped, together with the host glue.

What carries over from the backend:

- **Button presses are ordinary tests.** "Type `' milk '`, press Add: the list shows `milk`, the field clears, the button is disabled, and exactly one POST goes out" is a `(test ...)` in [`examples/ui.pure`](examples/ui.pure). It needs no browser and runs in microseconds. Selection is unchanged: an edit to the event decoder reran 1 of 71 tests.
- **Claims about every event in every state** prove in milliseconds, for example "at most one save is in flight".
- **Server rendering is the same code.** The server runs the app's first step natively and serves that markup. The module then runs the same step in Wasm and gets the same bytes, so resuming changes no DOM node. A test asserts this, and the page works with JavaScript off.

Measured (sandbox, Chromium 158):

- The todo app's module is 5.8 KB gzipped (6.9 KB with server-rendered JSON flags). The same app with React 19.3 is 69.1 KB.
- One event (step plus patch) takes 0.11–0.13 ms.
- `node tests/ui-browser.cjs` runs the app under `pure serve` in Chromium: 15 checks, all passing.
- Four screens ported from an existing React app, using their real API and translations in 10 languages, are 9–17 KB gzipped each, with one module per language. A step that renders 500 list tiles takes 3.8 ms.

## Numbers

Everything below was measured on the agent sandbox: an Intel Xeon at 2.1 GHz, 4 vCPUs, KVM, x86-64 Linux. The load generator ran on the same cores, so every req/s figure is a floor. **Nothing here is from Graviton or the M2 yet.** ARM64 correctness is checked under qemu, and the M2 has passed the macOS smoke test.

| | Pure | Comparison |
|---|---:|---|
| One edit at 106,000 definitions (parse, hash, compile, patch, select, run), no proofs | ~13 µs median | |
| Rerun the tests an edit affects, small app in the edit loop | 0.08 ms (2 of 68 tests) | Rails: 0.65 s for one test file |
| Boot to the first 200 on a JSON endpoint | 10 ms | Rails 8: 0.89 s |
| JSON endpoint with a database read, 4 workers | 193,000 req/s, p99 0.35 ms | Rails 8 + YJIT: 7,100 req/s, p99 6.8 ms |
| Memory per worker under load | 6.9 MB RSS | Rails: 94–98 MB |
| CPU kernels (arithmetic, division, calls, branches, strings) | within 1.1× of `gcc -O2` on 4 of 5 | Python: 7–125× slower |
| Durable `POST` (read-modify-write plus insert, fdatasync), 1 worker | 42,800/s | |
| `GET` by key, 4 workers | 266,000/s | |
| 1M-key tree: get / put in committed transactions | 1.1 µs / 3.6 µs | |
| A flow making one pooled outgoing call per request | 44,800 req/s, p99 0.64 ms | the same without the call: 74,300 |
| AES-128-GCM / ES256 sign (AWS-LC) | 11.8 GB/s / 79 µs | |

Methods, commands and caveats: [`docs/vs-ruby.md`](docs/vs-ruby.md), [`docs/design.md`](docs/design.md) (Measured so far, Benchmarks), [`docs/db.md`](docs/db.md), [`docs/effects.md`](docs/effects.md), [`docs/foreign.md`](docs/foreign.md).

## Limits

Current limitations, stated plainly:

- **Hardware:** ARM64 has been run only under qemu and on the M2, never on Graviton. Performance numbers are x86-64 sandbox numbers.
- **Language:**
  - No recursion, by design.
  - Calls take up to 6 registers. Wider definitions are packed into a record, and they can't be edited live.
  - Symbol and trace tables hold up to 1M entries.
  - The code region and replaced definitions are never freed in a long-running process.
- **Selection:** the unit is a definition, not a branch. Trace cost scales with a test's static closure, not with what it actually executed.
- **Proofs:** see [What doesn't prove](#proofs). Non-linear 64-bit arithmetic, whole-sort properties and per-element loop facts are the weak spots, and summaries trade completeness for scale.
- **Network:**
  - Outgoing calls are HTTP/1.1 only, to IPv4 addresses.
  - No backoff delay between retries yet.
  - Request flows can't hold a `db`. Background ticks can, with an outbox.
  - No inbound TLS: the host speaks plain TCP, and TLS termination stays with a proxy in front of it.
  - No chunked request bodies.
  - The S3, Gmail, Stripe and push integrations have been run only against local HTTPS stand-ins that check signatures with independent code, not against the real services.
- **Database:**
  - It is embedded in `pure serve` on one node.
  - Writes to one hot key serialize, and the optimistic run is wasted on conflict.
  - Checkpoints pause commits (about 1 MB of nodes per ms).
  - A crash in C while holding the commit lock needs a restart of all workers.
- **Frontend:** the server-only primitives (database, keyed crypto, blobs) have no Wasm version. Size on a very large app is unmeasured. Browser hot reload isn't built.
- **Dependencies:** AWS-LC for crypto and TLS (deliberate), and Z3 optionally as a solver fallback. Nothing else.

## Repository map

| Path | What |
|---|---|
| [`src/`](src/) | The compiler, runtime, host, database, solver and back ends, in C (a unity build rooted at `src/pure.c`). Per-file map in [`AGENTS.md`](AGENTS.md). |
| [`lib/`](lib/) | The standard library, in Pure, with tests and proofs. |
| [`framework/`](framework/) | The web framework, in Pure: HTTP, HTML, sessions, live updates, UI for Wasm, and more. |
| [`examples/`](examples/) | Programs with tests, proofs and `.edits` walkthroughs. `examples/app/feed.pure` is the largest app. |
| [`docs/`](docs/) | Design documents. Start with [`design.md`](docs/design.md) and [`architecture.md`](docs/architecture.md). |
| [`bench/`](bench/) | Benchmarks against C, Ruby/Rails, Python, Node, Postgres and MySQL. |
| [`tests/`](tests/) | Checkers for the C (database, crypto, TLS, fuzzing, CBMC) and live tests against local stand-ins. |
| [`deploy/`](deploy/) | Single-node deployment: systemd units, backups to S3. |
| [`research/`](research/) | The reports and the Python prototype that led to this design. |
