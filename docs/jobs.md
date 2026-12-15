# Background jobs, schedules, mailers and config

Rails apps lean on ActiveJob (or Sidekiq), cron, ActionMailer's `deliver_later` and per-environment config with credentials. This document covers Pure's versions of them. The split follows `docs/architecture.md`: the core gets two small, protocol-neutral host hooks (`--tick` and `--config`), the queue is a standard library in Pure (`lib/jobs.pure`), and mailers are a framework convenience (`framework/mailer.pure`). `examples/app/feed.pure` uses all of them: every signup enqueues a welcome mail in its own transaction, and a recurring job sweeps expired sessions.

```
pure serve lib/bytes.pure lib/table.pure lib/json.pure lib/codec.pure lib/gmail.pure lib/jobs.pure framework/http.pure framework/html.pure framework/session.pure framework/mailer.pure \
  examples/app/feed.pure main --frame live.framer --trap live.trap --push push --db DIR --key session=KEYFILE \
  --tick work --config examples/app/config/base.conf --config examples/app/config/production.conf \
  --endpoint gmail=https://gmail.googleapis.com --sign gmail=oauth2:https://oauth2.googleapis.com/token
```

## What the core provides

### `--tick FN`: work the host starts by itself

```
(def FN ((d db) (ev E)) T ...)            ; optionally ((d db) (ev E) (c C)) with C the config record
(sum E (tick (x I)) (C1 (st S) (o OUT1) (x I)) ...)   ; I: an input record of (now int) and/or (entropy bytes)
(rec T (db db) (wait int) (next N))
(sum N (done) (C1 (st S) (call Q1)) ...)  ; as for flows: one variant per contract it may call
```

The host runs `FN` on `(tick x)` as a database transaction, exactly like a request: on a pinned snapshot, rerun or rebased on a race, nothing committed on a trap. It commits `db`, then:

- `next` is `done`: the run is over. The host runs `FN` again after `wait` ms (clamped to 1 ms to 1 h), or sooner, at most every `--tick-ms` (default 100), if anything else committed meanwhile. So a job enqueued by a request starts within about 100 ms; measured below at 14 ms.
- `next` is a contract variant: the host first makes the commit it just did **durable** (fdatasync), then makes the call through the outgoing transport (TLS, signing, pooling, timeouts, molds: `docs/effects.md`) without blocking, and when the outcome arrives runs `FN` on `(C st outcome x)` in a new transaction, with a fresh clock and entropy in `x`. Meanwhile it starts another tick at once, to pick up the next piece of work, up to `--jobs N` (default 16) runs parked on calls.

Every worker ticks (`--tick-workers N` limits it to the first N), and serves requests too. Each polls on its own timer, and the workers' timers are spread evenly over `--tick-ms`, so with W workers a commit is noticed within about `--tick-ms`/W. Workers that run FN at the same moment race like concurrent requests: both may pick the same job, one claim commits first, and the other run is rebased or rerun on top of it, where it sees the lease and picks the next job (or nothing). A step over `--max-steps` or a trap is logged and the host tries again in 1 s. The health port shows `ticks N tick-traps N ticking N`.

The hook knows nothing about queues, jobs, mail or HTTP. It is "a timer that runs a pure transaction, and an outbox for its calls", which a queue consumer, a cache warmer or a report generator can use as well. This is the "database and calls together" item that `docs/effects.md` designed: a step that takes and returns a `db` and may return a call, with the commit durable before the call leaves.

**Why the durability rule matters.** The commit before a call is where a program records "this call is about to be made" (with `lib/jobs.pure`, the job's lease). If the process dies after the call left and before its outcome was committed, the record survives the crash and the program sees it on its next run. Without the rule, a crash could lose the record but not the call, and the program would make the call again believing it never happened.

### `--config FILE`: settings as a value

Any entry (`main`, a flow step, `--tick FN`) may take one more parameter, last: a record of `bytes` and `int` fields. The host fills it by field name from `name = value` lines (`#` comments). `--config` may be repeated; later files override earlier ones, so the usual layout is a base file plus one per environment (`examples/app/config/`). Startup refuses:

- a field no file sets (`config: no file sets welcome-mail, a field of config`);
- a setting no field names, so a typo is an error, not a silently ignored line (`config: /tmp/bad.conf sets base_url, but config has no such field`);
- an int field whose value is not an integer;
- `--config` with no entry taking a config record, or two entries taking different config records.

`--config-env` fills every field no file sets from the environment: the field's name upper-cased, `-` and `.` as `_` (`admin-token` from `ADMIN_TOKEN`), with the exact bytes (no trimming). It needs no file, so `pure serve APP main --config-env` is the twelve-factor form. A field neither a file nor the environment sets is refused at startup, naming the variable. A token the program must compare with a request (an API or admin token from the deployment) is a setting in this sense; a key that signs or encrypts stays a `--key`.

The record is built once, before the workers fork, outside the arena and the database heap, so it is immutable and shared like a string literal: a call pays nothing for it, and a value from it can be stored in the database as a string literal can. It is an argument, so the entry stays a pure function of its inputs: a test passes a literal record (`(new config "test" "https://feed.test" 1 3600000)`), and proofs quantify over every config.

**Secrets are not config.** A setting is a value: it can reach a response, a log line or the database. Anything secret stays in the runtime and never becomes a value: signing keys through `--key NAME=FILE` and `(mac name msg)` (`docs/web.md`), and credentials for outgoing calls through `--sign` (AWS keys, OAuth refresh tokens, bearer tokens from the environment; `docs/effects.md`). This is the split Rails draws between `config/environments/*.rb` and `credentials.yml.enc`, except that here a secret cannot be read by the program at all.

## `lib/jobs.pure`: a durable queue in the database

A job is a key, so enqueueing is a `db-put` in the transaction that wants the job. It exists if and only if that transaction committed: there is no window where the user row exists and the welcome mail was never queued, or the reverse. That is the guarantee Rails apps get from an outbox table or `after_commit`, by construction.

| Function | What it does |
|---|---|
| `(jobs.enqueue d now kind args)`, `(jobs.enqueue-at d at kind args)` | queue a job; `kind` and `args` come from the app's job sum: `(S.kind v)`, `(S.args v)` (below) |
| `(jobs.ensure d name at kind args)` | schedule a recurring job once under `name`; later calls change nothing, so a tick can call it every time |
| `(jobs.next-slot now period offset)` | cron-style times: daily at 03:00 UTC is `(jobs.next-slot now 86400000 10800000)` |
| `(jobs.pick d now lease)` | `(idle (wait int) (db db))` with `d` unchanged, or `(run (j jobs.job) (db db))`: the first due job, claimed until `now + lease`. Either way `(jobs.after p)` is safe to commit (`jobs-idle-keeps-db`). |
| `(jobs.done d j)` | finished: removed |
| `(jobs.retry d j now max)` | again after a backoff (1 s doubling to 1 h, plus up to 25% spread by id), or to the dead set after `max` runs |
| `(jobs.fail d j)` | to the dead set (`~qd/`), kept for inspection and never run again |
| `(jobs.again d j at)`, `(jobs.again-with d j at args)` | recurring or resumable jobs: run again at `at`, attempts counted afresh |
| `(jobs.queued d)`, `(jobs.dead d)`, `(jobs.dead-job d id)` | inspection |

Keys sort by due time (`~q/ be64 due be64 id`), so the next job is one `db-next`. Claiming moves the job to `now + lease` and marks it leased. If the run never records an outcome (a crash, a trap, a lost call), the job comes back when the lease ends with `interrupted` set, and the program decides what that means. Every outcome function does nothing when the run no longer holds its lease (the job was claimed again after the lease ran out), so a late outcome can neither duplicate nor resurrect a job.

**Job kinds are a sum with a derived codec.** An app declares its jobs as a sum and derives their encoding (`(codec S)`, `docs/tables.md`):

```
(sum job (welcome (uid int)) (sweep (after int)))
(codec job)
(def enqueue ((d db) now (v job)) db (jobs.enqueue d now (job.kind v) (job.args v)))
(def perform ((d db) (jb jobs.job) now (c config)) work-out
  (case job.decoded (job.dec (. jobs.job kind jb) (. jobs.job args jb))
    (ok (v) (case job v (welcome (uid) ...) (sweep (from) ...)))
    (unknown () (if (mailer.owns jb) (mail-step jb (mailer.start d jb)) (finished (jobs.fail d jb))))))
```

The kind is a 48-bit hash of the sum, variant and field names and types, so no number is picked by hand, two sums cannot collide (checked at load), reordering variants changes nothing stored, and a variant whose fields changed gets a new kind: a job queued by the old program decodes as `unknown` and goes to the dead set instead of running with misread arguments. `case` makes the app handle every kind. The queue itself stores `kind` as an int and `args` as bytes, so it stays independent of any app's sum.

A job's work is either pure (in the same transaction as the claim: the session sweep deletes expired sessions and reschedules itself) or a contract call (the step returns the call, the outcome comes back as an event). Either way it is ordinary code, so a test walks a job through its whole life by calling the tick function with constructed events, including outcomes that are hard to produce live, such as a timeout after the request was sent, or a lease that ran out mid-call.

Proofs (sandbox Xeon, own solver):

| Claim | Meaning | Time |
|---|---|---:|
| `jobs-done-removes` | a finished job leaves the queue | 0.7 ms |
| `jobs-last-attempt-dead` | at its last attempt, a retry sends the job to the dead set, never back to the queue | 7 ms |
| `jobs-backoff-range` | every backoff is between 1 s and 75 min | 18 ms |
| `jobs-lost-lease-noop` | an outcome recorded after the lease was lost changes no key | 1.9 s, for every length (was bounded) |

## `framework/mailer.pure`: mail through a job, at most once

```
(rec mail (to bytes) (subject bytes) (text bytes))
(mailer.deliver-later d now m)          ; enqueue a ready message: a (sum mailer.job (deliver (to bytes) (subject bytes) (text bytes))) with (codec mailer.job)
(mailer.owns j)                          ; the job is a mailer.job (else the app's own sum decodes it)
(mailer.start d j) / (mailer.send d j m) ; a claimed job -> (send (call gmail.req) (db db)) or (skip (db db))
(mailer.after d j outcome now)           ; record what Gmail answered
```

Gmail's send is not idempotent (there is no idempotency key), so "exactly once" is not achievable over it by anyone; the honest guarantee is **at most once, and retried while it certainly was not sent**. The mailer keeps the line the Gmail contract draws (`docs/effects.md`):

- `sent`: done. `not-sent`, `rate-limited`, `auth-expired`: nothing left the machine (or Gmail refused before sending), so retry with backoff, at most 8 runs.
- `maybe-sent` (a timeout after sending, a broken connection, a 5xx), `nonconforming` and `rejected`: to the dead set. Never sent again.
- A run whose job comes back `interrupted` (the process died or the lease ran out mid-call): the message may have gone, so it is not sent; the job goes to the dead set.

Rails' `deliver_later` retries such failures blindly, so a timeout can send a mail twice. Here the property is proved for every database, job, outcome and time:

| Claim | Meaning | Time |
|---|---|---:|
| `mailer-may-have-sent-is-final` | after any outcome that may have delivered, the job is no longer queued | 14 ms |
| `mailer-may-have-sent-no-requeue` | and no queue key appears that was not there, so it is not queued again under another key | 35 ms |
| `mailer-interrupted-never-sends` | a run after an interrupted one never returns a send | 3 ms |

With `jobs.pick` taking only due, unleased jobs and the host making a claim durable before its call, these give "each welcome mail is handed to Gmail at most once" for the feed app. The app's tests walk the cases: sent once and never again, `maybe-sent` never resent, `rate-limited` retried after the backoff, and a lease lost mid-call not resent.

The app's welcome mail is built when the job runs (ActionMailer's `deliver_later` with a record): the job holds the user id, and the message is rendered from the user as stored then and from the deployment's `base-url` setting. Plain text over Gmail; HTML mail over Postmark, translated, with a derived text part, is `framework/email.pure` (`docs/mail.md`).

## Live check

Sandbox Xeon, `examples/app/feed.pure` as in the command at the top, with `--endpoint gmail=127.0.0.1:9100` pointing at a 20-line Python stand-in for the send endpoint (plain HTTP, no signing), 2026-12-13:

- Two signups produced exactly two sends, each with the stored name and the configured base URL in the body.
- With two workers, a signup served by the second worker was sent by the first worker's tick 14 ms after the request began (one `--tick-ms` poll noticed the other worker's commit).
- With a stand-in that never answers, the server was killed with `kill -9` while the send was in flight, then restarted against a working stand-in. The job stayed leased (no send on restart), and when its 120 s lease ran out it came back interrupted and went to the dead set: the working stand-in received nothing.
- Startup refused each config mistake above with the messages quoted, and refused `--tick` without `--db`.

## Limits and next steps

- **Workers race for the queue head.** Every worker ticks (December 2026; before, only the first did, so job throughput was bounded by one core). Simultaneous picks of the same job cost a rerun of the losing transaction. Live check with 4 workers and the stand-in above: 40 concurrent signups gave exactly 40 sends, and all four workers ran ticks (38, 27, 15 and 12 runs on the health port; 13 reruns and 3 rebases across requests and ticks). If the reruns ever cost more than they give, `--tick-workers 1` is the old behaviour; a picker that starts at a per-worker offset in the queue would avoid most collisions.
- **Done: typed kinds.** Kinds were hand-numbered ints (`mailer.kind` was 1000000, the feed's 1 and 2) and args hand-encoded; now both come from `(codec S)` over the app's job sum, and the mailer's message is a `mailer.job` value.
- **Unique jobs** beyond `jobs.ensure`, job priorities and named queues are not built. Priorities fit the key layout (`~q/ prio due id`).
- **The id counter `~q#` is one key**, so concurrent enqueues conflict and one of them is rebased or rerun. Ids from the request's entropy would avoid that at the cost of ordering among equal due times.
- **Mail is Gmail and plain text.** An SMTP or SES contract would be another `lib/` contract with the same outcome split.
