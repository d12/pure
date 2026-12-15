# Hot reload and app versions (`pure serve --reload`)

Nat asked (2026-12-13): saves to application files should show up in later requests, job runs and pushes without a restart, and a development client should be able to say "I expect version X; if it is not live yet, wait for the swap" so that an agent can edit a file and send a request at once instead of polling. It must never hang waiting for a version that was passed or will never appear (files saved out of order, say).

Before this change `pure serve` read its files once at startup. `pure session` already applied edits incrementally (per-definition hashes, the code cache, slot patching); the reload path reuses that machinery inside the host.

## Using it

```bash
pure serve FILES main --frame http.framer --trap http.trap --reload            # development
pure version FILES                                                                 # the version those files are
curl -H 'pure-want-version: latest' localhost:8080/...                             # run on whatever the files hold now
curl -H "pure-want-version: $(pure version FILES)" localhost:8080/...             # run on exactly that version (or later)
```

Every response from an app that uses `http.stamp` (or `http.versioned`, as `examples/app/feed.pure` does) carries `pure-version: V`, the version that answered. The health port reports `version V reloads N rejected M last-reload-ms T`, plus `disk-rejected` while the files on disk are a version that was refused.

Flags: `--reload` turns it on; `--reload-ms N` is how often each worker looks at the files (default 20); `--reload-wait-ms N` is the longest a request waits for a version that is neither live nor known (default 2000).

## The version

The app version is a hash of the contents of the files given to `pure serve`, in order: BLAKE3 over the files' 128-bit BLAKE3 content hashes, printed as 32 hex digits (`files_version` in `src/store.c`, `pure version FILES`). Only the program's own files count, so logs, databases or editor files beside them cannot change it, and names and modification times play no part: reverting a file brings its old version back. A version can be given as any prefix of at least 8 hex digits.

## What a reload does

Each worker (`src/reload.c`) learns of saves from the kernel (inotify on Linux, on the directories of the loaded files: a finished write or a rename into place names the file) and looks at every file once a second besides, which covers what events cannot see (a file reached through a symlink, a network file system). Where there are no events (macOS, for now) it stats its files every `--reload-ms`. Either way it looks again whenever a request names a version. When a file's content hash differs from what is loaded, it reloads every changed file at once, as one edit:

1. Parse what changed. The store keeps where each top-level form of each file sits in the loaded text and what it made (`LdFile` in `src/store.c`). The saved text is compared with it byte by byte from both ends; a form wholly before the first changed byte, or wholly after the last one (shifted), has the text it had, so it makes the definition it made and is kept without parsing (a full parse would find the same shallow hash and install nothing). Only the forms in between are parsed. A syntax error is caught (`die` longjmps under `die_jmp` while parsing) and rejects the reload, naming the file and line.
2. Compare each definition's shallow hash with the installed one. Only those that differ, or are new, go further.
3. Definitions that are gone from their file must have no remaining user, and the host must not need them; then they leave the store.
4. Install the changed set with `put_group` (`src/store.c`), the same all-or-none install that `pure session` uses for a `(table ...)` edit: everything is checked together with every user, and on any error the store is as it was.
5. Compile only what changed (`code_for`, through the code cache), recompile the users of a changed record (field offsets), rebuild the production code that inlined a changed body (`reinline`/`prod_sync`), and point each slot at its new code.
6. Clear the `(cached NAME F)` caches, because F may have changed (`memo_reset`), and refresh the host's pointers to its entry functions.

A worker is one thread, and it reloads between calls, so every call after a reload (requests, `--tick` runs, `--push` runs, the next step of a flow) runs the new code and no call runs a mix of the two. Each worker reloads itself (workers are forked processes with their own code region and store). The same files give the same result in each, and the version history below is shared, so a worker that missed a version still knows what became of it.

**Refused, and the old version keeps serving:** syntax and type errors (the message names the file, line and definition), recursion, a removed definition that something still calls, a name defined in two files, a change to a record the host binds by field name (the entry's input and output records, the framer's, the trap's, `--push`, `--tick`, flows and contracts, the config record), a change to the parameters or result of a function the host calls, a `(table ...)` whose layout changed or that is new (run `pure migrate`, then restart), and any change to a `(codec ...)`, `(migration ...)` or `(cached ...)` form (each registers state once at load). A table form whose layout is unchanged (its validations, say) reloads. The server log says what was refused and why; so does a request that asked for that version.

## Waiting for a version

The hook is protocol-neutral (`docs/architecture.md`): the framer's result may have `(want bytes)`, the version the message needs (hex, or `latest`), and the input record may have `(version bytes)` (the live version, filled on every call) and `(stale bytes)` (why a message could not run). `framework/http.pure` maps them to HTTP: `http.framer` reads the `pure-want-version` header into `want`, `http.trap` answers a non-empty `stale` with `409 Conflict` and the reason, and `http.versioned`/`http.stamp` add `pure-version` to a response.

When a framed message has a `want`, the host decides before running it:

| The wanted version is | What happens |
|---|---|
| live | it runs |
| `latest` | the host checks the files first (synchronously), so any save that finished before the request was sent is live; it runs, or gets a 409 if what is on disk was refused |
| on disk now, not yet loaded | the same synchronous check loads it, and it runs |
| one that was refused | 409 at once, with the error |
| one that was live and has been passed (the files moved on) | it runs on the newer version, whose `pure-version` says so |
| unknown | the message waits, without blocking anything else, until a reload makes it live, or for `--reload-wait-ms`, then 409 naming the live version and the files on disk |

So a request never waits for a version that cannot come: the files are checked when the request arrives (an agent that saves and then sends never waits for the poll), a refused or passed version is decided from the history that all workers share (`RlHist`, 256 entries in shared memory), and only a version no worker has seen on disk waits, with a bound. The one case that waits for the bound is a version that never reached the disk, for example a hash computed for an edit that a later save superseded before any worker looked; `latest` cannot hit it, which is why it is the recommended form for agents. A malformed want is a 409 at once. Without `--reload`, a want other than the live version is a 409 at once.

## Measurements

Sandbox Xeon (4 vCPUs), 2026-12-13, 30 edits each, the file replaced by rename as editors do (`bench/reload.py`).

| | `framework/examples/web.pure` (242 defs, 3 workers) | `examples/app/feed.pure` (1,449 defs, 17 files, 2 workers, `--db`) |
|---|---:|---:|
| reload (parse the changed file, install, compile, patch) | median 0.44 ms, max 1.3 ms | median 1.75 ms, max 2.8 ms |
| save, then a request with `pure-want-version: latest`, until its response | median 1.3 ms, p90 2.1 ms | median 2.7 ms, p90 3.5 ms |
| save, `pure version FILES`, then a request with that version | median 3.3 ms (2.5 ms of it the `pure version` process) | |
| save, then plain requests until the new answer appears (the poll) | median 15 ms, max 19 ms | median 17 ms, max 22 ms |
| a plain request, no edit | median 0.16 ms | median 0.13 ms |

Those numbers predate the form-level diff and file events (below): the reload of the feed app was dominated by re-parsing `feed.pure` (360 lines), and the poll by the 20 ms period. With both, a whitespace or one-definition save of `feed.pure` reloads in 0.26–0.36 ms.

### Large apps

Nat asked (2026-12-14) how iteration holds up on large apps. The 100k-definition program of `bench/gen_scale.py` (106,000 definitions, 6,000 tests) was served under `framework/examples/web.pure` (`python3 bench/gen_scale.py s.pure s.edits 100000 6000 200 10 0.3 0.05`, the definitions split into files), 2 workers, sandbox Xeon, 2026-12-14. `latest` is a save followed by a request with `pure-want-version: latest` until its answer; `poll` a save followed by plain requests until the new answer shows (`bench/reload.py`).

| | before | after |
|---|---:|---:|
| 100 files of 1,000 definitions: edit `web.pure`, `latest` / `poll` | 1.04 / 18.8 ms | 0.45 / 0.46 ms |
| the same: edit one definition of a 1,000-definition file, `latest` (reload) | 2.84 ms (2.0–2.5) | 0.55 ms (0.32) |
| 1,000 files of 100 definitions: edit `web.pure`, `latest` / `poll` | 1.83 / 18.2 ms | 0.46 / 0.57 ms |
| the same, idle: CPU of the two workers | 5% of a core (stat of 1,002 files every 20 ms) | 0 |
| all 100,000 definitions in one 6 MB file: edit one, `latest` (reload) | 238 ms (216–221) | 16.6 ms (11) |

What is left in the one-file case is reading the 6 MB file and hashing it (7 ms) and walking its 100,000 kept forms (3 ms); split files avoid both. Startup of that server is 0.40 s (100,250 definitions compiled from the code cache in 0.11–0.13 s).

Before this change at most 254 files could be loaded (the file index was a byte); now 65,534.

## Tests and proofs on every save: `pure watch`

```bash
pure watch FILES [--no-prove]
```

The companion of `pure serve --reload`, run beside it on the same files (`src/watch.c`). It loads the files, runs every test (taking recorded results from `$PURE_CACHE/tests` where the code is unchanged, as `pure test` does), and then on every save applies the same reload (events, form-level diff, one `put_group`), rebuilds the traced code of what changed, reruns exactly the tests whose trace holds a changed definition (`pure session`'s selection), and proves again the claims that reach a changed definition. It prints one line per save and a line per failing test or claim, with its file and line:

```
watching 21 files: 1722 definitions, 320 tests in 73.4 ms (207 results reused), 0 failing
fcafd5c82d07: 1 definitions changed, 1 forms parsed; reran 90 of 320 tests in 67.72 ms: 1 FAILING (reload 0.83 ms)
  FAIL http-render => 0 (framework/http.pure:252)
  fcafd5c82d07: CLAIM http-clean-no-crlf REFUTED (framework/http.pure:275) ((p0_n #x...) (p0_d ...))
6fc388245204: 1 definitions changed, 1 forms parsed; reran 90 of 320 tests in 72.99 ms: all pass (reload 0.97 ms)
  6fc388245204: 29 claims proved in 18107.0 ms: all hold
pure watch: rejected 571d527d084a (feed.pure:285: unclosed ( (this one has no matching ))); still at 6fc388245204
```

A refused save is refused for the same reasons, with the same message, as in `pure serve --reload`, so the watcher says why a save did not go live. Claims are proved in a forked child, a copy-on-write snapshot of the store as of that save: tests answer in milliseconds while proofs take seconds, so proofs never hold up the next save, and a later save stops the proofs of an earlier one (a verdict reaches `$PURE_CACHE/proofs` in one write or not at all). `wrong-` claims must be refuted, as in `make prove`. Results are recorded as `pure test` records them, so the next `pure test` or `pure session` restores them.

The proofs reuse the solver's query cache (`docs/design.md`, "Solver answers persist by the shape of the query"), so an edit to a framework function used across the feed app re-proves its 29 affected claims in 3–6 s rather than 30 s.

On the 100k-definition program in 1,001 files: startup 0.21 s with recorded results (0.79 s without), and per save a reload of 0.5–1.6 ms plus 0.1–20 ms of reruns (0 to 74 of 6,000 tests), one definition changed per save.


## Limits

- `--reload` is for development. Production uses the same path through `--swap` (`docs/deploy-aws.md`): no polling or file events, the files are read only on `SIGHUP`, a request cannot make the server look, and the health port says `swap ok` once every worker runs the new version. Without either flag, a server only reports its version.
- Flows parked on a contract call when a reload lands continue under the new code.
- Removed definitions are dropped from the store; code compiled for them stays in the code region until restart (as with `pure session`, the region only grows).
- A code generator failure after a reload's checks passed (a definition too large to compile) still ends the server, as it does at startup.
- File events are Linux only (inotify); macOS still polls every `--reload-ms` until a kqueue watcher is written and checked on a Mac. Saves that bypass the directory (a file reached through a symlink to another directory) are seen by the once-a-second look.
- Between the first and the last changed byte of a file, a form whose text equals a loaded form of that span is kept without reading it (a balanced form ends at its own closing paren, so equal text is the same form, wherever it moved); only the others are parsed. Three edits far apart in the 6 MB file (two changed definitions and a new one) reload in 30 ms, against 130 ms when every form between them was read and 220 ms before the form-level diff.
- `(zero T)` and `(with T ...)` expand into T's fields when their form is parsed. When a save changes a record, every form that names it this way is parsed again with the new record in place, kept forms included. Before December 2026 such a save was refused with `new: wrong number of fields`, and the server needed a restart.
- A new or changed `(generic ...)` template replaces the old one, and every instance that exists is re-made from it as part of the same save (refused together; the old template is put back). Before December 2026 such a save was refused and needed a restart, and before that a reload ignored it silently.
- `pure watch` cuts off proofs, not reruns: a changed function proved equal to its previous version (5 s budget, in the proof child) leaves every claim that reaches no other change with the verdict its closure had, recorded under the claim's new key so `pure prove` and `tools/verify.py` reuse it (`2 kept (1 changed definition proved equal ...)`). Only a proved verdict is carried over. Tests always rerun, since they take milliseconds; `pure session` also cuts reruns.
