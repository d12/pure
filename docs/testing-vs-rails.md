# Testing in Pure against Rails

Status: an evaluation (December 2026) of whether Pure can check an application as thoroughly as a Rails app is checked today, using Crux (`d12/crux-app`, read-only) as the Rails reference and its port (`crux-app-pure`) and the feed app (`examples/app/feed.pure`) as the Pure side. Measurements are on the sandbox Xeon (4 cores, x86-64), commit ce8990e.

## Short answers

- **Can Pure express the same correctness checks as Rails?** Yes for what Crux's specs actually check, and more where proofs apply; a few Rails techniques have no Pure spelling on purpose (patching internal methods, asserting that code raises), and three things are missing today (below). Every Rails technique Crux uses maps onto a plain value passed to a pure function: the request, the clock, the database, the outcome of an outside call, a job's event.
- **How long do tests take on a large app?** The Crux port's 118 request-level tests plus the 241 library tests it loads run in 0.18 s from a cold process (0.21 s with an empty code cache). An edit in the edit loop reruns only the tests whose trace it touches: 16 of 359, 13 ms per edit. Extrapolated to Crux's full size (about 8,000 examples), a cold run is about 4 s on one core; Crux's own RSpec suite records 430 s of runtime. Proofs are where the time goes (below).
- **When proofs, when tests?** Tests pin examples ("this request returns this JSON"); claims state properties over every input ("no request without a session reaches a private route", "no outcome from S3 makes this endpoint answer 500"). Use claims for security, authorization, data integrity and contracts with outside services, where an example cannot cover the input space; use tests for exact outputs (JSON shapes, HTML, messages) and for code the prover abstracts (long loops, crypto, fixtures).
- **Is the database pure?** Yes, as the language sees it. A `db` is an immutable value; a handler is a function `(db, request) -> (db, response)`; a test builds its start database with code and reads the result database back. The only impure part is the host (`pure serve --db`), which keeps the latest committed value on disk and passes it to the next handler. Tests and proofs never touch it.

## How the database takes part

| | Rails (Crux) | Pure |
|---|---|---|
| Start state | factories in `spec/support/model_factories.rb`, `before_all` data, a transaction per example rolled back after | a function returning a `db`: `(world)` in `crux-app-pure/demo.pure` builds three gyms, two climbers, grades, a wall and four climbs; every test calls it |
| Isolation | transactional fixtures; parallel_tests gives each process its own database | nothing to isolate: each test gets its own value, nothing is shared or rolled back |
| Checking writes | `expect { ... }.to change { Send.count }.by(1)` (308 uses) | read the result `db`: `(climbs.sends-at.get d 1)` in `crux-send` |
| Selection | none by data; `spec/critical_specs.txt` plus specs related to changed files | a test's trace includes `world` and every table function it ran; editing `world` reruns exactly the tests that called it; read sets narrow fixture changes to the tests that read a changed key (`docs/db.md`, "Read sets join traces") |
| In proofs | n/a | `db` is an SMT array from key to optional bytes; a claim over `(d db)` holds for every database; ordered queries (`db-seek`, `db-count`, ...) are uninterpreted functions of the key set; tables add hypotheses such as `T.IX.sound` (the index agrees with the rows) |

Why this is sound: a test is a pure function of the code it executes and the values it is given. The database is one of those values, so the trace rule needs nothing new. The production store (`src/dbstore.c`) can only commit what a handler returned; a raced writer reruns on the newer value, which is again a pure call.

## Rails techniques and their Pure counterparts

Counts are from Crux's `spec/` (906 spec files, 8,176 examples; requests 3,445, services 2,953, models 917, jobs 281, mailers 169) and its 444 Playwright tests in `e2e/tests`.

| Rails technique | uses in Crux | Pure |
|---|---:|---|
| Request specs, `have_http_status` | 2,946 | `(handle d (new http.request ...) cfg)` and assert on status and body; `crux-app-pure/test.pure` does exactly this |
| `freeze_time`, `travel_to`, `travel` | 431 | the clock is an input (`http.request now`, the tick's `now`); a test passes any instant. Nothing to freeze or restore |
| Stubbing outside services (`Stripe::Subscription.retrieve`, `Net::HTTP.start`, `StoreApi::Http.get`) | about 200 | contracts (`docs/effects.md`): a flow test feeds the outcome as a value (`(make store.put-out throttled)`), a mold test feeds the raw response. Claims quantify over every outcome, `nonconforming` included |
| Stubbing side effects inside the app (`WebhookEvent::...event_occured!` 270, `Sentry.capture_exception` 82) | about 350 | side effects are values the handler returns (rows in the db outbox, jobs, log fields), so the test reads them instead of intercepting a call |
| `allow_any_instance_of(User)` and other patches of internal methods | about 130 | none, deliberately: calls resolve by name, and patching would break the rule that a test is a function of the code it ran. Pass the varying thing as a parameter (config record, `now`, `entropy`) or use a summary (`(summary NAME f ...)` makes `f` opaque in proofs) |
| Jobs (`perform_enqueued_jobs`, `have_enqueued_job`) | 254 | the tick function is called with constructed events (`docs/jobs.md`): a test walks a job through its life, including a lease lost mid-call |
| Mailers (`ActionMailer::Base.deliveries`, `have_enqueued_mail`) | 326 | mail is a job carrying a contract call (`framework/mailer.pure`, `framework/email.pure`); a test reads the queued job and renders the template as a value |
| `raise_error` | 857 | business errors are sums or statuses and are asserted as values. A trap (arena overflow, explicit trap) cannot be asserted by a test (gap 4) |
| Recorded responses (`spec/fixtures/files/<imported app>/*.json`) | | mold tests on raw values; a nonconforming reply in production is logged as Pure source ready to paste into a mold test |
| System and browser tests (Playwright, 444) | 444 | front ends in Pure (Wasm) keep their logic in `update`, tested and proved like server code (`framework/form.pure`: never sends an invalid form, proved); the DOM is exercised by `tests/*-browser.cjs` in Chromium (16 scripts, `crux-app-pure/tests/crux-wasm.cjs` for the Crux screens). These are outside selection (gap 3) |
| Migration specs | 2 | `pure migrate --check`; tables generate claims for every layout (`T.codec-*`, `save-stays-inside`, ...) |
| Concurrency and races | 0 | not needed for handlers: writes serialize by rerunning a pure function on the newer value |

What proofs add that Crux's specs cannot say: `app-no-5xx` (no request, whatever its bytes and whatever the database, answers 5xx), `app-private-needs-credentials`, `app-profile-ignores-email` (non-interference: the response does not depend on another user's email), `put-never-500` and `put-retries-bounded` over every S3 outcome (`docs/effects.md`), `oidc-no-cookie-never-signs-in`, `auth-locked-never-signs-in`, table invariants for every row and database. Crux's `spec/critical_specs.txt` (payments, authorization, data loss) is the list that maps best onto claims.

## Measurements

Commands, from the repository root, `L` the load line of the file (`head -1 FILE`):

```
PURE_CACHE=/tmp/pc build/pure test $L crux-app-pure/test.pure           # tests
PURE_CACHE=/tmp/pc build/pure session $L crux-app-pure/test.pure EDITS --no-prove   # edit loop
PURE_CACHE=/tmp/pc build/pure prove $L FILE                          # claims
```

**Tests.**

| suite | tests | cold, empty code cache | warm code cache, every test run | warm, results reused |
|---|---:|---:|---:|---:|
| Crux port + its libraries | 359 (118 app) | 0.21 s (compile 25 ms, run 141 ms) | 0.18 s | 0.11 s (240 reused) |
| libraries alone | 241 | | 0.09 s | |
| feed app + its libraries | 367 (90 app) | 4.2 s | 4.1 s | |
| feed's libraries alone | 277 | | 1.26 s | |

The Crux app's tests cost about 0.7 ms each including building the world. The feed app's cost about 32 ms each; they were not profiled here, but 23 of them sign up or log in, which hashes a password with scrypt at the test cost. Recorded results are reused for tests that read a database they build themselves (since the CI work: only a fixture's data is outside a test's key, so only tests that execute a fixture are not recorded; `tcx_put` in `src/tests.c`): the feed app's 378 tests take 5 ms warm instead of 4.7 s.

**Edit loop on Crux** (`pure session ... --no-prove`, 3 edits: an error message in `api-send`, an equivalent rewrite of `day-of`, `api-send` restored). Session start 0.13 s (load 3,707 definitions 36 ms, code from the pack 9 ms, tests 82 ms). Each edit: parse, hash, codegen and patch under 0.5 ms, selection 40-105 µs, 16 of 359 tests rerun in 12.7 ms, against 140 ms for a full rerun; the full-rerun check agreed on every edit. With proofs on (the default), the same session did not finish within 300 s (gap 2).

**Rails, for scale.** Crux's `spec/parallel_runtime_rspec.log` sums to 430 s of example runtime over 687 files (one file is 49 s), before Rails boot and database setup; its pre-push gate runs `critical_specs.txt` plus specs related to the changed files, and the full suite after merge. Pure's selection is exact instead of by file name, and the whole Crux port's suite costs less than Rails' boot.

**Proofs.** Cold (empty proof cache); verdicts are cached under each claim's Merkle key, so a claim is paid again only when its closure changes.

- The 85 library and framework claims the Crux port loads prove in 18.9 s together (largest `session-eq32-sound` 4.1 s), leaving out `oidc-bad-token-never-signs-in`, which `docs/signin.md` records at 7.4 s and which did not finish in 200 s here, alone with `examples/signin.pure` too (gap 1).
- The port's 27 tables generate 470 claims (350 `codec-*` round trips, one per column; 77 save/delete/index claims). Codec claims take 0.5 to 32 s each; the bounded ones on later bytes columns are the slowest. In 20 minutes (the cap for this measurement) 333 of the 470 ran, taking 1,108 s: 255 proved, 23 bounded (proved for bytes up to 8 long, 1,000 random samples hold beyond), 55 `unknown` (samples hold). The unknowns are the bytes columns of the widest tables (`climbs`, `gyms`, `activity_feed_items`) and 6 `save-finds-by` claims on two-column unique indexes. Extrapolated, a cold `pure prove` on the port takes about 25 to 30 minutes on one core.
- The feed app: all library claims and the first app claims prove quickly (`app-logout-ends-session` 9.0 s, `app-sessions-independent` 3.2 s, the rest under 0.6 s), but `app-signup-status` did not finish in about 20 minutes. `docs/design.md` records all 32 `app-` claims in 13.6 s before the feed moved to scrypt (PR 227) (gap 1).
- The Crux port states no claims of its own yet.

## Gaps and next work

Ranked by how much correctness checking they cost today.

1. **Fixed: two proofs had regressed from seconds to not finishing.** `app-signup-status` and `app-no-5xx` (feed) and `oidc-bad-token-never-signs-in` (`framework/oidc.pure`). Cause: PRs 247 and 252 rewrote `json.quote` and `json.unescape` as in-place loops (an inner loop filling the outer loop's block); the prover unrolled both loops into every handler that builds or reads JSON, and the own solver walked each read through the unrolled stores along every path (3^8 per read). Now: 0.4 s, 13 s and 2 s cold; `make proof-budget` (`tests/proof-budget.sh`) runs these claims under time budgets.
2. **Fixed: the edit loop with proofs on did not finish on Crux.** Same cause; the 3 edits now finish in 2.3 s with proofs on (`make proof-budget` includes the session).
3. **Browser tests sit outside selection.** `tests/*-browser.cjs` are run by hand. A browser test is a function of the Wasm module and the shim; tracing the Pure definitions it reaches (the module's own traced build) would let selection rerun exactly the browser tests an edit touches, as Crux's Playwright suite cannot.
4. **No way to assert a trap.** A test cannot say "this traps" (Rails' `raise_error` on a real exception). A `(test-trap name expr)` form that passes when `expr` traps would cover arena limits and deliberate traps.
5. **Generated table claims are slow and often unknown on a real schema.** 470 claims, many at 1-30 s, are paid once per layout but make a first `pure prove` on Crux take about half an hour, and 55 of the first 333 end `unknown` (wide tables' bytes columns, two-column unique indexes), so the guarantee they are meant to give is only sampled there. Faster codec proofs (a summary per encoder, or proving the codec once per field type instead of per column) would remove most of it.
6. **The Crux port has no claims.** Port Crux's `critical_specs.txt` areas as claims first: authorization (`api-*` refuse cross-site and guest writes), sends and counts staying consistent, blocked users never seen.
7. **Cross-process reuse skips database tests.** Store each test's read set with its result so `pure test` and session start reuse db-reading tests too (the bulk of an app's tests).
8. **Coverage of contract outcomes** (`docs/effects.md`, designed): list each outcome variant with the tests and claims that cover it.
