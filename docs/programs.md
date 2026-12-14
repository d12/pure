# Command-line programs

Pure runs programs that are not servers: tools that read arguments, the environment, stdin and files, and write stdout, stderr, files and an exit code. The design keeps the rule that a program is a pure function. A program never performs I/O. It returns the effects it wants as values, and the runtime (`pure run`, `src/cli.c`) performs them and calls the program again with the results. So a test runs a program on a literal record and inspects every effect it asked for, with no file system, mock or fixture.

## The entry

```
pure run FILES ENTRY [ARGS...]
```

When `ENTRY` takes one record and returns a record, `pure run` treats it as a program. (Any other entry keeps the old behaviour: int, bytes and `(arr int)` arguments, the result printed.) The records are the program's own. The runtime binds their fields by name, as `pure serve` does (`docs/architecture.md`). Every field is optional, and a field the runtime does not know is refused at startup.

**Input record:**

| field | type | filled with |
|---|---|---|
| `args` | `(arr bytes)` | the arguments after `ENTRY` |
| `env` | `(arr bytes)` | the environment as `NAME=value` entries, sorted bytewise (so the order never depends on the shell) |
| `stdin` | `bytes` | all of stdin, read once before the first step |
| `now` | `int` | wall-clock milliseconds, per step |
| `clock` | `int` | a monotonic clock in nanoseconds, per step: for durations (it never jumps when the wall clock is set; `examples/timeit.pure`) |
| `pid` | `int` | the program's process id (lock files, unique temporary names with `entropy`) |
| `entropy` | `bytes` | 32 random bytes, per step |
| `tty` | `int` | which of stdin, stdout and stderr are terminals: bits 1, 2 and 4 (`sys.color-ok tty env`: stdout is one and `NO_COLOR` is unset; `sys.paint sgr s on` wraps `s` in an ANSI style) |
| `cols`, `rows` | `int` | the terminal's size (stdout's, else stderr's or stdin's), asked each step so a resize shows; 0 without a terminal (`examples/columns.pure`) |
| `signals` | `int` | the signals received since the last step: SIGINT 1, SIGTERM 2, SIGHUP 4, SIGWINCH 8, SIGUSR1 16, SIGUSR2 32 (`sys.sig-int` ..., `sys.stopping`: 1 or 2). With this field a signal no longer kills the program: it ends the step's wait (`sleep`, `pull`, `wait`) at once, so the next step can stop children, answer connections and save its work. The same SIGINT, SIGTERM or SIGHUP again before a step has seen the first kills as usual (terminal restored), so a second ^C still stops a program stuck in a long step. Children share the terminal's process group, so ^C at a terminal reaches them too (`examples/ticker.pure`; `examples/echo.pure` stops on ^C) |
| `step` | `int` | 0, 1, 2, ... |
| `state` | any `T` | the previous step's `state`; the zero value of `T` on step 0 (0, `""`, `[]`, every field zero, a sum's first variant) |
| `files` | `(arr F)` | one entry per path in the previous step's `read` |
| `wrote` | `(arr int)` | 1 or 0 for each entry of the previous step's `write` |
| `dirs` | `(arr D)` | one entry per path in the previous step's `list` |
| `removed`, `made`, `renamed` | `(arr int)` | 1 or 0 for each entry of the previous step's `remove`, `mkdir`, `rename` |
| `locked` | `(arr int)` | 1 or 0 for each path of the previous step's `lock`: 1 if this program now holds it (or already did), 0 if another process does |
| `stats` | `(arr S)` | one entry per path in the previous step's `stat` |
| `ran` | `(arr Q)` | one entry per process in the previous step's `exec`, in its order |
| `chunk` | `bytes` | the next bytes of stdin, as many as the previous step's `pull` asked for (fewer only at the end) |
| `eof` | `int` | 1 once stdin has ended |
| `fetched` | `(arr R)` | one response per request in the previous step's `fetch` |
| `spans` | `(arr G)` | one entry per span in the previous step's `span` |
| `listening` | `(arr int)` | the bound port of each listener in the previous step's `listen` (0 if it failed; 1 for a Unix socket) |
| `conns` | `(arr C)` | each connection to a listener that is new, sent bytes or closed since the last step |
| `kids` | `(arr K)` | each long-lived child still running or ended since the last step: what it wrote since then |

**Output record:**

| field | type | effect |
|---|---|---|
| `out` | `bytes` | written to stdout after the step |
| `err` | `bytes` | written to stderr after the step |
| `code` | `int` | the exit status (low 8 bits) when the program stops |
| `again` | `int` | nonzero: perform the effects below and call the entry again; 0 (or absent): stop |
| `state` | `T` | handed to the next step; same type as the input's `state` |
| `read` | `(arr bytes)` | paths to read before the next step |
| `write` | `(arr W)` | files to write, in order, before the reads |
| `list` | `(arr bytes)` | directories to list before the next step |
| `unlock`, `lock` | `(arr bytes)` | exclusive advisory locks (`flock`) on files, created if missing: `lock` takes each without waiting (`locked` says whether it did; retry with `sleep`), held until `unlock` or the program ends; these run before every other effect (`examples/once.pure`: `flock -n` for cron jobs) |
| `mkdir` | `(arr bytes)` | directories to create, parents too (`mkdir -p`); first of the file effects |
| `remove` | `(arr bytes)` | files or empty directories to remove, after the writes and renames |
| `rename` | `(arr M)` | moves, after the writes |
| `exec` | `(arr P)` | processes to run after the removes, each to completion; results in this order |
| `jobs` | `int` | how many of the `exec` processes may run at once (default 1: one after another), and how many workers map `work` (default: every processor) |
| `symlink` | `(arr M)` | symbolic links, after the removes: a link at `to` whose target is `from` (`ln -s from to`); `linked` (`(arr int)`) says which were made |
| `chmod` | `(arr C)` | permission bits, after the links: `C` is `(path bytes) (mode int)` (`sys.mode`, 0 to `07777`); `chmodded` (`(arr int)`) says which took |
| `dial` | `(arr T)` | TCP exchanges, all at once, after `fetch`: results in `dialed` (`(arr X)`) in this order |
| `work` | `(arr W)` | values for the program's worker `ENTRY.work`, mapped in parallel; the next step's `done` holds the results in this order |
| `stat` | `(arr bytes)` | paths to describe (`lstat`) before the next step |
| `pull` | `int` | how many bytes of stdin the next step's `chunk` should hold |
| `partial` | `int` | nonzero: the pull returns what the first read brings (at least one byte unless stdin ended), so an interactive program answers each line as it is typed |
| `raw` | `int` | 1: the terminal on stdin reads key by key without echo for the next pull (with `partial`, one keypress a step: arrows arrive as `\x1b[A` ...; ^C still stops the program); 0: back to normal. The settings it had are restored on any exit, and on SIGINT, SIGTERM or SIGHUP before the program dies of it. No terminal: nothing happens (`examples/pick.pure`, a menu) |
| `start` | `(arr P)` | long-lived children to start (the `exec` record; `stdin` is their first input): ids 1, 2, ... in start order over the whole run |
| `feed` | `(arr F)` | bytes for children's stdin: `F` is `(id int) (data bytes) (close int)` (`sys.feed`; `close` ends that stdin once written) |
| `kill` | `(arr int)` | children to kill (their process group) |
| `wait` | `int` | how long to wait (ms; -1 = no limit) before the next step for a child to write or end, or a connection to open, send or close; 0 (default): only what is already there |
| `listen` | `(arr L)` | TCP listeners that last the whole run: `L` is `(host bytes) (port int)` (`sys.listen`; host `""` = 127.0.0.1, port 0 = any free port; a host that is an absolute path listens on a Unix socket there, replacing a stale socket file but never another file; its connections' `peer` is `unix`) |
| `reply` | `(arr R)` | bytes back on connections: `R` is `(id int) (data bytes) (close int)` (`sys.reply`), written without blocking; also sent when the program stops, like `out` |
| `sleep` | `int` | milliseconds to pause after the step's actions and before the reads, spans, listings, stats and pull the next step sees (at most a day): polling, retries with backoff |
| `span` | `(arr S)` | ranged reads before the next step: `len` bytes of a file from byte `at` (`at` < 0 counts from the end) |
| `fetch` | `(arr H)` | HTTP(S) requests to make, all at once, after the processes |

Effects run in this order after a step: `unlock`, `lock`, `mkdir`, `write`, `rename`, `remove`, `symlink`, `chmod`, `exec`, `fetch`, `dial`, `work`, then `listen`, `reply`, `start`, `feed`, `kill`, then `sleep`, then `read`, `span`, `list`, `stat`, the children's output and connections (`wait`) and `pull`. `M` is `(from bytes) (to bytes)`. `S` is `(path bytes) (ok int) (kind int) (size int) (mtime int)` (kind 0 file, 1 directory, 2 symlink, 3 other; mtime in milliseconds), and may also have `(mode int)` (the permission bits) and `(target bytes)` (a symlink's target, `""` otherwise): `sys.lstat`. `P` is `(argv (arr bytes)) (stdin bytes)` (`argv[0]` is searched in `PATH`), and `Q` is `(code int) (out bytes) (err bytes)`: the exit status, 128 + a signal, or -1 if it could not start; stdin is written while stdout and stderr are read, so large outputs cannot deadlock. A program that has `chunk` and `pull` streams its input instead of naming `stdin`. The element records are bound by name too: `F` has `(path bytes) (ok int) (data bytes)`, `W` has `(path bytes) (data bytes) (append int)` (create or truncate, or append), and `D` has `(path bytes) (ok int) (names (arr bytes)) (kinds (arr int))` (names sorted bytewise without `.` and `..`; kind 1 for a directory, 0 for anything else, symlinks included, so a walk never loops). `lib/sys.pure` declares them as `sys.file`, `sys.write` and `sys.dir`, with `sys.in`/`sys.out` for one-step programs. The pairs go together: a program with `files` must have `read`, `wrote` goes with `write`, and `dirs` with `list`.

A `span` element is `(path bytes) (at int) (len int)` (`sys.span`), and a `spans` element `(path bytes) (ok int) (at int) (data bytes) (size int)` (`sys.got`): the bytes read, where they start (the offset after clamping, so `at` -100 on a 60-byte file gives 0), and the file's size. Only the asked bytes are read (`pread`), so a program walks a file of any size a span at a time, reads its end first (a ZIP's central directory, the last lines), or looks things up in a large sorted file, with memory for one span. `ok` is 0 for a missing file or a directory; at most 1 GB a span.

Long-lived children (`start` → `kids`) outlive the step that starts them, unlike `exec`, which runs a process to completion. A `kids` element `K` is `(id int) (out bytes) (err bytes) (done int) (code int) (timedout int)` (`sys.kid`): the output since the last step, and once the child has ended (both pipes closed and reaped) `done` 1 with its status; it is reported once more after that and then dropped. A program knows its children's ids without being told (the k-th started is k), so it can feed one in the same step that starts it. Each child runs in its own process group; `timeout` kills it. Children still running when the program stops are killed. Up to 64 at once. A step that waits (`wait` -1) returns as soon as any child wrote or ended, so a program can converse with an interactive process (`examples/converse.pure` keeps one `sh` and sends it a command per answer) or show a command's output line by line as it comes (`examples/stamp.pure`).

Listeners (`listen` → `listening`, `conns`, `reply`) make a program a small TCP server without a framework: an OAuth loopback redirect for a command-line sign-in, a mock service for tests, a line protocol. A `conns` element `C` is `(id int) (port int) (peer bytes) (data bytes) (closed int)` (`sys.conn`): ids count accepted connections from 1, `peer` is `ip:port`, `data` is what arrived since the last step, and a connection is reported once more when it closes (by the peer, or after a `reply` with `close`), then dropped. IPv4 only; up to 16 listeners and 1,024 open connections. Waiting (`wait` -1) returns when any connection opens, sends or closes. `examples/echo.pure` serves several clients at once, keeping each one's unfinished line in the state by id. For HTTP serving with workers, the database and hot reload, `pure serve` remains the host (`docs/architecture.md`).

**Processes.** `P` is any of `(argv (arr bytes)) (stdin bytes) (env (arr bytes)) (dir bytes) (timeout int)` (`lib/sys.pure`'s `sys.cmd`, or `sys.job` with all five): `argv[0]` is searched in `PATH`; `stdin` is fed as the process reads; `env` entries `"NAME=VALUE"` set and `"NAME"` unset, over the program's own environment; `dir` is the working directory (`""`: the program's); `timeout` in milliseconds (0: none) kills the process and everything it started (it runs in its own process group). `Q` is any of `(code int) (out bytes) (err bytes) (timedout int)` (`sys.ran`, `sys.done`): the exit status, 128 + a signal (137 after a timeout), or -1 if it did not start (no such program, or no such `dir`). With `jobs` above 1, up to that many run at once (at most 64), their output collected separately; `ran` is still in the order of `exec`. `examples/par.pure` is `xargs -P` in 25 lines: four `sleep 1` commands with `--jobs=4` take 1.02 s.

**Sockets.** A `host` that is an absolute path (`/run/docker.sock`) dials that Unix socket (the port is ignored). `T` is any of `(host bytes) (port int) (send bytes) (timeout int) (max int) (shut int) (tls int)` (`sys.dial`) and `X` any of `(ok int) (data bytes) (error bytes)` (`sys.dialed`). Each entry is one exchange on its own TCP connection: resolve (IPv4 or IPv6, the resolver's order), connect, send, close the sending half if `shut` (so a server that reads to the end answers), and read until the server closes, `max` bytes (0: 32 MB) or `timeout` milliseconds (0: 10 s, at most 10 minutes). What arrived is kept when the timeout or `max` stops the read, so a line protocol that keeps the connection open still answers; `error` says what stopped it: `""` (the server closed), `timeout`, `max`, `reset`, `send`, `connect`, `resolve`, `bad host`, `bad port`, or `tls: ...` (a failed handshake or certificate check). With `tls` 1 the exchange runs inside TLS to `host` (AWS-LC; the in-tree client in lite builds and under `PURE_CRYPTO=own`), the server's chain checked against the trust store (`SSL_CERT_FILE`, else the system's) and its name; `shut` then sends close_notify after the bytes (`examples/nc.pure --tls`). `ok` is 1 when the server answered or closed cleanly. All of a step's exchanges run at once, a thread each (64 at a time). There is no TLS here (`fetch` speaks HTTPS) and no connection kept between steps. `examples/nc.pure` is `nc -N` in 15 lines: an HTTP/1.0 GET to a local server, a line protocol answered before `QUIT`, 266 KB echoed back intact, and `connect`/`resolve` failures with status 1.

**Parallel work.** A program whose output has `(work (arr W))` and input `(done (arr R))` declares a worker named after its entry, `(def ENTRY.work ((w W)) R ...)` (refused at start if it is missing or its types differ; neither W nor R may hold a db). After a step, the runtime forks up to `jobs` workers (default: the machine's processors, at most 256), hands them the items through a shared counter, and each sends every result back flattened by its type; the next step's `done` has them in the order of `work`, whatever order they finished in. The worker is a pure function, so `done` is exactly what a sequential map gives: the count is the same with `--jobs=1` and `--jobs=64`, and a test calls the worker directly. With `jobs` 1 the map runs in the program's own process, each item's scratch memory freed before the next. Sharing inside a result is not kept (a DAG comes back as a tree), and a worker that traps stops the run with its exit status. `examples/primes.pure` counts the primes below 10^8 (5,761,455) in segments of 2^21: 0.53 s with `--jobs=1`, 0.29 s with 2, 0.17 s with 4 (the sandbox's 4 processors; load and compile included), against 1.94 s for a bytearray sieve in Python.

**HTTP.** `H` is any of `(url bytes) (method bytes) (headers (arr bytes)) (body bytes) (timeout int) (save bytes)` (`lib/sys.pure`'s `sys.req`; method `""` is GET, a header is `"name: value"`, timeout in milliseconds without progress, 0 for 30 s, at most 10 minutes) and `R` any of `(ok int) (status int) (headers (arr bytes)) (body bytes) (error bytes) (size int)` (`sys.resp`; `size` is the body's length in bytes; header names lower-cased, `sys.header r "content-type"` reads one). All of a step's requests run at once, a thread each (64 at a time), through the runtime's own client: HTTP/1.1, TLS 1.3 and 1.2 over AWS-LC checked against the system's CA store (`SSL_CERT_FILE`), IPv4. The body streams as it arrives (content-length, chunked or to the close, one pass), so its size is bounded only by memory, or with `save` (a path, `sys.download url path`) only by the disk: the body is written to `PATH.part` and renamed to `PATH` once complete (removed on any failure), and `body` stays `""`. `examples/fetch.pure -o FILE` saved 300 MB (content-length and chunked) at 21 MB peak RSS in 0.4 to 0.5 s from a local server (sandbox), the same bytes kept in memory took 600 MB; the client used to stop at 32 MB. Redirects are not followed (the program sees the 3xx and its `location`). `ok = 0` means no response, and `error` says why: `bad url`, `bad method`, `bad header`, `resolve`, `connect`, `timeout`, `protocol` (also a body cut short) or `save` (the file could not be written). A program is its user's own tool, like curl, so the address policy of `pure serve`'s public endpoints does not apply. `examples/fetch.pure` is a small curl: 20 requests to a server that waits 0.5 s on each took 1.75 s in all (sandbox).

A failure is a value, never an exception: a file that cannot be read is `ok = 0`, a write that fails is a 0 in `wrote`. A trap (arena exhaustion, an array longer than 2^32) ends the run with exit status 3, as everywhere else, and names the function and line it happened in (`pure: out of memory (the arena's 12065 MB) or an array longer than 2^32 (resource trap) in oo.grow (oom.pure:3)`; "in a primitive" when it was C code). The arena stops at three quarters of the memory the process may use (a cgroup's limit, else physical memory; `PURE_ARENA_MB=N` sets it), so a program that runs out gets that message rather than the kernel's OOM killer. `PURE_MAX_STEPS` (default 10^8) stops a program that never clears `again`, with exit status 4: each step terminates, like every Pure call, and the step bound is the runtime's resource limit like `--max-steps` for flows.

## Memory between steps

Every step starts with an empty arena. Before it is reset, the runtime copies what the next step will see (the state, and the read, write and listing results) out of the arena by its type, keeping sharing, and frees the copy it made the step before. So a program's memory is one step's work plus its state, however many steps it runs. The arguments, environment and stdin are built once, outside the arena, and live for the whole run. A `db` in the state (anywhere in its type) is kept out of the arena the way a commit keeps a root (`db_keep`: the nodes the step made are copied to the refcounted heap, older ones gain a reference) and released with the generation it belongs to, so a map can grow across steps while each step's scratch is freed. `examples/uniq.pure` (`awk '!seen[$0]++'`, streaming) keeps the lines seen so far in a db: on 1,000,000 lines (32 MB, 941,725 distinct) it gives awk's output byte for byte. On 1,000,000 random 31-character lines (32 MB, 939,675 distinct) it takes 2.5 s at 111 MB peak, against 1.65 s and 107 MB for awk; on 1,000,000 short lines with 300,000 distinct, 0.82 s against awk's 0.67 s (sandbox Xeon). `uniq.mark` builds the db and the output in one loop over a record of both, so each new line costs one lookup and one insert, both in place (`docs/design.md`); what remains of the gap is the step boundary, where the leaves a step touched are copied out of the arena and the next step copies them again before its first insert.

Within a step, a loop whose every step ends in a scalar (a count, a sum, a flag) or in a value from before the loop gives its garbage back after each step: the compiled code returns the arena's bump pointer to where it stood before the first step, so a loop that formats, slices or concatenates per element runs in one element's memory however long it is (`rc_scalar` in `src/codegen.c`; production code under `pure run` and in compiled programs, `PURE_RECLAIM=0` turns it off). Summing the digits of the numbers below 10^7 with `bytes.format-int` took 306 MB before and 16 MB now, and 22% less time. Loops that build their result (arrays, bytes, a db) append or update in place instead (`docs/design.md`, loops that own their accumulator).

## Why effects are values

- **Tests are still pure functions of the code they execute.** A test calls the entry on a record: `examples/wc.pure` feeds `files` directly, including one that failed to read; `examples/tree.pure` walks a fake tree by handing it listings one level at a time. Selection, traces and the edit loop need nothing new.
- **Proofs see every effect.** What a program writes is a field of its result, so "never writes outside DIR" or "exits non-zero whenever a read failed" is an ordinary claim about the entry.
- **Determinism.** Given the same arguments, environment, stdin, files and clock, a run is the same. Listings and the environment are sorted for that reason.
- **No closures, no callbacks.** A multi-step program is a state machine whose state is a typed value, the same shape as flows (`docs/effects.md`).

## The library (`lib/sys.pure`)

Arguments: `sys.flag args "-v"`, `sys.option args "--out" default` (`--out=FILE` or `--out FILE`), `sys.option-int`, `sys.positional args vals` (the arguments that are not options, flags or the values of the options named in `vals`; everything after `--`; a lone `-`). The environment: `sys.env-get env "HOME" default`. Text: `sys.split s c`, `sys.lines` (drops a final newline and `\r`), `sys.words`, `sys.unlines`. Arrays: `sys.where keep` (the indices of nonzero entries), `sys.pick`, `sys.flatten`. Paths: `sys.path dir name`. Splitting, filtering and flattening are O(n): a count, then one loop writing an owned array in place (`docs/design.md`).

## Maps, sets and sorting

A map is a `db` value: a persistent B+tree from bytes to bytes (`docs/db.md`), built by folding `db-put`, read with `db-get`, walked in key order with `db-nth`/`db-next`, counted with `db-count`. A set is a map whose values are `""`. Sorting anything is by key with `lib/sort.pure`: `sort.order-bytes keys` (or `-ints`, `-ints-desc`) gives the stable permutation, and the caller permutes whatever the keys belong to. Counting, removing duplicates and grouping need no map: `sort.group-bytes keys` (or `-ints`) gives each key its group's id (a hash table in C, ids in order of first appearance), then `sort.tally ids` counts the groups and `sort.firsts ids` finds where each first appears. `examples/wordfreq.pure` counts the words of 22 MB this way in 0.48 s.

Typed maps built from whole arrays are `lib/map.pure` (`map<V>`, `imap<V>`), priority queues `lib/pq.pure` (over a db value), and regular expressions `lib/regex.pure`. For whole collections there is also `lib/sets.pure` (union, intersection, difference, dedupe and tallies over sorted arrays). Other libraries programs commonly need: `lib/text.pure` (replace, split and join on strings, padding, `{}` templates), `lib/csv.pure`, `lib/path.pure` (join, base, dir, normalize), `lib/glob.pure` (wildcard matching with `**`), `lib/utf8.pure` and `lib/case.pure` (Unicode lower/upper/title/casefold, as Python; `examples/caseconv.pure`), `lib/math.pure`, `lib/random.pure` and `lib/binary.pure`.

## Examples

```
pure run lib/bytes.pure lib/sys.pure examples/grep.pure grep.main PATTERN < FILE                  # streaming filter (pull/chunk)
pure run lib/bytes.pure lib/sys.pure examples/runner.pure run.main [--dir=DIR] CMD ARGS...     # exec, mkdir, write, rename, stat, remove
pure run lib/bytes.pure lib/sys.pure examples/par.pure par.main [--jobs=N] [--dir=DIR] [--timeout=MS] CMD...  # exec in parallel, env, dir, timeout
pure run lib/bytes.pure lib/text.pure lib/path.pure lib/sys.pure examples/install.pure inst.main SRC DIR [--mode=755]   # symlink, chmod, lstat modes and targets
pure run lib/bytes.pure lib/sys.pure examples/uniq.pure uniq.main [--count] < FILE   # a db in the state across streaming steps
printf 'PING\r\n' | pure run lib/bytes.pure lib/sys.pure examples/nc.pure nc.main HOST PORT [--keep] [--timeout=MS]   # one TCP exchange
pure run lib/bytes.pure lib/math.pure lib/sys.pure examples/primes.pure primes.main N [--jobs=K]   # parallel work: a worker per processor
pure run lib/bytes.pure lib/sys.pure examples/wc.pure wc.main [-l] FILES...        # wc: lines, words, bytes
pure run lib/bytes.pure lib/list.pure lib/sys.pure examples/tail.pure tail.main FILE [-n N]   # ranged reads from the end (span/spans)
pure run lib/bytes.pure lib/sys.pure examples/waitfor.pure wf.main PATH [--timeout MS]   # stat with backoff (sleep)
pure run lib/bytes.pure lib/sys.pure examples/calc.pure calc.main   # interactive: each typed line answered at once (partial pulls)
pure run lib/bytes.pure lib/sys.pure examples/stamp.pure stamp.main CMD ARGS...   # a long-lived child's lines as they arrive, timestamped
pure run lib/bytes.pure lib/sys.pure examples/converse.pure cv.main 'cd /tmp' pwd   # one shell, a command per answer (start, feed, kids, wait)
pure run lib/bytes.pure lib/sys.pure examples/echo.pure echo.main [PORT] [--max N]   # a line server: listen, conns, reply; ^C answers, closes, stops
pure run lib/bytes.pure lib/sys.pure examples/ticker.pure tk.main [--every MS]   # ticks until ^C/SIGTERM (signals); SIGHUP restarts, SIGUSR1 reports
pure run lib/bytes.pure lib/sys.pure examples/tree.pure tree.main [DIR] [--depth N] [--out=FILE]
printf 'widget,3,19.99\n' | pure run lib/bytes.pure lib/sys.pure lib/decimal.pure examples/invoice.pure inv.main --rate 0.0825   # exact money
pure run lib/bytes.pure lib/sys.pure lib/sort.pure examples/wordfreq.pure wf.main [--top N] < FILE   # the most frequent words
pure run lib/bytes.pure lib/sys.pure lib/sort.pure lib/stats.pure lib/fm.pure lib/float.pure examples/timeit.pure ti.main --runs 20 'CMD'   # min/median/mean/max wall time (clock, exec)
seq 1 1000 | pure run lib/bytes.pure lib/sys.pure lib/sort.pure lib/stats.pure lib/fm.pure lib/float.pure examples/summary.pure sm.main   # count, mean, stdev, percentiles
```

`wc` matches coreutils' line and byte counts on every file in `src/` and `docs/` and its word counts except where a "word" has no printable ASCII byte (a lone `≠`: coreutils does not count those), reports `wc: FILE: cannot read` with status 1 for a missing file, and counts stdin when no file is named. `tail` reads a file backwards 64 KB at a time and matches coreutils' `tail -n` byte for byte (on a 22 MB file, N from 0 to all 150,520 lines); the last 20 lines of a 32 MB file take 20 ms at 20 MB peak, the last 200,000 lines 0.12 s. `tree` lists `/usr/share` (29,728 paths, one listing step per level) in 0.19 s including load and compile, against 0.03 s for `find` (sandbox Xeon; `time (pure run ... tree.main /usr/share | wc -l)`).

## Limits and next steps

- `pure build` of a program entry writes a **compiled program**: the runtime alone with the program's machine code appended (`src/cli.c`, `image_write`), no reader, compiler or prover inside. `make` builds two runtimes from the same source with `-DPURE_RT`, where `main` only runs an appended image and the linker drops everything else: `build/pure-rt` (with AWS-LC, 3.3 MB stripped) and `build/pure-rt-lite` (no AWS-LC, 232 KB), used when the entry's closure reaches no crypto primitive and the program has no `fetch` (the lite runtime refuses an image that says otherwise). The payload holds the symbol names in id order (left-out definitions only as placeholders), the type tables, the records, and each function of the entry's closure and its worker as the production code this compiler generated, the code production-mode tests run; the runtime copies it into its code region and fills the slots, so an image runs with no compile step. `pure build lib/bytes.pure lib/sys.pure examples/wc.pure wc.main -o wc` gives a 414 KB executable (sandbox Xeon: 3.8 ms per run of `wc AGENTS.md` over 100 runs, against 5.0 ms for the source bundle, 2.4 ms for coreutils' `wc` and 1.6 ms for `/bin/true` in the same loop). `make arm64` builds `build/pure-a64-rt` and `build/pure-a64-rt-lite` too, so `qemu-aarch64 build/pure-a64 build ...` writes a statically linked ARM64 executable: `wc` is 1.26 MB, most of it static glibc. An image targets the machine of the runtime beside the compiler that wrote it (`PURE_RT=PATH` names another). `--source` writes the old **bundle** instead: this `pure` binary with the program's source, which compiles at every start. Static glibc's `getaddrinfo` (used by `dial`) needs the system's NSS libraries for names outside `/etc/hosts` and DNS.
- Streaming: `pull`/`chunk` read stdin in pieces (`examples/grep.pure` filters 15 MB in 0.41 s holding one 64 KB chunk plus a partial line), and `out` is written after every step.
- Permissions and symbolic links are effects (`chmod`, `symlink`, `lstat`'s `mode` and `target`); owners, hard links and timestamps are not. Sockets are one-shot exchanges (`dial`, TCP or Unix, optionally TLS): no connection kept between steps. Processes are run to completion within a step: a long-lived child that the program talks to step by step is not supported.
