# Dogfooding Pure: a feed app, and the road to Rails parity

`examples/app/feed.pure` is a small but real web app written in Pure to find out what the language and runtime lack. Its job is to keep doing that: each gap below was hit while writing it, and each roadmap item should land with a change to the app that uses it. The goal it tracks toward is Nat's: everything a typical Rails app relies on.

## The app

A JSON API for a social feed. Run it with a durable database and two workers:

```bash
build/pure serve lib/bytes.pure lib/table.pure framework/http.pure examples/app/feed.pure main --frame http.framer --trap http.trap --port 8080 --db /tmp/feeddb --workers 2
curl -X POST localhost:8080/signup -d 'name=ada&email=ada%40example.com&password=hunter222'   # {"id":1,"token":"..."}
curl localhost:8080/feed -H "Authorization: Bearer TOKEN"
```

| Route | Auth | What it does |
|---|---|---|
| `POST /signup`, `POST /login` | no | form body; salted, stretched password hash; returns a bearer token (128 random bits) |
| `POST /logout`, `GET /me` | yes | ends the session; own profile including the private email |
| `GET /users/NAME`, `GET /users/NAME/posts?before=&limit=` | no | public profile (follower counts by `db-rank`, no email), posts newest first |
| `POST /posts`, `GET /posts/ID`, `DELETE /posts/ID` | write: yes | 1-280 byte posts, JSON-escaped on output; only the author may delete |
| `POST /follow/NAME`, `DELETE /follow/NAME` | yes | follow (backfills the 20 newest posts) and unfollow |
| `GET /feed?before=&limit=` | yes | keyset-paginated timeline (fan-out on write, filtered on read) |

Design choices worth copying:

- **Auth is structural.** `classify` turns a request into `(sum route (pub proute) (priv aroute) (missing) (bad-method))`. Handlers in `run-priv` take a `uid` and are only reached through `gate`, which answers 401 unless the session is live. A new private route cannot forget the check: it has to be an `aroute` variant, and `case` must cover it.
- **Sessions are stored by hash.** The database maps `blake3(token)` to uid and expiry, so a copy of the database (a backup, say) does not hold usable tokens.
- **Storage is typed tables** (`docs/tables.md`): `user` (unique `by-name`), `email`, `session` (unique `by-hash`), `post` (index `by-author`), `follows` (composite key, index `by-to`) and `timeline`. No handler writes a raw key, so no index or mirror can drift; `app-tables-valid` checks every table's invariant after a sequence of requests.
- **The private field lives in its own table.** The email is in `email`, read only by `me`, so the public profile cannot reach it, and `pure test --reads` shows which keys each test read.
- **Timelines tolerate staleness.** Deleting a post or unfollowing does not rewrite follower timelines; the feed filters on read. Writes stay O(followers) and reads stay correct.

On the sandbox Xeon (4 cores shared with the load generator, 2 workers): `GET /users/ada` 132k req/s (p50 110 µs, p99 288 µs), `GET /users/ada/posts` 105k req/s (`bench/http_load.c`, 16 connections, 3 s). Signup, including 1,000 BLAKE3 rounds and a durable commit, takes about 1.2 ms end to end with curl.

**Tests and proofs.** 29 app tests (each a sequence of requests through `handle`; 64 with the libraries loaded) run in 30 ms. Proofs, with `PURE_PROVE_ONLY=app- build/pure prove lib/bytes.pure lib/table.pure framework/http.pure examples/app/feed.pure` (and `PURE_PROVE_ONLY=bounded-app-`):

| Claim | Result |
|---|---|
| `bounded-app-session-roundtrip`: a stored session names its user until it expires, then nobody | bounded (proved in 6 ms over raw keys; over the `session` table Z3 sometimes proves it, often times out on the composition) |
| `bounded-app-logout-ends-session` (for `now >= 0`) | bounded (as above) |
| `app-sessions-independent`: storing one session never changes what another token resolves to | proved over raw keys; dropped with the move to tables (it needs `session.valid`'s invariants as hypotheses), checked by the `app-logout` test |
| generated per table (`docs/tables.md`): `T.save-has`, `T.save-finds-IX`, `T.del-removes`, `T.save-stays-inside`, `T.del-stays-inside`, `T.codec-F` | proved for every database and length; `user`'s later string fields' codec claims are bounded |
| `app-gate-private`: a private route with no session is answered 401 | proved, 1 ms |
| `app-only-gets-are-public`: no non-GET request except signup and login reaches a public handler (the whole router) | proved, 10 s |
| `bounded-app-delete-others-noop`: deleting someone else's post changes no key | bounded |

The claims we wanted most are **outside the fragment** (see gap 1): "every private route answers 401 to an anonymous request, end to end through `handle`", "no GET writes the database", and "the public profile is the same whatever the email is".

## Fixed while building it (in this change)

- **Clock and randomness as request inputs.** The host fills the input fields `(now int)` with wall-clock milliseconds and `(entropy bytes)` with 32 bytes from `getentropy`, never from a header. They are inputs, so the handler stays a pure function, tests pass literal values, and a write that reruns after a race sees the same ones. Before this, session tokens and timestamps were impossible.
- **`(blake3 s)`**: a 32-byte BLAKE3 hash primitive (C code in the slot tables, like the `db` primitives). It is outside the SMT fragment.
- **`PURE_PROVE_ONLY=PREFIX`** proves only the claims whose names start with PREFIX. Before this, proving one claim re-proved the whole store, library included (minutes).
- **The own solver no longer runs the machine out of memory.** On `app-sessions-independent`, beta reduction in the theory closure grew past 3 GB and the kernel killed the process. A `check-sat` that adds more than 4M terms now answers unknown, so `auto` asks Z3, which proves the claim in 0.7 s.
- **Error messages name things.** `arity mismatch` is now `arity mismatch: f takes 2 arguments, given 1`, and argument type errors say `argument 2 of f: expected bytes, got int`.

## Gaps in the language and runtime, ranked

Ranked by how much they cost an agent writing an app like this one, cost being wrong code that slips through, plus time.

1. **Proofs stop at the first loop that builds a string.** A loop inside a `bytes` or `arr` element body, which is what JSON escaping, percent-decoding and any non-trivial renderer contain, puts the whole enclosing claim outside the fragment, even on branches the claim never reaches. Opaque primitives (`blake3`) do the same. So no property of `handle` is provable, though most of it is plain control flow. Fix: **function summaries**. Prove a postcondition of a callee once (for example "`json-str` returns bytes" or "`err` returns status s and leaves the db unchanged"), and at call sites encode the call as a fresh value constrained by that summary. Also encode opaque primitives as uninterpreted functions; the own solver rejects `declare-fun` with arguments today. This turns whole-route claims from impossible into routine.
2. **No relational proofs.** "The public profile does not depend on the email" is a two-run property (non-interference). Loops are abstracted per occurrence, so two runs of the same code get unrelated oracles and equality cannot be proved. Fix: a `(prove-same ...)` form that encodes two copies with shared oracles for shared inputs (self-composition with loop alignment). This is the property class behind "no response leaks another user's data".
3. **Fixed: the database was bytes to bytes, so all the structure was hand-written.** The app had ten key prefixes, hand-written encoders and decoders, a name index and a follower mirror kept in step by hand, and counters in the database. Typed tables (`docs/tables.md`) now generate codecs, indexes maintained by `save`/`del`, unique checks that `case` must handle, rank-based pages, a `T.valid` invariant check and claims, and migrations rewrite tables between layouts. What remains: the composed app-level session claims dropped to bounded (gap 1 again), and foreign keys/cascades.
4. **No linear way to build output.** There is no builder and no variadic concat. JSON escaping and percent-decoding are O(n²) (each output byte re-scans or binary-searches the input), and every response is nested `bytes.concat`. Fix: a primitive `(cat a b ...)` and `(join (arr bytes) sep)`, plus a `(flat n i body)` form whose element is bytes, so escaping is one pass. Without loops in element bodies, this also helps gap 1.
5. **No JSON value or encoder.** The first draft emitted `{{"id":1},{"name":"ada"}}`, which is not JSON, and the tests asserted those exact bytes, so they passed. Fix: derive `(json R x)` from a record's field names and types (strings escaped, ints formatted), and a JSON parser to records for request bodies. Agents should never write JSON by concatenation.
6. **Tests say only `=> 0`.** A failing test that is a chain of `and`s does not say which conjunct failed or what the values were. Debugging needed a throwaway `def` and `pure run`. Fix: `(expect-eq a b)` and `(expect cond label)` forms that report both values, and a request-sequence test form that threads the db (each test here threads it by hand with `after`).
7. **At most 6 parameters.** The request helper `call` needed 7 and had to pack the query into the path. Fix: pass extra arguments on the stack, or in a record by convention.
8. **Loops over database ranges are awkward.** "For each follower" is a `while` bounded by `(db-count d)`, a cursor record and a prefix test. Fix: `(db-fold d lo hi k v acc init body)`. It would also give the read-set logger and the SMT encoding one precise range instead of a chain of `db-next` calls.
9. **Proof workflow.** Verdicts are not cached on disk, so every `pure prove` re-proves everything it loads (`PURE_PROVE_ONLY` is a stopgap). Cache verdicts by the claim's Merkle hash in `$PURE_CACHE`, like code, and `make prove` becomes incremental. The own solver also blows up on array-heavy claims that Z3 does in under a second (above).
10. **Secrets and config.** No way to pass a signing key or an API key to a handler. Fix: bind `--config FILE` values to request fields, like `now` and `entropy`, so they stay inputs.
11. **Password hashing is not memory-hard.** 1,000 BLAKE3 rounds is a stopgap. Add argon2id as a primitive, and a constant-time compare.
12. **HTTP surface.** Only one header per name in a response (so one `Set-Cookie`), no cookie parsing helpers, no multipart, no chunked request bodies, no percent-decoding in the runtime (the app does it in Pure).

## Rails parity: what a typical Rails app relies on

Status: **done** (usable now), **partial** (possible but missing pieces an app needs), **missing**. Rank orders the missing and partial items by how soon a typical app needs them and how much else depends on them. Start threads in rank order.

| Rank | Rails feature | Pure today | Status | What is needed |
|---|---|---|---|---|
| 1 | ActiveRecord models, associations, validations | typed tables (`docs/tables.md`): derived codecs, unique and secondary indexes kept in step, has-many as index or composite-key ranges, pages, `T.valid`, generated claims | partial | Foreign keys and cascading deletes (a `references` clause with generated checks and claims), validations as declared predicates with claims, natural bytes keys |
| 2 | Migrations / schema changes | `(migration M (from A) (to B) (via F))` with total row functions, layout stamps in the db (so backups carry them), `pure migrate` (one durable transaction, `T.valid` before commit), `pure serve` refusing mismatched layouts | partial | Batched online migrations for tables past ~1M rows (one arena-bounded transaction today), editing tables in `pure session` |
| 3 | ERB / HTML views, partials, layouts, escaping | concatenation only | missing | A template form compiled to Pure with HTML escaping by default (the type of raw HTML differs from text), linear output (gap 4), partials as ordinary functions |
| 4 | JSON rendering (jbuilder, `render json:`) and params parsing | by hand (gap 5); form decoding in the app | partial | Derived `json` encoders from records; JSON and form parsers to records in `lib/`, in the runtime where speed matters |
| 5 | Sessions, cookies, CSRF, `has_secure_password`, auth | now possible: `entropy`, `now`, `blake3`; bearer tokens in the app | partial | Cookie parse/serialise helpers, several `Set-Cookie` headers, signed cookies (HMAC primitive + secret from config), CSRF tokens, argon2id |
| 6 | Background jobs (ActiveJob, Sidekiq), cron | none; flows call services but only inside a request | missing | Durable jobs: a job is a record in the db plus a pure step function, run by the server with retries and backoff; scheduled jobs from `now`. Builds on the durable flows in `docs/effects.md` |
| 7 | Credentials, config, environments | none (gap 10) | missing | `--config` file bound to request fields; per-environment files; secrets never in the db |
| 8 | Routing (`routes.rb`, resources, path helpers) | by hand: `classify` to a sum type | partial | A route table form that generates the classifier, the route sum and path builders, with an exhaustiveness and auth claim generated per route |
| 9 | Logging, request IDs, error reporting | server prints nothing per request; handlers cannot log | missing | Structured access log by the runtime (route, status, µs, db commit seq); handlers return log lines as a response field, so they stay pure; trap reports with the request |
| 10 | Mailers (ActionMailer) | contracts can call an HTTP mail API, but without TLS | partial | TLS client and request signing for contracts; an outbox in the db so a mail is sent iff the transaction commits; mail templates via item 3 |
| 11 | File uploads and storage (ActiveStorage) | 16 MB bodies; fake S3 over contracts | partial | Multipart parsing; streaming bodies; S3 with SigV4 over TLS; blobs outside the B+tree |
| 12 | Time zones, dates, i18n | `now` in ms only | missing | Calendar and time-zone library in Pure (tz data as a fixture), date formatting, translation tables as data |
| 13 | Caching (fragment, low-level, HTTP) | none | missing | ETag/Last-Modified from the db commit sequence; memoised pure functions keyed by Merkle hash and read set (a natural fit for exact read sets) |
| 14 | WebSockets / ActionCable, SSE | none | missing | Long-lived connections in the event loop; a channel is a pure step function over messages; pub/sub across workers from db commits |
| 15 | Asset pipeline, JS, CSS (Propshaft, importmap) | none | missing | Static file serving with content-hashed names; precompiled assets embedded at build time |
| 16 | Rate limiting, CORS, security headers | by hand | missing | Middleware as functions around `handle`; rate counters in the db or in worker memory |
| 17 | Console, runner, seeds, admin | `pure run` on a fixed program; fixtures as data | partial | `pure console --db DIR` to evaluate expressions against a live snapshot; seeds as fixtures |
| - | Tests (unit, request, system) | request tests with exact selection and proofs | done (system tests missing) | `expect-eq` and request sequences (gap 6); browser tests later |
| - | Server, deployment, backups | `pure serve`, multi-worker durable db, systemd units, `pure backup` | done | TLS termination stays with a proxy for now |
| - | Pagination | `db-prev`/`db-next` keyset pages, `db-rank`/`db-nth` for counts and page n | done | |
