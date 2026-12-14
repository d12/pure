# Dogfooding Pure: a feed app, and the road to Rails parity

`examples/app/feed.pure` is a small but real web app written in Pure to find out what the language and runtime lack. Its job is to keep doing that: each gap below was hit while writing it, and each roadmap item should land with a change to the app that uses it. The goal it tracks toward is Nat's: everything a typical Rails app relies on.

## The app

A JSON API for a social feed. Run it with a durable database and two workers:

```bash
head -c 64 /dev/urandom > /tmp/session.key
build/pure serve $(sed -n '1s/^; load: //p' examples/app/feed.pure) examples/app/feed.pure main \
  --frame live.framer --trap live.trap --push push --port 8080 --db /tmp/feeddb --workers 2 --key session=/tmp/session.key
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
| `POST /avatar`, `GET /users/NAME/avatar` | upload: yes | multipart image (sniffed, at most 5 MB), public; the GET redirects to a signed link (`docs/storage.md`) |
| `POST /files`, `GET /files/ID`, `POST /uploads`, `POST /uploads/ID` | yes | private files: multipart upload, or a presigned S3 PUT then confirm; only the owner gets a link |
| `GET /blobs/ID/UNTIL/SIG` | link | a signed link: 303 to a presigned S3 GET, or the bytes while the upload job is pending |
| `GET /`, `POST /join`, `POST /signin` | no | HTML: sign-in forms, or your timeline with a post form; join and sign-in set a signed session cookie (`framework/session.pure`) |
| `POST /new`, `POST /signout` | yes (cookie + CSRF token) | HTML forms: post, sign out (deletes the session and clears the cookie) |
| `GET /cable`, `GET /live.js` | yes (cookie or bearer, same origin) | WebSocket: channels `feed` (your timeline) and `posts` (a user's); each new post is pushed to its followers as it commits, resumable by cursor (`docs/live.md`); `/live.js` is the page's client |

Bodies are forms or JSON objects (`content-type: application/json`); invalid JSON is answered 400 before routing. Every non-GET request that carries the session cookie needs its CSRF token, checked in `handle` before routing (`session.decide`), so no handler can skip it. Pages are `framework/html.pure` templates, so post bodies and names are escaped by construction. See `docs/web.md`.

Design choices worth copying:

- **Auth is structural.** `classify` turns a request into `(sum route (pub proute) (priv aroute) (missing) (bad-method))`. Handlers in `run-priv` take a `uid` and are only reached through `gate`, which answers 401 unless the session is live. A new private route cannot forget the check: it has to be an `aroute` variant, and `case` must cover it.
- **Sessions are stored by hash.** The database maps `blake3(token)` to uid and expiry, so a copy of the database (a backup, say) does not hold usable tokens.
- **Storage is typed tables** (`docs/tables.md`): `user` (unique `by-name`), `email`, `token` (sessions, unique `by-hash`), `post` (index `by-author`), `follows` (composite key, index `by-to`) and `inbox` (timelines). No handler writes a raw key (the job queue in `lib/jobs.pure` keeps its own), so no index or mirror can drift; `app-tables-valid` checks every table's invariant after a sequence of requests.
- **Validations live on the tables.** Name, email and post body rules are `(check ...)` clauses, so no handler can save a row that breaks them: `save` answers `invalid` with a `T.rule` variant, and `user-error`, `email-error` and `post-error` map every rule to a message (a new rule does not compile until it has one). Signup saves the user, then the email; when the email is refused it answers with the database it was given, which drops the user row too (`app-signup-bad-email-keeps-nothing`). Only the password rule is in the handler, since the password is never stored.
- **Jobs are a sum.** `(sum job (welcome (uid int)) (sweep (after int)))` with `(codec job)`; `perform` cases over it, and the mailer's jobs are its own `mailer.job` sum.
- **Rendering is cached by content.** A post's JSON (`post-obj`) and its feed item (`post-li`) are `(cached ...)` functions of the post's fields and its author's name; every GET gets an ETag and a 304 when the client has it (`docs/caching.md`).
- **The private field lives in its own table.** The email is in `email`, read only by `me`, so the public profile cannot reach it, and `pure test --reads` shows which keys each test read.
- **Timelines tolerate staleness.** Deleting a post or unfollowing does not rewrite follower timelines; the feed filters on read. Writes stay O(followers) and reads stay correct.

On the sandbox Xeon (4 cores shared with the load generator, 2 workers): `GET /users/ada` 132k req/s (p50 110 µs, p99 288 µs), `GET /users/ada/posts` 105k req/s (`bench/http_load.c`, 16 connections, 3 s). Signup, including 1,000 BLAKE3 rounds and a durable commit, takes about 1.2 ms end to end with curl.

**Tests and proofs.** 66 tests (each a sequence of requests through `handle`; 28 before templates and sessions) run with the libraries' tests (236 in all) in about 125 ms. Proofs, with `PURE_PROVE_ONLY=app- build/pure prove $(sed -n '1s/^; load: //p' examples/app/feed.pure) examples/app/feed.pure` (and `PURE_PROVE_ONLY=bounded-app-`):

| Claim | Result |
|---|---|
| `app-session-roundtrip`: a stored session names its user until it expires, then nobody | proved for every length, 1.8 s (own solver; was bounded over the `token` table) |
| `app-logout-ends-session`: after logout the token has no session (assuming the `token` index is consistent at that hash, `token.by-hash.sound`) | proved for every length, 7.5 s |
| `app-sessions-independent`: storing one session never adds or removes another token's session (assuming `token.fresh`) | proved, 4.4 s; that the other session's row reads back unchanged is still open (too large for the own solver), checked by the `app-logout` test |
| generated per table (`docs/tables.md`): `T.save-has`, `T.save-finds-IX`, `T.del-removes`, `T.save-stays-inside`, `T.del-stays-inside`, `T.codec-F` | proved for every database and length; `user`'s later string fields' codec claims are bounded |
| `app-gate-private`: a private route with no session is answered 401 | proved, 1 ms |
| `app-only-gets-are-public`: no non-GET request except signup, login, join and signin reaches a public handler (the whole router), a `summary` of `classify` | proved, 0.65 s (was about 10.5 s) |
| `app-private-routes-need-a-session`: a summary of `respond`: every private route without a live session answers 401, whatever the session check decided | proved, 28 ms |
| `app-private-needs-credentials`: through `handle`, a private route with no bearer token and no cookie answers 400, 401 or 403 | proved, 1.3 s |
| `app-no-5xx`: no request makes `handle` answer 5xx (`direct-upload`'s 500 is ruled out by `storage-direct-readable` in `framework/storage.pure`) | proved, 0.7 s |
| `app-profile-ignores-email`: the public profile's status, length and every byte are the same whatever email is written | proved, 18 ms |
| `app-*-status`: one status summary per handler (all but `delete-post`, whose writes `bounded-app-delete-others-noop` reads), then `run-pub`, `run-priv`; `app-param-opaque` makes request parameters opaque | proved, 2 ms to 1.9 s each |
| `app-files-private`: a private file is decided readable for its owner only | proved, 3 ms |
| `bounded-app-delete-others-noop`: deleting someone else's post changes no key | bounded, 0.27 s (10 s before) |

All 32 `app-` claims prove with the own solver in 13.6 s and 1.25 GB: `PURE_PROVE_ONLY=app- build/pure prove $(sed -n '1s/^; load: //p' examples/app/feed.pure) examples/app/feed.pure`. Function summaries, uninterpreted loops and calls, and `flat` (PR 54, `docs/design.md`, Function summaries) closed gaps 1, 2 (for deterministic code) and 4.

## Fixed while building it (in this change)

- **Clock and randomness as request inputs.** The host fills the input fields `(now int)` with wall-clock milliseconds and `(entropy bytes)` with 32 bytes from `getentropy`, never from a header. They are inputs, so the handler stays a pure function, tests pass literal values, and a write that reruns after a race sees the same ones. Before this, session tokens and timestamps were impossible.
- **`(blake3 s)`**: a 32-byte BLAKE3 hash primitive (C code in the slot tables, like the `db` primitives). In proofs it is an uninterpreted function with a 32-byte result.
- **`PURE_PROVE_ONLY=PREFIX`** proves only the claims whose names start with PREFIX. Before this, proving one claim re-proved the whole store, library included (minutes).
- **The own solver no longer runs the machine out of memory.** On `app-sessions-independent`, beta reduction in the theory closure grew past 3 GB and the kernel killed the process. A `check-sat` that adds more than 4M terms now answers unknown, so `auto` asks Z3, which proves the claim in 0.7 s.
- **Error messages name things.** `arity mismatch` is now `arity mismatch: f takes 2 arguments, given 1`, and argument type errors say `argument 2 of f: expected bytes, got int`.

## Gaps in the language and runtime, ranked

Ranked by how much they cost an agent writing an app like this one, cost being wrong code that slips through, plus time.

1. **Done: function summaries.** `(summary NAME f (params) r post)` proves a postcondition once; callers see `f` as an uninterpreted function constrained by its proved summaries, and the summary's hash joins their proof keys. Loops and opaque primitives are uninterpreted functions of their inputs. Original gap: **Proofs stopped at the first loop that builds a string.** A loop inside a `bytes` or `arr` element body, which is what JSON escaping, percent-decoding and any non-trivial renderer contain, puts the whole enclosing claim outside the fragment, even on branches the claim never reaches. Opaque primitives (`blake3`) do the same. So no property of `handle` is provable, though most of it is plain control flow. Fix: **function summaries**. Prove a postcondition of a callee once (for example "`json-str` returns bytes" or "`err` returns status s and leaves the db unchanged"), and at call sites encode the call as a fresh value constrained by that summary. Also encode opaque primitives as uninterpreted functions; the own solver rejects `declare-fun` with arguments today. This turns whole-route claims from impossible into routine.
2. **Partly done: relational proofs.** Loops and calls are now deterministic functions of their inputs, so two runs share them and non-interference claims like `app-profile-ignores-email` prove as ordinary claims. Still missing: aligning two runs of a loop over different inputs. Original gap: **No relational proofs.** "The public profile does not depend on the email" is a two-run property (non-interference). Loops are abstracted per occurrence, so two runs of the same code get unrelated oracles and equality cannot be proved. Fix: a `(prove-same ...)` form that encodes two copies with shared oracles for shared inputs (self-composition with loop alignment). This is the property class behind "no response leaks another user's data".
3. **Fixed: the database was bytes to bytes, so all the structure was hand-written.** The app had ten key prefixes, hand-written encoders and decoders, a name index and a follower mirror kept in step by hand, and counters in the database. Typed tables (`docs/tables.md`) now generate codecs, indexes maintained by `save`/`del`, unique checks that `case` must handle, rank-based pages, a `T.valid` invariant check and claims, and migrations rewrite tables between layouts. What remains: the composed app-level session claims dropped to bounded (gap 1 again), and foreign keys/cascades.
4. **Done: `(flat n i piece)`** concatenates n pieces in one pass (O(total)), and JSON escaping and percent-decoding in the app use it. Still missing: `(cat a b ...)`. Original gap: **No linear way to build output.** There is no builder and no variadic concat. JSON escaping and percent-decoding are O(n²) (each output byte re-scans or binary-searches the input), and every response is nested `bytes.concat`. Fix: a primitive `(cat a b ...)` and `(join (arr bytes) sep)`, plus a `(flat n i body)` form whose element is bytes, so escaping is one pass. Without loops in element bodies, this also helps gap 1.
5. **Done: JSON values and a reader** (`lib/json.pure`, `docs/web.md`): sealed `json` values are well-formed by construction, and a strict validator plus index-based readers parse request bodies. Still missing: deriving `(json R x)` from a record. Was: **No JSON value or encoder.** The first draft emitted `{{"id":1},{"name":"ada"}}`, which is not JSON, and the tests asserted those exact bytes, so they passed. Fix: derive `(json R x)` from a record's field names and types (strings escaped, ints formatted), and a JSON parser to records for request bodies. Agents should never write JSON by concatenation.
6. **Tests say only `=> 0`.** A failing test that is a chain of `and`s does not say which conjunct failed or what the values were. Debugging needed a throwaway `def` and `pure run`. Fix: `(expect-eq a b)` and `(expect cond label)` forms that report both values, and a request-sequence test form that threads the db (each test here threads it by hand with `after`).
7. **At most 6 parameters.** The request helper `call` needed 7 and had to pack the query into the path. Fix: pass extra arguments on the stack, or in a record by convention. Done (December 2026): parameters 6 on travel in a generated record (`examples/wide.pure`).
8. **Loops over database ranges are awkward.** "For each follower" is a `while` bounded by `(db-count d)`, a cursor record and a prefix test. Fix: `(db-fold d lo hi k v acc init body)`. It would also give the read-set logger and the SMT encoding one precise range instead of a chain of `db-next` calls.
9. **Proof workflow.** Verdicts are not cached on disk, so every `pure prove` re-proves everything it loads (`PURE_PROVE_ONLY` is a stopgap). Cache verdicts by the claim's Merkle hash in `$PURE_CACHE`, like code, and `make prove` becomes incremental. The own solver also blows up on array-heavy claims that Z3 does in under a second (above).
10. **Done: keys and config.** `pure serve --key NAME=FILE` and `(mac name msg)` sign with a key that never becomes a value (`docs/web.md`); `--config FILE` (repeatable, base then environment) fills a typed config record that entries take as their last parameter, refusing missing and unknown settings (`docs/jobs.md`). API credentials for outgoing calls are `--sign`. Was: **Secrets and config.** No way to pass a signing key or an API key to a handler.
11. **Password hashing is not memory-hard.** 1,000 BLAKE3 rounds is a stopgap. Add argon2id as a primitive. (A constant-time compare is done: `bytes.ct-eq`, `session.eq32`.)
12. **HTTP surface.** No chunked request bodies. Done since: multipart forms and spooled bodies over 1 MiB (`docs/storage.md`), several headers of one name (`Set-Cookie`), cookie helpers, linear percent-decoding and forms in `framework/http.pure`.

## Rails parity: what a typical Rails app relies on

For the gaps specific to hosting Crux, Nat's production Rails app, see `docs/crux-gaps.md`.

Status: **done** (usable now), **partial** (possible but missing pieces an app needs), **missing**. Rank orders the missing and partial items by how soon a typical app needs them and how much else depends on them. Start threads in rank order.

| Rank | Rails feature | Pure today | Status | What is needed |
|---|---|---|---|---|
| 1 | ActiveRecord models, associations, validations | typed tables (`docs/tables.md`): derived codecs, unique and secondary indexes kept in step, has-many as index or composite-key ranges, pages, `T.valid`, generated claims; validations as `(check ...)` clauses (length, range, presence, character sets, functions, db-reading functions), enforced by every save as an `invalid` variant the handler must `case`, checked on every stored row by `T.valid`, with a `save-checks` claim | partial | Foreign keys and cascading deletes (a `references` clause generating a `fn-db` check, the cascade and a claim), natural bytes keys, all failing rules at once (save reports the first) |
| 2 | Migrations / schema changes | `(migration M (from A) (to B) (via F))` with total row functions, layout stamps in the db (so backups carry them), `pure migrate` (one durable transaction, `T.valid` before commit), `pure serve` refusing mismatched layouts | partial | Batched online migrations for tables past ~1M rows (one arena-bounded transaction today), editing tables in `pure session` |
| 3 | ERB / HTML views, partials, layouts, escaping | `framework/html.pure`: sealed `html`, escaping by construction (no raw HTML), partials and layouts as functions, linear joins | done (first cut) | A template form compiled to Pure with HTML escaping by default (the type of raw HTML differs from text), linear output (gap 4), partials as ordinary functions |
| 4 | JSON rendering (jbuilder, `render json:`) and params parsing | `lib/json.pure` encoder and validating reader; `http.form` | partial (no derived encoders or record decoding) | Derived `json` encoders from records; JSON and form parsers to records in `lib/`, in the runtime where speed matters |
| 5 | Sessions, cookies, CSRF, `has_secure_password`, auth | `framework/session.pure`: cookies, HMAC-signed cookie sessions (key held by the runtime), masked CSRF tokens checked before routing | partial (argon2id, key rotation, encrypted cookies missing) | Cookie parse/serialise helpers, several `Set-Cookie` headers, signed cookies (HMAC primitive + secret from config), CSRF tokens, argon2id |
| 6 | Background jobs (ActiveJob, Sidekiq), cron | `--tick FN` runs a transaction on a timer and after commits, with an outbox for contract calls; `lib/jobs.pure`: durable queue in the db (enqueue in the request's transaction, leases, retries with backoff, dead set, recurring jobs, cron-style slots); job kinds are the app's sum with a derived `(codec S)` (stable hashed ids, `case` over every kind, a changed shape decodes as unknown); the feed app sweeps sessions hourly | done (first cut) | Ticking on every worker, priorities and named queues |
| 7 | Credentials, config, environments | `--config` files (base + environment) into a typed record, refused when incomplete or misspelt; secrets only as `--key` / `--sign`, never values | done (first cut) | Key rotation; encrypted credentials files if deployments want them in the repo |
| 8 | Routing (`routes.rb`, resources, path helpers) | by hand: `classify` to a sum type | partial | A route table form that generates the classifier, the route sum and path builders, with an exhaustiveness and auth claim generated per route |
| 9 | Logging, request IDs, error reporting | server prints nothing per request; handlers cannot log | missing | Structured access log by the runtime (route, status, µs, db commit seq); handlers return log lines as a response field, so they stay pure; trap reports with the request |
| 10 | Mailers (ActionMailer) | `framework/mailer.pure`: mail through a job and the Gmail contract, enqueued in the same transaction, at most once (proved), retried only when certainly not sent; the feed app sends a welcome mail per signup | done (first cut) | HTML and multipart mail via `framework/html.pure`; an SMTP or SES contract; previews |
| 11 | File uploads and storage (ActiveStorage) | bodies over 1 MiB spooled to disk by the host (never in memory), blob references outside the B+tree, `framework/multipart.pure`, `framework/storage.pure`: files in S3 by background job, direct uploads through presigned PUTs, owner-only access (proved), signed expiring links, type sniffing and image size, attachments; the feed app has avatars and private files (`docs/storage.md`) | done (first cut) | Variants (thumbnails); S3 multipart upload for objects over a few hundred MB (the PUT reads the blob into memory); other services; purging unattached files |
| 12 | Time zones, dates, i18n | `lib/time.pure` (calendar, durations, calendar steps, strftime, ISO 8601 and HTTP-date parsing), `lib/tz.pure` over tzdata 2026e pinned in the repo as data (`lib/tzdata.pure`, generated by `tools/tzgen.py`; 496 zones, POSIX rules after the last transition, gaps and overlaps resolved as Rails does) (`docs/time.md`); `framework/i18n.pure`: catalogs as a sum of keys with one function per locale (a missing key does not compile), `%N` templates interpolated through `html`, CLDR plural rules, `Accept-Language`/param/cookie locale, localized dates, numbers and time in words for 7 locales (`docs/i18n.md`); the feed's pages are English and French, posts show on the viewer's clock, JSON has ISO 8601 `created_at` | done (first cut) | Rails' friendly zone names, fractional plurals, currency formats, a locale on pushed fragments |
| 13 | Caching (fragment, low-level, HTTP) | `(cached NAME F)`: `pure serve` caches F by the bytes of its (int and bytes, never db) arguments, so a hit is exactly the call and nothing is ever invalidated (`docs/caching.md`); `http.fresh`: ETag from a hash of the body, 304 when it matches; the feed caches post JSON and HTML fragments (2.8x on a post listing) | done (first cut) | Whole GET handlers cached by read set and commit (needs recent write sets in shared memory), a cache shared across workers, cache-control helpers |
| 14 | WebSockets / ActionCable, SSE | connection `state`, `topics`, `notify` and `--push` in the host; `framework/websocket.pure` (RFC 6455 in Pure) and `framework/live.pure` (channels, subscriptions with cursors, session re-checked on every push); the feed pushes each new post to followers' sockets as it commits, and the page prepends it (`docs/live.md`) | done (first cut) | Server heartbeats (a per-connection timer hook), an SSE helper, fragmented and binary messages, pub/sub across several servers |
| 15 | Asset pipeline, JS, CSS (Propshaft, importmap) | none | missing | Static file serving with content-hashed names; precompiled assets embedded at build time |
| 16 | Rate limiting, CORS, security headers | by hand | missing | Middleware as functions around `handle`; rate counters in the db or in worker memory |
| 17 | Console, runner, seeds, admin | `pure run` on a fixed program; fixtures as data | partial | `pure console --db DIR` to evaluate expressions against a live snapshot; seeds as fixtures |
| - | Tests (unit, request, system) | request tests with exact selection and proofs | done (system tests missing) | `expect-eq` and request sequences (gap 6); browser tests later |
| - | Server, deployment, backups | `pure serve`, multi-worker durable db, systemd units, `pure backup` | done | TLS termination stays with a proxy for now |
| - | Pagination | `db-prev`/`db-next` keyset pages, `db-rank`/`db-nth` for counts and page n | done | |
