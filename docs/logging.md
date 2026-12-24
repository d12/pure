# Logging

Handlers can log. Any result the host reads may have a `(log bytes)` field. This covers an entry's output, a db flow's `reply`, a `--trap` or `--push` result, a `--frame` result, and a `--tick` result. The host writes those bytes once the call's answer is ready to leave (after the commit it reports is durable, so no line describes work that was never acknowledged), as they are, with a newline added if the value lacks one.

```
pure serve FILES ENTRY ... --log /var/log/app/requests.log --log-rate 1000
```

- **Where:** `--log FILE` is opened `O_APPEND` (the default is stderr). Each call's lines go out in one `write`, so lines from several workers never interleave.
- **Nothing added:** the host adds no prefix, timestamp or format. What a line says is decided by the program in Pure. That keeps request logs, audit events (sign-ins) and their format out of the core, as the language/framework line requires (`docs/architecture.md`). A line that wants the time reads the input's `now`.
- **Rate limit:** at most `--log-rate N` lines a second per worker (default 1000). Lines past that are counted, not written, and when the second turns over, one line says how many were dropped. A burst of errors cannot fill the disk or slow the event loop.
- **Size:** a single call writes at most 64 KB.
- **Silence:** `""` logs nothing, so a program decides which requests stay quiet. Crux's polled endpoints, for example, are Lograge's `ignore_actions`.

Logs are effects that the host performs, so tests see them as values. A test asserts on `(. R log (main x))` like any other field. That is how `lg-quiet-poll` checks that polling stays out of the log.

## The framework's access line

`framework/http.pure` adds:

| Name | What it does |
|---|---|
| `http.access-line req res` | Lograge's line in logfmt: `method=GET path=/climbs/12 status=200 bytes=8`. |
| `http.log-value v` | A logfmt value. Control bytes become spaces, so a request path cannot forge a second line. The value is quoted when it holds a space, `"`, `=` or `\`. |
| `http.lout`, `http.send-logged req res log` | An `http.out` with a `log` field. |
| `http.dblout`, `http.send-tx-logged req tx log` | The same for a database handler. |

`examples/logging.pure` logs each request with the user from a header, keeps `/poll` quiet, and has three tests.

## Checked

Run live with `--log FILE --log-rate 50` on the sandbox:

- A request with `x-user: ana b` logged `user="ana b"`.
- `/poll` logged nothing.
- 80 requests within one second wrote 50 lines, then `pure serve: 32 log lines dropped (over --log-rate 50 a second)`, then the next second's line.

## Time, peer and duration: `--log-format FN`

The host adds nothing to a line unless asked. `--log-format FN` names a formatter, `(def FN ((r R)) bytes ...)`, over a record the host fills by field name: `(log bytes)` the call's line, `(peer bytes)` the client's address, `(us int)` microseconds from the message's first byte to its answer being ready (the durable commit included), `(sent int)` bytes answered, `(now int)` wall-clock ms and `(worker int)`. Only the host knows how long a call took, so it hands that to Pure; the format stays the program's. `lib/log.pure` has one, `log.stamp`:

```
at=2026-12-14T05:40:34.380Z method=GET path=/hello status=429 bytes=18 ip=198.51.100.4 req=6dbd8ecf3cc552e4 peer=127.0.0.1 dur=0.019 sent=115
```

The host's own lines (a trap nobody answered, a tick that trapped, dropped lines) are logfmt too (`level=error source=host msg=trap error=arena entry=main at="NAME (FILE:LINE)" peer=...`: `at` is the definition that trapped, or that called the primitive that did) and go through the formatter. The health port reports `traps`, `log-lines` and `log-dropped`. `lib/log.pure` also builds logfmt for programs that are not web apps (`log.kv`, `log.kvi`, `log.ms`, `log.line`); its quoting escapes rather than replaces, and `log-esc-no-break` proves no value ends a line.

## The client's address

The input record may have `(peer bytes)`: the connection's peer address as text (an IPv4 address dotted, a v4-mapped one too; IPv6 as `inet_ntop` writes it; "" for ticks). Behind a proxy the client is named in a header, which is only believable when the peer is the proxy:

| Name | What it does |
|---|---|
| `lib/ip.pure` | IPv4 and IPv6 addresses as 16 bytes (v4-mapped), strict parsing, RFC 5952 formatting, CIDR ranges (`ip.ranges "173.245.48.0/20 2400:cb00::/32"`), `ip.in-any`, `ip.private`. Proved: a /128 range holds exactly its address; /0 holds all. |
| `ops.client-ip x r trusted header` (`framework/ops.pure`) | The peer, unless the peer is in `trusted`; then the header's address: for `x-forwarded-for` the rightmost entry that is not trusted, for a one-address header (`cf-connecting-ip`) its value. Garbage falls back to the peer. `ops-direct-peer-wins`: a client that connects directly gets its own address whatever it sends. |
| `ops.send`, `ops.send-tx` | `http.send-logged` with `http.access-line` plus `ip=` and `req=` (a request id from the call's entropy, also on its error report). |

## Rate limits

`lib/ratelimit.pure` keeps a fixed-window counter per name in the database, as Rack::Attack's throttle does: `(rate.hit d "ip:203.0.113.7" now 300 60000)` answers a `rate.verdict` (admitted, the count, ms until the window ends, the new db). It is part of the request's transaction, so every worker and server shares it and two racing hits are serialized by the commit. A refused hit writes nothing, so a flood costs no commits; an admitted one is a write. `rate.sweep` deletes names whose window has passed (a `--tick` job). `ops.too-many` answers 429 with `retry-after`. Proved for every database, name, time, limit and period:

- `rate-admit-counts-one`: an admitted hit adds exactly one to the window's count;
- `rate-never-over-limit`: after an admitted hit the count is at most the limit;
- `rate-refused-unchanged`: a refused hit changes no key;
- `rate-other-keys-unchanged`: no other key changes;
- `rate-retry-in-window`: the wait is within (0, period].

Together: a window admits at most `limit` hits however they interleave. A fixed window lets 2 × limit through across a boundary; halve the period for a tighter bound.

### In memory, for busy endpoints (`--limit NAME=N/MS`)

A limit in the database costs a commit per admitted request. For hot endpoints the host also counts in memory: `pure serve ... --limit ip=300/60000` declares a limit, the framer's result names what each message counts against in a `(limit bytes)` field (lines `NAME KEY`), and the entry's input gets `(limited bytes)`: "" when every limit admitted it, else `NAME MS` with the time until that window ends. The entry decides the answer, so it stays a function of its input and a test passes `"ip 1500"`. `framework/ops.pure` has the pieces: `ops.frame-by-ip` (`http.framer` plus `ip CLIENT`, the address from `ops.client-ip`), `ops.limited`, `ops.limited-response` (429 with `retry-after`). The health port counts refusals (`limited N`).

The framer has no database, so it can't know that a request comes from a staff account or carries a valid key. An entry that decides a message shouldn't count names the limits, separated by spaces, in `(uncount bytes)` in its output record (or in a db flow's result record, beside `next`, so it holds even while a call is out), and the host gives back the hits that message made on them. The entry also ignores `limited` for such a request.

Counters are a 65,536-slot table mapped before the fork and updated by compare-and-swap, so workers never lock. A key probes 8 slots; when all hold other live keys it evicts the one with the oldest window, which can only admit more, never refuse a client under its limit. Counts are per machine: with several servers each counts its own share, and `lib/ratelimit.pure` remains the global, transactional limiter.

Sandbox Xeon, one worker, `build/http_load PORT /x 16 5`, a handler that returns `hi` after the check, every request from one client: the db limiter (a commit per request, group-committed) 44,700 req/s, p50 328 µs; the in-memory limiter 65,900 req/s, p50 225 µs.

## CORS

`framework/cors.pure`: a `cors.policy` (exact origins or `*`, methods, headers, max-age, credentials, exposed headers); `cors.preflight r`, `cors.answer` (the 204 for a preflight), `cors.apply` (an actual response). A disallowed origin gets no CORS headers, only `vary: origin`. Proved over the decision: `*` never goes out with credentials (such a policy allows nothing), an origin is echoed only when listed, no `Origin` means no headers.

## Error reports and Sentry

- **Why a call trapped.** The input record may have `(error bytes)`, filled for `--trap` calls: `arena` (out of arena), `fault`, `database` (a commit's outcome is unknown), `steps` (a flow over `--max-steps`); "" for a version that could not run (`stale` says why).
- **Traps with a database.** `--trap FN` may be `(def FN ((d db) (x I)) O ...)` when the entry takes a db. It runs as a transaction of its own on the current version (the trapped call's writes are gone), so it can record a report; the answer waits for that commit like any other.
- **Reports** (`lib/errors.pure`): `errors.record d now max id level kind message where detail` enqueues a report as a job (`lib/jobs.pure`, kind from `(codec errors.job)`). At most `max` undelivered reports are kept; past that they are counted in `~err#dropped` (`errors-bounded`). `errors.start` turns a picked job into a `sentry.send` call, `errors.after` records the outcome: sent, refused or nonconforming is done; 429 waits for `Retry-After`; a timeout, broken connection or 5xx is retried with backoff, which is safe because Sentry keeps one event per `event_id`; after 10 attempts it goes to the dead set. An outcome for a run that lost its lease changes nothing (`errors-lost-lease-noop`).
- **Sentry** (`lib/sentry.pure`): the envelope endpoint as a contract. The DSN key stays in the runtime: `--sign sentry=header:X-Sentry-Auth:SENTRY_AUTH` with `SENTRY_AUTH='Sentry sentry_version=7, sentry_key=KEY'`; the project id is an argument. Events carry `event_id`, `timestamp`, `level`, `transaction` (`GET /path`), `environment`, `release`, the exception's type and value, and logfmt detail as tags.
- **The web glue** (`framework/report.pure`): `report.trap` is a `--trap` that answers 500 (409 for a stale version, 503 with `retry-after` when the database could not be reached or a commit's outcome is unknown), logs the reason and records a report; `report.error` records one from a handler (a 500 it answers itself).

`examples/ops.pure` puts it together: per-client limit, proxy-aware address, CORS on `/api`, `report.trap`, and a `--tick` that sweeps counters and delivers reports.

## Checked live (sandbox, `examples/ops.pure`, `--config examples/ops.conf` with 5 a minute)

- Six requests from one client: five 200s, then 429 with `retry-after`; the same client through the loopback "proxy" with `x-forwarded-for: 198.51.100.4` was counted and logged as 198.51.100.4.
- `/boom` (a 100 GB allocation): 500 in 0.2 ms, the log line `level=error error=arena ...`, and within 0.1 s the tick's `job=error-report attempt=1 outcome=sent`; a Python stand-in for Sentry received one envelope with the `X-Sentry-Auth` header, `"transaction":"GET /boom"` and `"type":"trap.arena"`.
- A CORS preflight from the listed origin got 204 with the allow headers.
- `--workers 2 --log-rate 50` and 120 concurrent requests: 98 lines and one `level=warn source=host msg="log lines dropped" dropped=22`.
- Found on the way: `jobs.after` of an idle pick used to be an empty database, so a tick that committed it wiped everything. Fixed in `lib/jobs.pure`: `idle` now carries the database it was given, and `jobs-idle-keeps-db` proves committing `jobs.after` loses no key.

## Not yet

- Sign-in event records, job failures reported automatically (a job that goes to the dead set could call `errors.record`; apps do it by hand now).
