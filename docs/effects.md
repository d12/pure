# Outgoing calls through contracts

Status: the core is implemented, including non-blocking calls, keep-alive pools, an in-tree TLS 1.3 client and AWS SigV4 / OAuth 2 signing. The `contract` form is checked by the compiler. `pure serve` runs flow handlers and makes their HTTP calls, molding each response into the contract's outcome sum and logging nonconforming responses as Pure fixtures. Tests, selection and proofs need no new machinery. `examples/effects.pure` is a document service that keeps its files in a fake S3-like store (`examples/objstore.pure`), and `examples/effects.edits` walks through edits to it. Sections marked *designed* are not built yet.

## The problem

Exact test selection rests on one fact: a test's result is a function of the code it executed (`docs/design.md`). A call to S3 or the Gmail API breaks that, because the result also depends on the state of a system the program does not control. There are two conventional answers, and both lose something:

- **Mocks and stubs** make tests deterministic. But the mock is a second, hand-written model of the service, nothing ties it to the code's handling of real responses, and nothing tells you which responses the code was never tested against.
- **Recorded responses (VCR)** are real, but they cover only what happened to be recorded, and when they go stale nobody notices.

Neither says what the program does with a response nobody anticipated, and neither gives proofs anything to quantify over.

## The idea

Nat's framing, made concrete: every integration declares a **contract**, which is the closed set of outcomes the program may observe from one kind of call. That set always includes an explicit `nonconforming` outcome for anything the service does that the contract does not describe. A thin **mold** turns raw responses into that shape. Code never sees a raw response, only an outcome.

Three choices make this fit the rest of Pure:

1. **Code performs no I/O.** A handler does not call S3. It returns the call it wants made, as data, together with its state. The runtime makes the call and hands the outcome back to the handler as a value. So every definition stays a pure function and every test stays a function of the code it ran.
2. **An outcome is an ordinary sum type.** `case` is exhaustive, so every branch is handled. A `prove` parameter of a sum type ranges over every variant, so a proof covers every possible outcome, including `nonconforming`.
3. **The mold is ordinary Pure code.** It is a total function from a raw response record to the outcome sum. It is tested on raw responses like any function, and it is the only code that ever sees bytes from outside.

The result is that external calls add no new kind of test and no new selection rule. They add one kind of definition, and one place in the runtime where the outside world enters.

## The language surface

```
(contract C REQ OUT MOLD)
```

- `REQ` is a record: the outgoing request. The runtime binds its fields by name to HTTP (the outgoing transport is the core's one protocol exception, `docs/architecture.md`). The bytes fields `method`, `path`, `query` and `body` form the request line and body. The int field `timeout-ms` sets the send and receive timeout (default 5000). Every other non-empty bytes field is sent as a header of that name.
- `OUT` is a sum: the outcomes. It **must** have a variant named `nonconforming`.
- `MOLD` is a function `(def m ((r RAW)) OUT ...)`, where `RAW` is a record the program declares and the runtime fills by field name. The int field `transport` gets 0 if a response arrived, 1 if the connection failed (nothing was sent), 2 if the call timed out after sending (the call may have taken effect), 3 if the connection broke or the reply was not HTTP, and 4 if a public endpoint's origin was refused before anything was sent (below, Calls to addresses from data). The int field `status` gets the HTTP status, the bytes field `body` gets the body, and every other bytes field gets the response header of that name (empty if absent). So a contract that needs `ETag` or `Location` declares an `etag` or `location` field, and the runtime parses nothing else.

Example, from `examples/effects.pure`:

```
(rec store.req (method bytes) (path bytes) (query bytes) (body bytes) (timeout-ms int))
(rec store.raw (transport int) (status int) (body bytes) (location bytes))
(sum store.put-out (stored) (throttled) (moved (to bytes)) (denied (status int)) (unreachable (transport int))
  (nonconforming (status int) (body bytes)))
(def store.put-mold ((r store.raw)) store.put-out ...)   ; 200/204 stored, 503/429 throttled, 3xx with a location moved, ...
(contract store.put store.req store.put-out store.put-mold)
```

The Gmail send contract (`lib/gmail.pure`, below) is a send that is not idempotent, so its outcome sum separates "certainly not sent" from "may have been sent". Its first sketch:

```
(sum gmail.send-out (sent (id bytes)) (rejected (reason bytes)) (rate-limited) (auth-expired)
  (not-sent (transport int))          ; transport 1: nothing left the machine, safe to retry
  (maybe-sent (transport int))        ; transport 2 or 3: the program must not blindly resend
  (nonconforming (status int) (body bytes)))
```

The compiler cannot make a program retry safely, but it can make the program unable to ignore the difference: both variants must be handled by every `case`.

### Flows: handlers that make calls

A flow handler is one step function over two sums the program declares:

```
(sum event (start (x http.in))
           (store.put (st put-st) (o store.put-out))
           (store.get (st get-st) (o store.get-out)))
(sum next  (reply (res http.response))
           (store.put (st put-st) (call store.req))
           (store.get (st get-st) (call store.req)))
(def step ((ev event)) next ...)
(sum wire  (reply (o http.out)) (store.put (st put-st) (call store.req)) (store.get (st get-st) (call store.req)))
(def main ((ev event)) wire ...)   ; step, with the reply rendered by the web framework
```

- `event` has `(start (x I))` and the host's entry sum has `(reply (o O))`, where `I` and `O` are the host's input and output records, bound by name (`docs/architecture.md`). With the web framework, `I` is `http.in` (one whole request, found by `--frame http.framer`) and `O` is `http.out`. The program keeps its own `next`, whose reply is an `http.response` value, so tests and proofs see responses. `main` maps `next` to `wire` with `http.send`.
- Every other variant of `next` is named after a contract and holds the flow's state and the outgoing request. `event` has a variant with the same name, holding the same state type and that contract's outcome.

The runtime calls the entry on `(start x)`. When the result is a `reply`, it answers. When the result is a contract variant, it makes the call, runs the mold, and calls `step` again with `(C st outcome)`. There are no closures. The flow's state is a value of a type the program declares, so a multi-step flow is a state machine: `examples/effects.pure` copies a document with a get followed by a put, and retries throttled puts.

`pure serve` checks the shape at startup and refuses a variant that names no contract, has the wrong field types, or has no endpoint:

```
pure serve lib/bytes.pure framework/http.pure examples/objstore.pure main --frame http.framer --port 9001
pure serve lib/bytes.pure framework/http.pure examples/effects.pure main --frame http.framer --trap http.trap --port 8080 --endpoint store=127.0.0.1:9001 [--violations FILE] [--max-steps N]
```

`--endpoint NAME=HOST:PORT` binds a contract, or every contract whose name starts with `NAME.`, to a service (NAME may itself contain dots, as in `oidc.apple`; the longest matching NAME wins). Addresses are deployment configuration, not code, so the same program runs against a fake store in development and the real one in production.

## What is enforced

- **There is no other way out.** Pure has no I/O primitive, so a program can only reach another service by returning a contract variant from a flow step. The runtime makes only calls that a `contract` declares, and it hands back only that contract's mold output.
- **The contract is well formed** (`typecheck_contract` in `src/types.c`): the request is a record, the outcome is a sum with a `nonconforming` variant, and the mold is a one-parameter function from a record to exactly that sum. A contract is a definition in the store whose dependencies are those three. An edit that breaks it, such as dropping `nonconforming` or changing the mold's result type, is rejected atomically and leaves the store unchanged.
- **Every outcome is handled.** `case` must have one arm per variant. Adding an outcome to a contract re-checks every user, so the edit is rejected until every `case` over it handles the new variant (`examples/effects.edits`, edit 2).
- **Every response becomes an outcome.** The mold is total like all Pure code, so any raw response, including a transport failure, maps to exactly one variant. The runtime adds nothing a mold did not produce.
- **Flows end.** The runtime stops a flow after `--max-steps` steps (default 16) and answers 500, a resource limit like arena exhaustion. Within the program, a bound is a provable property of the state: `put-retries-bounded` below proves that every retry raises the attempt counter and that none happens at attempt 3 or later.

## Tests

There are three layers. The first two are ordinary Pure tests.

1. **Flow tests feed outcomes as values.** `(step (make event store.put st (make store.put-out throttled)))` is a pure call, so a test checks exactly what the program does with a throttle at attempt 1, with no service and no mock. Multi-step flows are tested by chaining steps (`flow-copy`). A test can construct any outcome, including ones that are hard to produce live, such as a timeout after sending or a nonconforming reply.
2. **Mold tests feed raw responses.** `(store.put-mold (new store.raw 0 503 "SlowDown" ""))` checks the mapping from what the service sends to what the program sees. These are where recorded traffic belongs.
3. **Live probes** *(designed)*: a `(probe name C request)` form that `pure probe` runs against a real endpoint, reporting the outcome variant each probe observed. Probes depend on the outside world, so they are not tests and are never selected. They run on a schedule, and a probe whose variant changes is reported as drift.

### Nonconforming responses become fixtures

When a mold answers `nonconforming` in production, the runtime appends the raw response to the violation log as Pure source:

```
; contract store.get: the mold answered nonconforming (pure serve, unix time 1797180478)
(new store.raw 0 418 "I'm a teapot" "")
```

That line pastes directly into a mold test (`fixture-teapot` in `examples/effects.pure` came from it). This closes the loop on drift. The service does something new, the program handles it safely (every `nonconforming` arm), the log says exactly what happened, and an agent either widens the mold to an existing outcome or adds a new outcome variant. Exhaustiveness then forces every flow to handle the new variant, and selection reruns exactly the tests that can see the change.

## Selection

The rule does not change: a test reruns if and only if a definition in its trace changed. This is still sound, because tests are still pure functions of the code they ran. The outcome a flow test feeds is a constant in its body, and the raw response a mold test feeds is too. What the contract structure adds is that the traces fall along the contract's seams:

| Edit | Tests that rerun |
|---|---|
| The mold (the service's error mapping changed) | Only the tests that ran the mold, which means the mold tests. Flow tests feed outcomes directly, so a mold edit cannot change them. In `effects.edits`, edit 1 reran 5 of 33 tests. |
| The flow's handling of one outcome | The tests whose traces include that definition. In edit 4, a retry limit change reran 2 of 33, and one of them now fails, as it should. |
| A new outcome variant | Rejected until every `case` handles it. Once accepted, the tests that ran code depending on the sum's layout rerun, which is the same record rule as everywhere else. |
| The live service starts behaving differently | No code changed, so nothing reruns. A probe or the violation log reports it, and the fix is an edit to the mold or the contract, which selects as above. |

Nat asked whether we can follow each branch to find exactly which tests are implicated. Today the trace is per definition, which is sound but coarser than per branch: a test that ran `after-put` through its `stored` arm is selected when the `throttled` arm changes. *Designed:* per-arm trace marks (one byte store at each `case` arm, set in traced builds only) would make the unit of selection a branch. The soundness argument stays the same, because the arm's code is then a definition-like unit with its own hash. The session's full-rerun check is how that refinement gets verified before it is trusted.

### Coverage of outcomes *(designed)*

Proofs cover every outcome for the properties they state, but tests are examples. A `pure test --contracts` report would list, for each contract outcome variant, the tests that fed it to a flow step and the proofs whose parameters range over it, and flag variants with neither. This needs runtime marks on `make` of a contract outcome inside tests, which are a traced-build-only change like the arm marks above.

## Proofs

A `prove` parameter of a sum type is a free tag that chooses among canonically built variants (`docs/design.md`). So a claim over `(o store.put-out)` holds for every outcome the store could ever produce, `nonconforming` included. That is what "prove correctness when external services are in play" means here: the claim quantifies over the contract instead of over the service. From `examples/effects.pure`, with the sandbox Xeon and Z3:

| claim | meaning | time |
|---|---|---:|
| `put-never-500` | after a put, for every state and outcome, the flow either retries or answers 201, 502, 503 or 504 | 97 ms |
| `put-retries-bounded` | every retry raises the attempt by one, and none happens at attempt 3 or later, so a flow makes at most 3 puts | 501 ms |
| `put-nonconforming-is-502` | any nonconforming reply, whatever its status and body, becomes a 502 | 6 ms |
| `get-never-500` | after a get, for every state and outcome, a 200, 404, 502, 503 or 504, or the copy's put | 31 ms |
| `mold-put-transport` | any transport failure molds to `unreachable` | 4 ms |
| `mold-put-2xx` | a 200 molds to `stored` | 1 ms |
| `wrong-5xx-is-throttled` | deliberately false; refuted with status 512, confirmed on the machine code | 28 ms |

These are the properties mocks cannot give: "no response from S3 can make this endpoint return 500" and "this flow cannot retry forever" hold for every response, not for the ones someone wrote down.

Two encoding limits surfaced. A call to a zero-argument function (`(max-attempts)`) was emitted as `(f)`, which SMT-LIB rejects, so every claim that reached one failed. That is fixed in `src/smt.c` by emitting the bare constant. And Z3 answers `unknown`, with reason "incomplete (theory array)", to satisfiable queries whose free parameters are sums or records with bytes fields, because canonical bytes are lambdas inside datatypes. Proofs (`unsat`) over such parameters work, as the table shows, but a false claim over them is reported as `unknown` instead of refuted. That is why the `wrong-` claim takes an int and builds the record itself. The own solver's planned array support (`docs/design.md`, step 7) is the fix.

## Retries, timeouts, multi-step and failure

- **Timeouts** are a request field (`timeout-ms`) and an outcome (transport 2). A timeout is never an exception: it is a variant the flow must handle.
- **Retries** are program logic over the state: `put-st` carries an attempt counter, and the bound is proved. *Designed:* a `delay-ms` request field for backoff, which the runtime honours before sending without blocking other requests (see below).
- **Idempotency** is the contract's job, not the runtime's. A contract for a non-idempotent call separates `not-sent` (transport 1) from `maybe-sent` (transport 2 or 3), as in the Gmail example above. A flow that must retry a `maybe-sent` call carries an idempotency key in its state and sends it as a header field of the request record.
- **Multi-step flows** are state machines whose state is a value, which has a consequence worth building on. *Designed:* a suspended flow is a pair (state, pending call), so it can be written to the database and resumed after a crash or a deploy. That is durable execution, in the style of Temporal, with no replay machinery, because there is nothing to replay: the state is explicit.
- **Fan-out** *(designed)*: a `next` variant whose call field is an `(arr REQ)`, answered by an event holding an `(arr OUT)` in the same order, so independent calls run concurrently and the step still sees plain values.
- **Database and calls together**: built for timed work. A `--tick` step takes and returns a `db` and may return a call; the host makes its commit durable before the call leaves (an outbox), and feeds the outcome back as an event. A job queue (`lib/jobs.pure`) and mailers (`framework/mailer.pure`) are built on it, so a crash between commit and call shows up as an interrupted job instead of a lost or doubled call (`docs/jobs.md`). A request flow can too: an entry `(def main ((d db) (ev E)) T ...)`, with `T` a record of `(db db)` and `(next N)` (`N` as in any flow: `reply` and contract variants), runs every step as a transaction of its own on a pinned snapshot, like a `--tick` step (rebased or rerun serially on a conflict). Before a call leaves, everything the flow has committed is durable (the outbox), and the reply waits for the commits of every step, so a client never sees an answer the database could lose. A trap ends the flow with 500; the steps before it stay committed, so a flow that records `pending` before its call and `archived`/`failed` after it leaves an honest record whatever happens in between. `examples/orders.pure` saves an order as pending, archives a copy in another service and records the outcome, in one request: tested step by step, `orders-outcome-replies` proved for every db and outcome, and run live against `examples/objstore.pure` (201 when archived, 502 and `failed` when the archive refuses or is down, state kept across a restart).

## Runtime

`src/host.c`, flow section (the outgoing transport is `src/client.c`; why it is in the core is in `docs/architecture.md`). For each step, the runtime calls the step's production code. If the result is a contract variant, the runtime builds the HTTP/1.1 request from the request record (CR and LF in values are replaced, so a field cannot inject a header), connects with the timeout, sends, reads to EOF (`connection: close`), checks `content-length`, fills the raw record in the arena, calls the mold's code, logs a `nonconforming` result, and builds the next event. Everything is in the request's arena, so a flow allocates nothing that outlives the request, as before. A trap anywhere in a flow answers 500 and commits nothing.

### Non-blocking calls, connection pools and TLS

Calls do not block (`src/client.c`). A flow that returns a call **parks**: the call's connection joins the worker's epoll loop and the worker serves other requests until the response arrives. The flow's state, request and outcome are values in its own slice of the arena (256 slices of 512 MB of address space per worker; pages a big answer touched go back when it is done), so parking copies nothing. Calls that are not flows (requests when only `--tick` makes calls, `--push`, a trap answered outside a flow) start at the bottom of the arena, so flows take slices above them: slot 0 stays free when every request is a flow, the lower half when only ticks are. (Before this, a tick parked on a call in slot 0 had its state overwritten by plain requests served meanwhile, so the outcome found its job gone and the job sat until its lease ran out; `tests/billing.sh` caught it.) A connection whose flow is parked holds its later pipelined requests until the flow answers, so responses stay in order; with all 256 slices in use a worker answers 503. Connections are kept alive and pooled per endpoint (idle ones are dropped after 4 s or when the server closes them). A pooled connection the server had already closed is replayed once on a fresh one for idempotent methods (GET, HEAD, PUT, DELETE), only when no response byte arrived; a POST on such a connection reports transport 3, because it may have been processed. Responses are framed by content-length, chunked encoding or EOF; 1xx interim responses are skipped. Timeouts are per call (`timeout-ms`): transport 1 if no request byte had been sent (still connecting or in the TLS handshake), else 2. The client ACKs at once after sending a request and before each read (`os_quickack`, Linux's `TCP_QUICKACK`). A server that writes a response's head and body in two small sends (Python's `http.server`, so the stand-ins in `tests/`) holds the body under Nagle until the head is ACKed, and the delayed ACK made that 40 ms per call on a kept connection. Before this, `GET /receipts/r1` in `tests/services.sh`, one S3 call, took 52 ms; it now takes 5.6 ms. That was 50 requests in 2.60 s, now 0.28 s; requests that make no call take 4.5 ms.

`--endpoint NAME=https://HOST[:PORT]` makes the endpoint TLS (`NAME=HOST:PORT` and `http://` stay plain). The TLS 1.3 client is in-tree (`src/tls.c` over `src/crypto.c`), with no dependency, in keeping with the rest of the toolchain: SHA-256/384/512, HMAC, HKDF, AES-128-GCM in the hardware AES unit (AES-NI, or the Armv8 crypto extension that Graviton and M2 have) with GHASH by PCLMUL on x86 and constant-time integer multiplies elsewhere, X25519 key exchange, and certificate verification (RSA PKCS#1 v1.5 and PSS, ECDSA on P-256 and P-384) to a PEM trust store (`--ca FILE`, else `$SSL_CERT_FILE`, else the system bundle), with the host name checked against subjectAltName and every certificate's validity against the clock. It speaks only TLS 1.3 with `TLS_AES_128_GCM_SHA256`, the suite every TLS 1.3 server must offer; S3 serves TLS 1.3 on every endpoint and Google APIs do too. Choosing this over vendoring BearSSL or linking OpenSSL: about 600 dense lines that one can audit end to end, nothing a server can negotiate down, and the engine does no I/O (bytes in, bytes out), so the same code drives the epoll client and the blocking one. `make tls-check` checks it against published vectors (FIPS 180, RFC 4231, RFC 5869, the GCM specification, RFC 7748, the S3 SigV4 example) and `tests/tls-interop.sh` against OpenSSL 3.5 servers with RSA-2048, RSA-4096, ECDSA P-256 and P-384 chains, and that it refuses a wrong host name, an untrusted root and an expired certificate. It also completes handshakes through the sandbox's egress proxy (a different TLS stack).

Not supported: TLS 1.2-only servers, a server that insists on a key exchange group other than X25519 (a HelloRetryRequest fails the handshake as transport 1, since nothing was sent), client certificates, session resumption, revocation checks and name constraints.

### Signing

`--sign NAME=aws4:REGION:SERVICE` signs every call to endpoint NAME with AWS Signature Version 4 (`src/sign.c`), from `AWS_ACCESS_KEY_ID`, `AWS_SECRET_ACCESS_KEY` and optional `AWS_SESSION_TOKEN`. `--sign NAME=bearer:ENVVAR` sends a fixed bearer token, `--sign NAME=header:HEADER:ENVVAR` a fixed token in a header of its own (Postmark's `X-Postmark-Server-Token`), `--sign NAME=form:FIELD:ENVVAR` a fixed secret appended to a form-encoded body as `FIELD=...` (Turnstile's `secret`; `lib/turnstile.pure`), `--sign NAME=json:FIELD:ENVVAR` a fixed secret added to a JSON object body as `"FIELD":"..."` (a password a sign-in call takes), and `--sign NAME=gcp-sa:FILE[:SCOPE]` does the same from a Google service account (an RS256 JWT exchanged at the account's `token_uri`; below, Webhooks, Web Push and FCM). `--sign NAME=oauth2:TOKEN_URL` refreshes an OAuth 2 access token (Google's is `https://oauth2.googleapis.com/token`) from `OAUTH_CLIENT_ID`, `OAUTH_CLIENT_SECRET` and `OAUTH_REFRESH_TOKEN`, a minute before it expires. `oauth2-basic:TOKEN_URL` does the same for a service that wants the client id and secret in an `Authorization: Basic` header instead of the form (Reddit); `OAUTH_USER_AGENT`, when set, is the `User-Agent` of the refresh (either kind). The refresh is a blocking call, at most about once an hour per worker. Two endpoints can be two accounts: endpoint `gmail.second` reads `OAUTH_REFRESH_TOKEN_GMAIL_SECOND` (and the same for `OAUTH_CLIENT_ID`, `OAUTH_CLIENT_SECRET`) before the plain name.

This reverses the earlier plan to sign in Pure. A signature needs the secret key and the current time, and neither may become a value: a key that is a value can reach a response, a logged fixture or a test, and a clock that is a value breaks the rule that a test is a function of the code it ran. Credentials are deployment configuration, like addresses, so the same program and the same tests run against a fake and against AWS. The program writes the path and query percent-encoded, as on the wire; the signer signs the headers it sends.

### Measurements

Sandbox Xeon, one worker per server, `build/http_load PORT /docs/a.txt 16 4`, everything on the same machine:

| path | req/s | p50 | p99 |
|---|---:|---:|---:|
| `GET /docs/a.txt` through the flow (one call, pooled keep-alive connection) | 44,800 | 0.34 ms | 0.64 ms |
| the same, before this change (blocking call, new connection each time) | 10,900 | 1.31 ms | 3.45 ms |
| the same object straight from `objstore.pure` | 74,300 | 0.20 ms | 0.46 ms |

Eight concurrent calls to an object the stand-in answers after 2 s, through one worker with a 2,000 ms `timeout-ms`, all time out together at 2.00 s (504), and a request for another document made meanwhile is answered in 46 ms (a new TLS connection, since the pooled one is busy). `tls-check` measures AES-128-GCM at 590 MB/s and X25519 at 95 µs on the Xeon (46 MB/s and 430 µs under qemu ARM64, which emulates the crypto instructions). A handshake with RSA-2048 verification takes about 2 ms.

## Real services: S3 and Gmail

Two contract libraries in Pure, and a service over both. The runtime does TLS and signing; the libraries do everything that is specific to the service, as ordinary code with tests and proofs.

- **`lib/codec.pure`**: percent-encoding (RFC 3986), base64url, and readers for the shapes the services answer with (`codec.json-str` gets the n-th `"key": "..."`, `codec.xml-text` the text of a tag). They are readers, not validating parsers: a mold that finds no field answers `nonconforming`, so a malformed answer is still an outcome.
- **`lib/s3.pure`**: `s3.put`, `s3.get` and `s3.delete`, with outcomes by what the program must do: `stored (etag)` / `found (body etag)` / `missing` / `deleted`; `exists` (412, from `s3.create-req`, which sends `If-None-Match: *` so a retried create cannot overwrite a newer write); `throttled` (503 SlowDown, 429); `server-error` (500, 503 ServiceUnavailable); `denied (code)` (403 with S3's error code); `wrong-region` (301, or 400 AuthorizationHeaderMalformed); `no-bucket`; `unreachable (transport)`; `nonconforming`. A 404 that names neither NoSuchKey nor NoSuchBucket is nonconforming. Requests take a path: `s3.path` percent-encodes any key, and `s3.plain-path` is for keys the program checked with `s3.plain-key`, which keeps the flow inside the proof fragment (the encoder loops inside a `bytes` body, which proofs cannot yet see into).
- **`lib/gmail.pure`**: `gmail.send` (`sent (id)`, `rejected (status reason)`, `rate-limited` (429, or 403 rateLimitExceeded / userRateLimitExceeded), `auth-expired`, `not-sent (transport)` for transport 1, `maybe-sent (transport status)` for transport 2 or 3 or any 5xx, `nonconforming`) and `gmail.list` (`listed (ids (arr bytes)) (next bytes)`, ...). `gmail.message` builds the RFC 5322 text with CR and LF replaced in the recipient and subject, so no argument can add a header such as `Bcc:`.
- **`examples/receipts.pure`**: `PUT /receipts/NAME` creates the object only if absent and then mails a notification; `GET` and `DELETE` read and remove it; `GET /inbox/WORD` lists sent messages. A send is retried only when it certainly did not leave (`not-sent`, `rate-limited`), never after `maybe-sent`.

Proofs, for every state and every outcome either service can produce (sandbox Xeon; the own solver answers the flow claims, Z3 the mold claims it leaves unknown):

| claim | meaning | time |
|---|---|---:|
| `notify-only-after-stored` | mail is sent only after S3 confirmed the receipt is stored | 1 ms |
| `maybe-sent-never-resent` | a message that may have gone out is never sent again | 0.2 ms |
| `sends-bounded` | every resend raises the attempt, none happens at attempt 3 or later | 14 ms |
| `put-never-500`, `send-never-500`, `get-never-500` | no answer from S3 or Gmail makes the service answer 500 | 1–6 ms |
| `s3-5xx-never-found`, `s3-200-get-found`, `s3-transport-unreachable` | mold properties over every raw response | 0.06–0.8 s |
| `gmail-5xx-maybe-sent`, `gmail-timeout-maybe-sent`, `gmail-no-response-not-sent` | the send mold keeps "not sent" and "may have been sent" apart for every body | 0.08–1.1 s |
| `gmail-clean-no-newline` | no byte of a cleaned header value is CR or LF | 1 ms |
| `wrong-not-sent-is-final` | deliberately false (a certain failure is retried); refuted | 6 ms |

`tests/services.sh` runs the service live against `tests/fakes.py`, HTTPS stand-ins for S3, Gmail and Google's token endpoint behind a private CA (no account or credential is involved). The S3 stand-in checks every SigV4 signature with botocore, an independent implementation, and the payload hash, as S3 does; it answers GETs with chunked bodies and has keys that throttle, time out, reset or answer 418. The run covers create, read, 409 on a second create, a throttle retried, a nonconforming answer logged as a fixture, a reset connection, delete, a Gmail send through a refreshed OAuth token, a listing, a revoked token (202, the receipt stored), and backups shipped to and fetched from the S3 stand-in (`docs/backup.md`). Nothing here has been run against AWS or Google themselves: that needs an account and is the first thing to do with real credentials (TLS interop with the real endpoints was checked only through the sandbox's re-terminating proxy).

## Calls to addresses from data

Some services are not one address but many, chosen by data: a webhook goes to the URL a user registered, a Web Push message to the push service the browser picked (`fcm.googleapis.com`, `updates.push.services.mozilla.com`, `web.push.apple.com`, ...). `--endpoint NAME=public` binds such contracts. Their request record has a field `(origin bytes)`, `https://HOST[:PORT]` (or `http://`), and the runtime reaches whatever host each request names. The rest of the contract machinery is unchanged: the program still returns the call as data, the mold still sees every answer.

Because users choose these addresses, the runtime guards them (`src/client.c`, "addresses that come from data"):

- **The origin must be well formed:** scheme, a host of letters, digits, `-` and `.` (IDNs as punycode), an optional port, nothing else. No userinfo, path or trailing dot; a host of digits and dots must be a dotted quad, so `0x7f.1` and `2130706433` are refused rather than read as loopback.
- **The address must be public.** The host is resolved (A records; the client is IPv4) and the call is refused if **any** answer is in 0/8, 10/8, 100.64/10, 127/8, 169.254/16, 172.16/12, 192.0.0/24, 192.0.2/24, 192.88.99/24, 192.168/16, 198.18/15, 198.51.100/24, 203.0.113/24, 224/4 or 240/4 (the IPv4 ranges Crux's `WebhookTarget` blocks, plus 192.88.99/24). `localhost` and `*.localhost` are loopback without asking DNS. `--allow-net CIDR` admits a range anyway (development, tests, an internal receiver).
- **No rebinding.** The connection goes to the exact address that was checked; there is no second lookup between the check and the connect. The answer is kept for its TTL (30 s to 5 min); pooled connections stay on their address.
- **Resolution does not block.** A new connection to a host whose answer expired first asks the name servers of `/etc/resolv.conf` over UDP from the serve loop (a 16-bit random id, every server at once, the first usable answer wins), so a slow or hostile name server delays only that call, bounded by its `timeout-ms`.
- **Redirects are never followed** (the client never does), so a 30x cannot lead a call into the private network.
- **A refused call is transport 4:** nothing was sent and retrying will not help. Molds map it to an outcome of their own (`refused` in `lib/webhooks.pure` and `lib/webpush.pure`), and the proofs `webhooks-refused-final` and `webpush-refused-not-retried` show such a job is never tried again.

Each host gets its own endpoint record, with its own keep-alive pool and the template's `--sign`, made on first use (at most 512 per worker; idle ones are reclaimed when the table fills). Concurrency per host is bounded by what can be in flight at all: 256 parked flows and `--jobs` ticks per worker. A program may send its own `authorization` header to any endpoint the runtime does not sign, which is how per-user OAuth tokens (Patreon) and VAPID go out.

## Webhooks, Web Push and FCM

Three libraries over public and fixed endpoints, each a contract with an outcome sum by what the program must do, a mold, tests and proofs. `examples/notify.pure` uses all three from one `--tick` worker, and `tests/push.sh` runs it live.

- **`lib/webhooks.pure`**: deliveries POST JSON with `webhook-signature: t=<unix s>,v1=<hex HMAC-SHA256 of "t.body">` under the registration's secret (Crux's and Stripe's scheme; the secret is the receiver's too, so it is a value, stored with the registration). Outcomes: `delivered` (2xx), `failed` (any other status: retried), `refused` (transport 4: dead at once), `unreachable`. `webhooks.after` records an attempt on the job: done, retried with `jobs.retry` backoff up to 4 attempts, or dead. At least once: a receiver that timed out may have processed it, so receivers deduplicate by `webhook-id`. An app with its own header names (Crux's `X-Crux-Signature`) declares its own request record and reuses `webhooks.out` and `webhooks.mold` in its own `contract`.
- **`lib/webpush.pure`**: RFC 8291 payload encryption and RFC 8292 VAPID, in Pure over value-key primitives (`p256-ecdh`, `p256-public`, `hmac-sha256`, `aes128gcm`). The sender's ephemeral key and salt are derived from the call's `entropy`, so the test `webpush-rfc8291-example` reproduces the RFC's example body byte for byte. The VAPID JWT is signed by `(sign "vapid" ...)`, ES256 under the key `--key vapid=FILE` holds (a P-256 PEM); `(webpush.app-key)` is the `applicationServerKey` for the page. Outcomes separate `gone` (404/410: delete the subscription), `too-large`, `rejected`, `rate-limited`, `server-error`, `refused`, `not-sent`, `maybe-sent`.
- **`lib/cloudflare.pure`**: Cloudflare Images, Stream and Browser Rendering over one request record (`tus-resumable`, `upload-length`, `upload-metadata` go as headers; the raw record's `location` and `content-type` come back), with `--endpoint cf=https://api.cloudflare.com --sign cf=bearer:CLOUDFLARE_KEY`. The mold answers `ok` with the JSON text of the envelope's `result`, or with the body itself when it is a file (a blob, a PDF, a JPEG); `missing` for 404 (a delete of something already gone is done: `cf.done`); `refused` for other 4xx (`cf.codes`, `cf.messages`); `unavailable` for no answer, 429 and 5xx (`cf.retry`). Signed image URLs and Stream webhook checks use `mac` with runtime-held keys (`--key cf-images=FILE`, written with `printf %s` so there is no newline). Multipart boundaries are derived from the parts' hash and changed until no part contains them; checked by parsing a generated upload with Python's `email` parser, and the signatures against Python's `hmac`.
- **`lib/stripe.pure`** (`docs/payments.md`): `stripe.read` and `stripe.write` over one request record with `idempotency-key` and `stripe-account` fields, sealed form parameters with nested keys, typed readers, `stripe.verify` for `Stripe-Signature`, and `stripe.events`, whose mold is the only maker of a (sealed) `stripe.event`. A write's `unknown` is retried byte for byte (`stripe.again`), so with its idempotency key it is the same write.
- **`lib/postmark.pure`** (`docs/mail.md`): `postmark.send` and `postmark.batch` with `inactive` (406) apart from `rejected`, `not-sent` apart from `maybe-sent`, and the webhook events; `framework/email.pure` delivers on it at most once.
- **`lib/fcm.pure`**: FCM HTTP v1 to a fixed endpoint signed `--sign fcm=gcp-sa:FILE[:SCOPE]`. The runtime reads the service-account JSON Google issues, signs an RS256 JWT (`rsa_pkcs1_sign`), exchanges it at `token_uri` (RFC 7523) and sends the access token as the bearer, refreshing a minute before expiry like `oauth2`; the key and token never become values. Outcomes: `sent (name)`, `gone` (404 UNREGISTERED, 403 SENDER_ID_MISMATCH), `rejected (status reason)`, `auth-expired`, `rate-limited`, `server-error`, `not-sent`, `maybe-sent`.

Claims, sandbox Xeon, own solver: `webhooks-2xx-delivered`, `webhooks-refused-only-policy`, `webhooks-refused-final`, `webhooks-delivered-final` (0.4–3 ms); `webpush-gone-final`, `webpush-refused-not-retried`, `webpush-2xx-delivered` (1–2 ms); `fcm-5xx-retried` (0.74 s), `fcm-transport-retried`; in the example, `notify-gone-push-removes` (a 410 deletes the subscription, for every database and job), `notify-delivered-leaves-queue`, `notify-final-not-requeued`; each library has a `wrong-` claim that is refuted.

`tests/push.sh` (needs Python's `cryptography`) serves `examples/notify.pure` with `--endpoint webhooks=public --endpoint webpush=public --allow-net 127.0.0.0/8` against `tests/push-fakes.py`, HTTPS stand-ins that check everything with independent code: the webhook signature with Python's `hmac`; the VAPID JWT (ES256 under the `k=` key, `aud` the push origin, `exp` ahead) and the encrypted body, decrypted with the subscription's private key through `cryptography`; the service account's RS256 assertion, its `iss`, `aud` and scope. It covers a delivered hook, a 500 retried and delivered, a push decrypted to the event's text, a 410 that removed the subscription, an FCM send through one exchanged token, an UNREGISTERED token removed, and five hooks refused: 10.1.2.3, 169.254.169.254, a name with no address (NXDOMAIN), a name whose DNS answer is in 240/4, and `0x7f.1`. Separately, a hook to `https://example.com/hook` resolved through the in-tree resolver, passed the policy and was answered (405) by the real server.

Costs (sandbox Xeon, `make tls-check`): ES256 signing 254 µs, P-256 ECDH 244 µs, RS256 (2048-bit) 20.7 ms (once an hour per worker for FCM). A Web Push message costs two P-256 multiplications (the ephemeral public key and the shared secret) and one signature, under a millisecond.

## Limits and next steps

- **Endpoints are IPv4.** Fixed endpoints are resolved at startup and again at most once a minute when a new connection is opened (a blocking lookup); public endpoints resolve without blocking (above). OAuth and service-account token refreshes are blocking calls, about once an hour per worker. The path is the request record's, so a base path prefix is the program's job.
- **AWS keys** come from the environment or the EC2 instance role (IMDSv2, refreshed before expiry; blocking, a few times a day).
- **No backoff delay between retries** yet (`delay-ms` is designed): a flow retrying a throttle retries at once.
- **No probes, outcome coverage report, per-arm traces, fan-out, backoff delay, or durable request flows (a parked request flow lives in its worker's memory, so a crash loses the wait, not the commits) yet** (designed above).
- **Refuting claims over sum or record parameters with bytes fields** needs the own solver's array support, because Z3 answers `unknown` there.
- **Only HTTP.** Other protocols (SMTP, a queue) would be the same shape: a request record, a raw record bound by field name, and a mold, with a different transport in the runtime.
