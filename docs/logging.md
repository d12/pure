# Logging

Handlers can log. Any result the host reads may have a `(log bytes)` field. This covers an entry's output, a db flow's `reply`, a `--trap` or `--push` result, a `--frame` result, and a `--tick` result. The host writes those bytes after the call, as they are, with a newline added if the value lacks one.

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

## Not yet

- Error reporting to Sentry (a contract for its envelope endpoint, called from a `--trap` result or a job's failure). Crux's gap 3 is only half closed (`docs/crux-gaps.md`).
- Request duration. The host does not time a request into the line. A program sees `now` at the start only.
