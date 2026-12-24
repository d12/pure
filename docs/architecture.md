# Architecture: the language and the web framework

Nat's rule (2026-12-13): keep a strong divide between the Pure language and the web framework. The language provides the base functionality a framework needs. The web framework is a separate layer built on top of it.

This document draws the line, names the interface between the two layers, and lists the rules that keep the line where it is.

## The two layers

| | Language (core) | Web framework |
|---|---|---|
| Where | `src/`, `lib/` | `framework/` |
| Written in | C (compiler, runtime, host); Pure (`lib/`) | Pure |
| Knows about | values, definitions, tests, proofs, the database, byte streams, contracts | HTTP/1.1, requests, responses, routing, headers, status codes |
| Examples | `examples/basics.pure`, `data`, `records`, `sums`, `csv`, `fixture` | `framework/examples/web.pure`, and the apps built on it: `examples/db.pure` (its `main`), `effects.pure`, `objstore.pure`, `receipts.pure`, `examples/app/feed.pure`, `bench/db/app.pure` |

**The language owns** everything a program needs whatever it serves:

- the compiler, type checker, code generators, code cache, definition store, test selection, the edit loop, proofs and the solver;
- the database as a value (`db`), its durable store, backups and restore;
- typed tables and migrations (`(table ...)`, `(migration ...)`, `lib/table.pure`, `pure migrate`; `docs/tables.md`): storage structure is not web-specific, so it lives here and the framework and apps build on it;
- the standard library (`lib/`): bytes, integers, hashing, codecs;
- **command-line programs** (`pure run` on a program entry, `src/cli.c`, `lib/sys.pure`; `docs/programs.md`): arguments, environment, stdin/stdout/stderr, exit codes, and files and directory listings as effects a step returns;
- **the host** (`src/host.c`, `pure serve`): a long-running process that runs a Pure entry point over byte streams. It owns everything that cannot be a pure function: sockets, the event loop (epoll/kqueue), worker processes, per-call arenas, trap recovery, database transactions and group commit, the clock and entropy as inputs, and the operations port;
- **contracts and flows** (`docs/effects.md`): the language-level mechanism for reaching other services, and the outgoing transport that performs contract calls (`src/client.c`, `src/tls.c`, `src/sign.c`, `src/crypto.c`). This is HTTP/1.1 and HTTPS today.

**The framework owns** everything that is about the web:

- the HTTP/1.1 wire format: finding where a request ends (`http.framer`), parsing it (`http.parse`), header lookup (`http.header`), keep-alive, error replies for malformed or oversized requests, and rendering responses (`http.render`, `http.send`);
- the shapes an application works with: `http.request`, `http.response`, `http.tx` (a database transaction's new db and response);
- response helpers (`http.text`, `http.json`, `http.with-header`, `http.redirect`), forms and percent-decoding (`http.form`, `http.pct-decode`);
- HTML templates (`framework/html.pure`) and cookies, signed cookie sessions and CSRF protection (`framework/session.pure`);
- WebSockets (`framework/websocket.pure`: handshake, SHA-1 for the accept key, frames) and live channels over them (`framework/live.pure`; `docs/live.md`);
- internationalisation (`framework/i18n.pure`; `docs/i18n.md`): catalogs, plural rules, the locale from `Accept-Language`, localized dates and numbers;
- and, as they are built, routing and the rest of the Rails-parity roadmap in `docs/dogfood.md`.

JSON is a data format, not a web one, so its encoder and validating reader are in the standard library (`lib/json.pure`), where contracts can use them too. Time is the same: the calendar, formatting, parsing and time zones are `lib/time.pure` and `lib/tz.pure` (`docs/time.md`), and only the localized names, formats and words are framework.

## The interface: the host contract

The core calls a Pure entry point and binds its argument and result **by field name**. The records belong to the program (here, to the framework), not to the runtime, so the core has no request or response type.

```
pure serve FILES ENTRY [--reload [--reload-ms N] [--reload-wait-ms N]] [--frame FN] [--trap FN] [--push FN] [--db DIR] [--workers N] [--health-port N] [--key NAME=FILE]... [--files NAME=DIR]... [--endpoint ...] [--sign ...] [--allow-net CIDR]...
           [--config FILE]... [--tick FN [--tick-ms N] [--jobs N] [--tick-workers N]] [--blobs DIR] [--blob-ttl SECONDS] [--max-spool BYTES] [--cache-mb N]
```

The entry is one of:

```
(def main ((x I)) O ...)            ; a stream or message handler
(def main ((d db) (x I)) O ...)     ; the same as a database transaction: O also has a db field
(def main ((ev E)) N ...)           ; a flow step over sums, for contract calls (docs/effects.md)
(def main ((d db) (ev E)) T ...)    ; a db flow: T is (db db) (next N); each step commits, durable before its call leaves
```

Each may take one more parameter, last: the config record (below).

**Input record `I`.** The host fills `(in bytes)`, plus `(now int)` (wall-clock milliseconds), `(entropy bytes)` (32 random bytes), `(blob bytes)` (a spooled body's reference, below; "" otherwise), `(state bytes)` (the connection's state, below), `(version bytes)` (the app version, below) and `(stale bytes)` (why a message could not run, below; "" otherwise), `(peer bytes)` (the client's address) and `(error bytes)` (why a call trapped, for `--trap`) and `(limited bytes)` (which `--limit` refused the message) if the record has them. Any other field is refused at startup. Clock and entropy are inputs, so the entry stays a pure function of its argument, and a transaction that reruns after a race sees the same values.

**Without `--frame` (stream mode),** `in` is every byte buffered on the connection and not yet consumed. `O` has `(used int)` and `(out bytes)`, and may have `(close int)` and `(need int)`. The host sends `out`, drops `used` bytes, and calls again while bytes remain and the entry consumes some. When a call consumes nothing, the host waits until `need` bytes are buffered (or one more byte). After `close`, it sends `out` and closes.

**With `--frame FN` (message mode),** the host first calls `(def FN ((x I)) F ...)` on the buffered bytes. `F` has `(len int)` and `(out bytes)`, and may have `(close int)` and `(need int)`. When `len > 0`, the first `len` bytes are one message: the host calls the entry with `in` set to exactly that message, sends the entry's `out`, consumes the message, and closes the connection afterwards if `F` or the entry said `close`. When `len <= 0`, the host sends `F`'s `out` (an error reply, say) and closes or waits for `need` bytes. In this mode `O` has `(out bytes)` and may have `(close int)`. Message mode exists so that flows, whose reply comes several steps after the request, never have to carry the connection's framing state.

**Spooled bodies (`spool`).** The framer's result may have `(spool int)`. When `len > 0` and `spool > 0`, the first `len` bytes are the message's head and the next `spool` bytes its body: the host sends `F`'s `out` (an interim reply), writes the body to a file in the blob directory as it arrives (SHA-256 as it goes, durable under its hash), and calls the entry with `in` = the head and `blob` = the body's 48-byte reference. The body is never buffered whole (`--max-spool`, default 4 GiB). The primitives `(blob-read ref off n)`, `(blob-find ref pat from)` and `(blob-of b)` read and make references; a contract request's `(body-blob bytes)` field sends a referenced slice as the body; `(presign name target now)` makes a presigned URL for an `aws4`-signed endpoint with a key no value holds. All of it is protocol-neutral; `docs/storage.md` describes it and the framework's use of it.

**Files and blob bodies (`--files NAME=DIR`, `file-ref`, `out-blob`).** `--files NAME=DIR` maps every regular file under DIR read-only for the life of the process and hashes it, before the workers fork; `(file-ref NAME path)` answers the file's blob reference (the same 48 bytes as a blob's: content hash, offset, length), or "" for a path that was not indexed, so no path, `../` included, reaches anything else. Every output record (entry, trap, push) may have `(out-blob bytes)`: a blob or file reference whose slice the host sends right after `out`. A file's slice over 16 KB goes from its mapping by pointer, queued behind the bytes before it, never copied into the arena or the connection buffer; smaller slices and other blobs are copied (one send instead of two). Neither knows HTTP: `framework/assets.pure` builds static file serving on them (content types, precompressed variants, ETags, ranges, caching; `docs/assets.md`).

**Long-lived connections (`state`, `topics`, `notify`, `--push FN`).** An output record may have `(state bytes)`, kept for the connection and passed back as the input's `state` to every later call on it (framer, entry, push; "" at first); `(topics bytes)`, 8-byte topic ids that replace the connection's subscriptions; and `(notify bytes)`, topic ids to publish once the call's commit is done (a `--tick` result may have `notify` too). `--push FN` is `(def FN ((d db) (x I)) P ...)` over the entry's input record: the host runs it on each connection holding a published topic, with `in` = the topics that fired, on a snapshot that contains the publishing commit, and applies `P` (`out`, `close`, `state`, `topics`, `notify`, db) as for a framed entry. Publication crosses workers through a ring in shared memory. Wakes coalesce, so a push reads what is new from the database after a cursor in its state. Any result the host reads may also have `(log bytes)`, written as is to `--log FILE` (stderr by default), rate-limited by `--log-rate` (`docs/logging.md`): the host adds no format, so request lines are the framework's (`http.access-line`). Nothing here knows WebSockets or channels: `framework/websocket.pure` and `framework/live.pure` build them, and a line protocol or SSE could use the same fields (`docs/live.md`).

**App version and hot reload (`version`, `want`, `stale`, `--reload`).** The app version is a hash of the contents of the files `pure serve` loaded (`pure version FILES` prints it); the input's `version` field carries it on every call. With `--reload` each worker watches the files and applies a save as one incremental edit between calls (only changed definitions are checked and compiled; a refused edit leaves the running version in place), so later requests, ticks and pushes run the new code. The framer's result may have `(want bytes)`: the version the message needs, as a hex prefix or `latest` (whatever the files hold now). The host then checks the files at once, runs the message if that version (or one that has since been passed) is live, parks it if the version is not known yet, and otherwise, or after `--reload-wait-ms`, calls `--trap FN` with `stale` saying why. Nothing here knows HTTP: `http.framer` reads `want` from the `pure-want-version` header, `http.trap` answers `stale` with a 409, and `http.stamp` adds `pure-version` to a response (`docs/reload.md`).

**Traps.** An arena exhaustion or other trap in Pure code, or a flow over `--max-steps`, calls `--trap FN` (same input record, a fresh arena, the trapped call's database never committed) and sends its answer; the input's `(error bytes)` says why (`arena`, `fault`, `database`, `steps`). A `--trap` that takes a db, `(def FN ((d db) (x I)) O ...)`, runs as a transaction of its own, so it can record an error report (`docs/logging.md`). Without `--trap`, the connection is closed and the host logs a line.

**Peer and logs (`peer`, `log`, `--log FILE`, `--log-format FN`).** The input's `(peer bytes)` is the connection's peer address as text. An output record's `(uncount bytes)` names in-memory limits whose hit by this message is given back (`docs/logging.md`). Any result's `(log bytes)` is written once its answer is ready to leave; `--log-format FN` formats each line from a record of the line, the peer, the call's duration in µs, the bytes sent, the time and the worker (`docs/logging.md`). `--limit NAME=N/MS` counts what the framer's `(limit bytes)` names (lines `NAME KEY`) in memory shared by the workers and tells the entry through the input's `(limited bytes)` ("" or `NAME MS`). Nothing here knows HTTP: client addresses behind proxies, access lines, rate limits and CORS are `framework/ops.pure`, `lib/ratelimit.pure` and `framework/cors.pure`.

**Database.** If the entry takes a `db`, the host passes a pinned snapshot of the committed database and commits `O`'s `db` field when it differs, rerunning the call under the commit lock if another commit raced it. No reply leaves before the commit it reports is durable (group commit). This is unchanged from before the split (`docs/db.md`).

**Keys (`--key NAME=FILE`).** The primitive `(mac name msg)` returns HMAC-SHA256 of `msg` under the key the runtime holds for `name`. The key is read from FILE at startup (at least 32 bytes, before workers fork) and is never a value: no primitive returns it, so it cannot reach a response, a log or the database. Under `pure serve` a name without a key traps (the `--trap` answer) and prints which `--key` is missing. Every other command (`test`, `run`, `prove`) uses a fixed public key derived from the name, so tests stay pure functions of the code and need no secret. This is the same rule as the outgoing transport's SigV4 and OAuth keys, and it is protocol-neutral: the framework uses it for signed cookies and CSRF tokens (`framework/session.pure`, `--key session=FILE`), and any program can use it for signed tokens or webhooks.

**Signing keys.** A `--key` file in PEM (an EC P-256 private key) is a signing key instead: `(sign name msg)` is ES256 over `msg` and `(public-key name)` its public point, under the same rules (never a value; a key derived from the name outside `pure serve`). For keys that are values (a webhook's secret, a Web Push subscription's keys) the primitives `hmac-sha256`, `p256-ecdh`, `p256-public` and `aes128gcm` are pure functions of their arguments.

**Config (`--config FILE`).** An entry's last parameter may be a record of `bytes` and `int` fields, which the host fills by field name from `name = value` files (later files override earlier ones: base, then environment). It is built once before the workers fork and passed to every call, so settings are values and the entry stays a pure function of its arguments. Startup refuses a field no file sets and a setting no field names. Secrets never go here: they are `--key` and `--sign`, which never become values (`docs/jobs.md`).

**Cached functions (`(cached NAME F)`, `--cache-mb N`).** A language form, not a host hook: `NAME` is `F`, and the host only points `NAME`'s slot at a per-worker cache keyed by the bytes of its arguments (`F` takes no `db`, so nothing can go stale). It knows nothing of fragments or HTTP; the framework's ETags (`http.fresh`) are separate and in Pure (`docs/caching.md`).

**Timed work (`--tick FN`).** `(def FN ((d db) (ev E)) T ...)`, where `E` has `(tick (x I))` and a variant per contract, and `T` is `(db db) (wait int) (next N)` with `N` of `(done)` and contract variants. Every worker (or the first `--tick-workers N`) runs FN as a database transaction when its `wait` is over, or within `--tick-ms` of another commit, the workers' polls spread evenly over that period; when `next` is a call, the host makes the commit durable before the call leaves, then feeds the outcome back as an event. It knows nothing of queues or mail: `lib/jobs.pure` builds a job queue on it, and `framework/mailer.pure` mailers on that (`docs/jobs.md`).

**Operations port.** `--health-port N` answers every connection with one line, `ok pid P workers A/N stuck S connections C served N answered N p50-us U p99-us U ... worker W calls N version V [reloads R rejected J last-reload-ms T] [commit C durable D keys K]` (`degraded` instead of `ok` when a worker is gone or stuck), and closes. It is the host's port, not the program's, so the core does not speak the program's protocol on it (`curl --http0.9 -s localhost:N`). `--metrics FILE` writes the same counters and a latency histogram as a Prometheus text file every 5 s for an agent to read: a file, not an HTTP endpoint, for the same reason.

**Operations (`docs/deploy.md`).** `SIGTERM` drains (answers what was received, then one checkpoint; `--drain-ms`), `--takeover` starts a server beside a running one and stops it (zero-downtime restarts), a dead worker stops the server with exit 70 for the service manager to restart, and `--max-conns`, `--idle-ms` and `--read-ms` bound connections. All are about processes and byte streams: none reads a message.

The framework provides the records and functions this contract asks for:

```
(rec http.in (in bytes) (now int) (entropy bytes) (blob bytes) (version bytes) (stale bytes))
(rec http.framing (len int) (need int) (close int) (out bytes) (spool int) (want bytes))   ; http.framer's result
(rec http.out (out bytes) (close int) (out-blob bytes))
(rec http.dbout (db db) (out bytes) (out-blob bytes))
```

So an application is a handler plus one line:

```
(def main ((x http.in)) http.out (http.send (handle (http.parse x))))
(def main ((d db) (x http.in)) http.dbout (http.send-tx (handle d (http.parse x))))
pure serve lib/bytes.pure framework/http.pure app.pure main --frame http.framer --trap http.trap
```

A flow app keeps its own `next` sum (the reply holding an `http.response`), so its tests and proofs see responses as values. Its `main` maps `next` to a twin sum whose reply holds the rendered `http.out` (`examples/effects.pure`, `examples/receipts.pure`).

## Why this line

- **Untrusted bytes are parsed by Pure.** Before the split, the HTTP request parser was C in the runtime, the one piece of hostile-input parsing every request went through (`docs/rust.md`, `docs/fuzz.md`, `docs/verify.md`). It is now total, bounds-checked Pure: it cannot read out of bounds, it is tested like any code, and its properties are proved. `http-status-in-range` and `http-clean-no-crlf` (header values cannot inject a header) are two examples. The fuzzer still drives the whole path through the host (`make fuzz`, target `http`).
- **The framework gets exact test selection.** Framing, parsing and rendering are ordinary definitions, so an edit to `http.parse` reruns exactly the tests that parsed a request, as an edit to the app does.
- **The core has no web vocabulary.** A program can serve another protocol (a line protocol, a queue consumer, a binary RPC) with the same host by writing a different framer and entry. A second web framework could replace `framework/` without touching `src/`.
- **What stays in C is what cannot be a pure function:** sockets, readiness, processes, the durable database, and secrets.

### The one deliberate exception: the outgoing transport

Contract calls go out over HTTP/1.1 and HTTPS from the core (`src/client.c`), and the contract's request and raw records are bound to HTTP by field name (method, path, query, body, headers; status, body, headers). The divide bends here for one reason: **the runtime must hold what a program must never see as a value.** TLS sessions, SigV4 signing keys, OAuth and service-account tokens live in the core, and so does the address policy for endpoints whose host comes from data (`--endpoint NAME=public`: the request's `origin` field, checked against private and reserved ranges after resolution, `docs/effects.md`), and signing needs the request's method, path, query and headers in structured form (`--sign`). The same client also serves the runtime's own calls, such as shipping backups to S3 (`pure backup ship`). Contracts themselves are protocol-neutral: a contract is a request record, an outcome sum and a mold.

The planned shape, once a second outgoing protocol appears (SMTP, a queue), is a transport interface in the core with HTTP(S) as one transport. The framework would supply the HTTP encoding in Pure, and the core would keep only the parts that need secrets (TLS, signing). Until then, the libraries of contracts for particular services (`lib/s3.pure`, `lib/gmail.pure`, `lib/codec.pure`) stay in `lib/`.

## Rules for changes

1. **`src/` never mentions HTTP for serving.** No request line, header, status code or route in the host. If a feature seems to need one, it belongs in `framework/`, or it needs a generic hook in the host. Name the hook in this document.
2. **The framework uses only the language.** `framework/` is Pure code that calls the standard library and the host contract above. It adds no C.
3. **New host hooks are generic.** A hook is a field bound by name or a `--flag FN` naming a Pure function, and it must make sense for a protocol other than HTTP. Every hook is listed under "The interface" here.
4. **Apps load the framework explicitly:** `; load: lib/bytes.pure framework/http.pure` on their first line, and the same files on the `pure serve` command line.
5. **Changing the host contract** (a field, a mode, a flag) updates this document, `docs/design.md` and every app that serves (`grep -rn 'pure serve'`).

## Measurements

Sandbox Xeon (4 vCPUs), one worker, `build/http_load PORT PATH 16 5` on the same machine, 2026-12-13:

| | `/hello/world` | `/users/42` |
|---|---:|---:|
| Before: HTTP parsed in C (`src/http.c`, main at `88ce21f`) | 69,900 req/s, p50 214 µs | 77,600 req/s, p50 187 µs |
| After: HTTP parsed and rendered in Pure (`framework/http.pure`), `--frame` | 62,500 req/s, p50 235 µs | 58,500 req/s, p50 251 µs (before `--frame`) |

Parsing in Pure cost about 10% on these small requests: two calls per request (framer, then entry), the buffer copied into the arena for each, and byte loops with bounds checks. Run-to-run noise on this machine is around 10%.

**Won back (December 2026).** A sampling profile of the worker (SIGPROF, Pure code named through `PURE_PERFMAP=1`, which writes `/tmp/perf-PID.map` for perf and other profilers) showed 72% of its time in the kernel's `send`, so the host had little of its own left to cut, but per request it also made two `getrandom` calls (one per input record), two `rt_sigprocmask` calls (`sigsetjmp` saving the signal mask) and a second `recv` that only reported `EAGAIN`; and the framer asked its questions of the whole buffer one at a time, finding the blank line six times and the content-length four. Now the host draws entropy 4 KB at a time (each byte handed out once and wiped; every worker empties its copy after the fork), `sigsetjmp` saves no mask (the trap handlers run with `SA_NODEFER`, so the mask never changes), a short `recv` ends the read (level-triggered readiness reports anything later), and `http.framer` finds the blank line, request line, header block and content-length once each. `http.framer-spec` keeps the old definition, and the test `http-framer-matches-spec` checks the two agree on 23 requests (complete, partial, pipelined, malformed, too large, spooled, HTTP/1.0, `connection: close`). `bytes.find` checks the first byte before calling `bytes.match-at`, and `bytes.int-digits` stops at the first power of ten above the number (`bytes-int-roundtrip-0-99` still proves, 1.2 s to 0.76 s).

| `build/http_load PORT PATH 16 5`, 1 worker, two interleaved runs each | `/hello/world` | `/users/42` |
|---|---:|---:|
| Before (main at `0650564`) | 57,900–62,400 req/s, p50 229–259 µs | 58,000–63,000 req/s, p50 227–236 µs |
| After | 72,800–76,200 req/s, p50 190–200 µs | 72,900–73,100 req/s, p50 198–201 µs |

Worker CPU per request (from `/proc/PID/stat`, 3 runs): user 3.4–4.2 µs before, 1.7–1.9 µs after; kernel 11–13 µs either way, which is the loopback TCP stack (a bare system call costs 69 ns here, so io_uring would save little: it batches entries, not the per-connection network work). Both paths are now above the 69,900 req/s that the C parser served.

## Status and next steps

Built: the host contract above, `framework/http.pure` with its tests and proofs, every serving example ported, deploy and benchmarks updated, and the fuzzer driving the Pure framer. Then forms and percent-decoding, HTML templates (`framework/html.pure`), cookies, signed sessions and CSRF (`framework/session.pure`, over the `mac` primitive and `--key`), and JSON (`lib/json.pure`); `examples/app/feed.pure` uses all of them.

Then background work and settings: the `--tick` and `--config` hooks above, the queue in `lib/jobs.pure` and mailers in `framework/mailer.pure` (`docs/jobs.md`).

Then file uploads and storage: the `spool` framing field and blob references in the host, multipart forms and Active Storage in `framework/` (`docs/storage.md`).

Then live updates: connection `state`, `topics`, `notify` and `--push` in the host (`src/live.c`), WebSockets and channels in `framework/` (`docs/live.md`).

Then a front end and sign-in: `--files`, `file-ref` and `out-blob` in the host, `(sig-verify ...)` in the core, static files in `framework/assets.pure` (`docs/assets.md`), JWTs in `lib/jwt.pure` and Google/Apple sign-in in `framework/oidc.pure` (`docs/signin.md`).

Next, all in `framework/`: routing helpers and chunked request bodies. These are the Rails-parity items in `docs/dogfood.md`. In the core: inbound TLS, as a host option that is protocol-neutral, since TLS wraps any byte stream.

## In the browser

A front end compiled to WebAssembly (`docs/frontend-wasm.md`) keeps the same line. The core's browser host (`pure wasm --step ENTRY`, `src/wasm.c`, `src/wasm-host.js`) runs a step entry over messages of bytes and keeps its typed `state`. It knows no DOM, no event names and no effects. `framework/ui.pure` and `framework/ui.js` are the framework: the event and effect formats, the view, and patching the page.
