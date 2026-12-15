# Running Pure in production

An earlier review pointed out that Pure had never run in production: every number came from a sandbox. This document
is the production-readiness pass that can be done without cloud accounts: what a server does when it is stopped,
restarted, deployed, overloaded, attacked by slow clients or crashes, what an operator can watch, and the tests that
check each of those under load. The rest (what needs a real machine or account) is listed at the end.

The host side is `src/hostops.c` (#included by `src/host.c`); nothing in it speaks a protocol (`docs/architecture.md`).

## Stopping

`SIGTERM` (or `SIGINT`) no longer exits on the spot. Each worker:

1. accepts what the kernel already queued for its listener, then closes the listener and the health port, so new
   connections go to whoever else listens on the port (a takeover's new server) or are refused;
2. closes connections with nothing in flight, keeps reading the ones whose message has started, answers every message
   already received (a commit's answer still waits for the commit to be durable), and closes each connection right
   after its answer leaves, in the same flush;
3. starts no new `--tick` run and lets running ones finish;
4. exits when nothing is in flight, or at `--drain-ms N` (default 10000), cutting what is left.

The first worker forwards the signal to the others (so `kill PID` stops the whole server, not only under systemd),
waits for them, and only then writes one checkpoint: a restart replays nothing. A connection accepted in the last
second before the stop gets a second to send its message.

The answer sent while stopping carries no `connection: close` header (the host does not speak HTTP), so a keep-alive
client that sends its next request at the same instant sees the connection close under it. Clients resend such a
request on a new connection (browsers, curl, urllib3 and Go do so for idempotent requests; for a POST it depends on the
client). `tests/takeover.py` counts these separately: 5 to 9 per stop with 4 keep-alive connections each sending the
next request the moment the answer arrives, none on connections that are not reused. A framework-level fix (the input
record telling `http.send` to add the header) is listed below.

Measured (`examples/db.pure`, 2 workers, 8 clients inserting, sandbox): before this change a `SIGTERM` under load reset
8 in-flight requests; now none fail, every acknowledged insert is read back after a restart, and the restart reports
`replayed 0 commits`.

## Zero-downtime restarts: `--takeover`

```bash
pure serve FILES main ... --db DIR --takeover        # what `systemctl reload pure` runs
```

A server writes its pid to `--pid-file FILE` (default `DIR/serve.pid`) once every worker listens. `--takeover`:

1. compiles the program (so a program that cannot compile never stops the old server);
2. binds its listeners beside the old server's (`SO_REUSEPORT`; one socket per worker, made before the fork);
3. sends `SIGTERM` to the pid in the pid file: the old server drains as above; connections in its accept queue move to
   the new listeners (`net.ipv4.tcp_migrate_req = 1`, Linux 5.14+, which `install.sh` sets) or are accepted by it
   before it closes;
4. waits for the database lock (up to `--drain-ms` + 60 s), opens the database (the old server checkpointed, so
   nothing to replay) and forks its workers;
5. tells systemd `MAINPID=` and `READY=1`, writes the pid file, and the command returns 0. It returns 1, and says
   whether the old server was already told to stop, if the new server did not come up.

Connections that arrive between steps 2 and 4 wait in the new listeners' queues instead of being refused.

Measured (`tests/takeover.py`: 2 workers, 8 clients, half on keep-alive connections, half on a connection per request,
sandbox): the command returns in 60 to 70 ms, no request fails, the slowest request waits 54 ms; every acknowledged
insert is read back after a further restart, which replays 0 commits. Six earlier runs of the same handover: 0 failed
requests in five, one reset in one.

What a takeover cannot do: a program whose `(table ...)` layouts differ from the database stops at startup after the old
server was told to stop. Run `pure migrate` first (with the server stopped, or through the primary in the networked
setup, `docs/db-server.md`); `deploy/deploy.sh` rolls back to the previous release when the new one does not come up.
Hot reload (`--reload`, `docs/reload.md`) remains the way to change code without any new process when the change is one
a reload accepts.

## Supervision and crash recovery

Workers are processes that share the database's committed heap, its control block and process-shared mutexes. A worker
that dies outside a call (a fault in C code, an OOM kill, `kill -9`) may die holding the commit lock or halfway through
changing the heap, and nothing records which. So no worker is restarted alone: the first worker notices (`SIGCHLD`), logs
which worker died and how, kills the others and exits 70; the service manager starts the server again and the database
recovers from its file as after any crash (`docs/db.md`). The same holds for the follower of a local copy
(`--primary`). Workers die with the first worker (`PR_SET_PDEATHSIG`), so nothing keeps serving an abandoned heap.

Faults inside a call are not crashes: they trap, the call is answered by `--trap`, and the worker goes on.

Checked: `kill -9` of one of 3 workers stops the server within a turn with
`pure serve: worker 3439 was killed by signal 9; ... exits 70`. With `--primary`, a worker blocked waiting for its
copy gives up after 10 s first, so that case takes up to 10 s.

## Limits

| Flag | Default | What it bounds |
|---|---|---|
| `--max-conns N` | `RLIMIT_NOFILE` - 128 - 2 x workers (the hard limit is raised to first) | open connections per worker; at the limit the worker stops accepting until one closes, and new connections wait in the kernel's queue |
| (out of descriptors) | | `EMFILE`/`ENFILE` pauses accepting for 100 ms and logs once per 10 s. Before, the listener stayed readable and the worker spun a whole core (measured: 3 s of CPU in 3 s with 60 connections over a limit of 40; now 0.01 s) |
| `--idle-ms N` | 60000 | a connection with nothing in flight and no byte for N ms is closed; connections holding live state or topics (`docs/live.md`) are exempt, their liveness is the program's |
| `--read-ms N` | 30000 | a message not whole N ms after its first byte, or a spooled body that stalls N ms, closes the connection: trickling clients cannot hold every slot |
| `--drain-ms N` | 10000 | the longest a stop waits |
| per message | | 64 MiB of unconsumed input per connection (as before), `--max-spool`, the arena's memory limit and `--max-steps` (`docs/loops`, `docs/effects.md`) |

`0` turns `--idle-ms`, `--read-ms` and `--max-conns` off.

## A full disk: `tests/diskfull.py`

When the disk fills, `pure serve --db` refuses commits and keeps serving reads (`src/dbstore.c`, `dbs_full_check`). A commit goes ahead only if the data file already holds, allocated with `fallocate`, its record, two segments of padding and `PURE_DB_RESERVE_MB` (default 64) for the checkpoint after it. Otherwise nothing is written, the call ends as a database trap and `http.trap` answers `503` with `retry-after: 1`. A checkpoint allocates room for what it writes before it starts: without room for cleaning it only checkpoints, and without room for that it is put off (the log holds every commit). A compaction starts only if the free space holds a copy of the live data. Once space is freed, the next commit allocates it and writes resume, without a restart. The health line shows `full N`, the count of refused commits, and stderr notes it at most every 10 s. Replicas cannot skip a commit, so a full copy stops with a message and catches up after a restart. `pure query --write`, `pure migrate` and `pure load` stop with "disk full" and commit nothing more. A failed `fdatasync` still stops the server: after it, the page cache may have dropped dirty pages, so only recovery from the log is safe.

`sudo python3 tests/diskfull.py` (needs root to mount a 160 MB tmpfs) fills the disk with 512 KB writes. Last run (sandbox Xeon): 149 writes acknowledged, then 503; a read and a count still answered 200; after the tmpfs grew, writes answered 201 again; a restart recovered all 150 acknowledged writes.

## Health and metrics

The health port (`--health-port N`) answers one line, now with the server's totals first:

```
ok pid 3143 workers 2/2 stuck 0 connections 10 served 3966 answered 3966 p50-us 128 p99-us 1024 idle-closed 0 slow-closed 0 accept-paused 0 worker 0 calls 1980 version ... commit ... durable ...
```

The first word is `degraded` when a worker is gone or its event loop has not turned for 5 s (each loop turns at least
once a second). Workers publish their counters in a shared page; any worker answers for all of them. A load balancer
uses a TCP check on the port, or matches `ok`; an HTTP check goes to a route of the program's own.

`--metrics FILE` rewrites FILE (by rename) every 5 s in the Prometheus text format: workers, stuck workers,
connections, accepted, calls, traps, closed idle/slow, accept pauses, dropped log lines, the database's commit,
durable commit, file, disk and live bytes, and `pure_answer_seconds`, a histogram of the time from a message's first
byte to its answer leaving (durable wait included) in power-of-two buckets from 2 µs. The file is meant for node_exporter's textfile
collector, the CloudWatch agent or any agent that reads files; the core serves no metrics protocol of its own.
`deploy/pure-serve` writes `/run/pure/metrics.prom`.

## The networked database under faults: `tests/chaos-db.py`

A 3-member cluster (`--cluster`, `--failover-ms 1000`, each member on its own loopback address: 127.0.0.11 to .13), an
application server with 2 workers on a local copy (`--primary` the three), 8 keep-alive connections inserting, and a
random fault every few seconds: `kill -9` of the primary or of a follower (restarted 1 to 2 s later), `SIGSTOP` of the
primary for 3 s, the primary cut off from the other members for 4 s while still reachable by the application server
(iptables; the split-brain case), a follower cut off for 3 s, and `kill -9` of an application worker (the server exits 70
and is started again). Afterwards: every acknowledged insert is read back; rows stored minus rows acknowledged is at most
the number of inserts whose outcome was unknown; the three members, stopped, hold the same commit and the same rows.

Cluster members now dial each other from their `--bind` address, so firewall rules (and these partitions) can name
members by address.

**Found and fixed.** A member that comes back with a tail the others never acknowledged (it was the primary, was
stopped or cut off, and the others elected another) moves its data aside and re-executes itself to copy the database
afresh. The re-executed image inherited the old listening socket and died with `db: cannot listen`, so the cluster
silently ran on two members, and the next fault to either lost the quorum (every follower fault then made the primary
step down for lack of a lease). Every descriptor is now close-on-exec before the re-exec.

Runs (sandbox, 4 vCPUs shared by three members, the application server and the load):

| Run | Faults | Acknowledged | Unknown outcome | Stored | Lost | Members agree |
|---|---|---|---|---|---|---|
| 40 s, seed 1 (after the fix) | 9 | 92,343 | 18 | 92,346 | 0 | yes, commit 92,350 |
| 120 s, seed 7 | 28 (8 primary kills, 6 primary partitions, 3 stops, 8 follower kills, 3 follower partitions) | 274,708 | 48 | 274,714 | 0 | yes, commit 274,732 |

## Memory over a long run: `tests/soak.py`

The feed app (`examples/app/feed.pure`: sessions, JSON, HTML, tables, live topics, cached fragments) with 2 workers and a
mixed load (25% posts, feeds, profiles, `/me`, the HTML page, 404s; half the clients on a connection per request),
sampling each worker's anonymous memory, descriptors and the database file every 15 s.

- Reads only (`SOAK_WRITES=0`), 2 minutes, 1.07 million requests: anonymous memory 35.9 MB at every sample, descriptors
  flat.
- With writes (25% posts), 15 minutes: 8.73 million requests, 1.79 million commits, the database file from 64 MB to
  1.24 GB. Anonymous memory rose to 184 MB (both workers) in the first 75 s while the `(cached ...)` caches filled,
  then 187 MB at 4 minutes, 192 MB at 9 and 197.5 MB at 14: steps, each when the database file had grown by hundreds of
  MB, flat in between (10 consecutive samples at 192.2 MB over 1.1 GB). Descriptors 30 to 37 throughout, 0 failed
  requests; p50 128 µs, p99 1 ms from first byte to answer.

The steps are one buffer: a checkpoint's node record (`dbs_em`, `src/dbstore.c`), found with an allocation hook
(`em_put_leaf` -> `bput` reallocs of 0.86, 1.7, 3.4, 6.9 and 13.9 MB as checkpoints grew). It is filled up to the end
of an 8 MB segment and then appended, so it doubles to at most twice a segment, and the sizes it passed through stay in
the malloc heap: about 32 MB per worker at most, whatever the database's size. `tests/soak.py` fails above that, when
descriptors grow, or when a request fails.

Anonymous memory grows until the `(cached ...)` caches are full (`--cache-mb`, 64 MB per worker by default, CLOCK
eviction after that) and then stays level; the committed database heap is shared memory and returns to the size-class
free lists at each checkpoint (`docs/db.md`). The database file grows with the rows written. Resident memory also counts
the database file's pages in the page cache, which the kernel reclaims under pressure.

Rerun 2026-12-15 for 30 minutes with 8 clients (`python3 tests/soak.py 30 8`): 12.2 million requests, 2.9 million
commits, the database file from 144 MB to 2.1 GB. Anonymous memory 205.2 MB (both workers, cache full) from minute 5 to
minute 30, +0.00 MB per 10 minutes over the second half; the malloc heap (`pure_heap_bytes`) 230.5 MB throughout the
second half; descriptors 32 to 37; no failed request; p50 128 µs, p99 1 ms.

**Pure Draw: `tests/soak-draw.py`.** The drawing app's real server (`--db`, `--push`, the built front end) with rooms of
4 editors, each on a WebSocket putting 1 to 3 changed elements every 50 to 200 ms and reading the others' changes
(pushed), rejoining its room from scratch now and then, plus page loads and file downloads. It samples the malloc heap
less what the function cache holds (`pure_heap_bytes - pure_cache_bytes`), which is what a leak would move. The first
run found the heap creeping up by about 100 bytes per put after the cache was full, and not at all with
`--cache-mb 0`: the cache counted the bytes of its entries but not their malloc headers, and Draw fills it with
many small entries (a room's delta after each editor's cursor), so a full cache held more than its budget. The cache
now counts whole blocks (`memo_blk`, `src/memo.c`). After the fix, 15 minutes, 16 editors in 4 rooms: 115,000 puts, 1,201 rejoins, 35,000 pages and files. The heap less
the cache stayed between 64.5 and 65.0 MB (both workers) from minute 2 to minute 15 (+0.18 MB per worker over the
second half); anonymous memory rose while the cache filled to its 64 MB per worker and was level from minute 12.5
(174.5 to 175.1 MB); descriptors 44 throughout; no failed request.

The metrics file (`--metrics`) has `pure_heap_bytes`, `pure_cache_bytes`, `pure_code_bytes` and `pure_swaps_total`,
summed over the workers, so the same check can run against a production node.

## A node: `deploy/`

```
deploy/install.sh APP_DIR     # once, as root, on an AArch64 Linux instance with build/pure-a64 (make arm64)
deploy/deploy.sh APP_DIR      # every later version
```

- `install.sh` installs the binary, `pure-serve`, the units and `/etc/pure/serve.env` (`PURE_WORKERS` = vCPUs), puts the
  program in `/srv/pure/releases/initial` with `/srv/pure/app` linking to it, and sets
  `net.ipv4.tcp_migrate_req = 1` and `net.core.somaxconn = 4096`.
- `pure-serve` is the server's one command line (`PURE_PORT`, `PURE_HEALTH_PORT`, `PURE_DRAIN_MS`, `PURE_ARGS` from
  `serve.env`).
- `pure.service` is `Type=notify` with `NotifyAccess=all`: `READY=1` once every worker listens, and a takeover moves the
  service to the new server with `MAINPID=`. `ExecReload` is `pure-serve --takeover`, so `systemctl reload pure` is a
  restart without refused connections. `Restart=always`, `RestartSec=200ms`, `TimeoutStopSec=60` (above
  `--drain-ms`), `LimitNOFILE=1048576`, and the existing sandboxing.
- `deploy.sh` copies the files to `/srv/pure/releases/VERSION` (`pure version` of the files in the order the server
  loads them), runs their tests and hands the release to `activate.sh`. That points `/srv/pure/app` at the release and
  sends `SIGHUP` (`pure-serve` runs `--swap`): the server applies the changed definitions in place in milliseconds. When a
  swap cannot do it (files added or removed, a new binary, a refused swap), it runs `systemctl reload pure` (a takeover).
  If neither reports `ok` and the new version, the link goes back to the previous release. `rollback.sh [VERSION]` is
  the same in reverse. Fleets, the S3 release store and the supported AWS topologies: `docs/deploy-aws.md`.
- Backups (`pure-backup.timer`, shipping to S3) are unchanged: `docs/backup.md`.

### Checklist for a first production node

1. An instance (Graviton, `c8g`/`m8g`), a separate gp3 volume for `/var/lib/pure` (ext4 or xfs, `noatime`).
2. `make arm64`, copy the checkout, `deploy/install.sh APP_DIR`.
3. A load balancer (ALB or NLB) to port 8080, health check on 8081 (TCP), deregistration delay above `--drain-ms`.
4. TLS at the load balancer (the host serves plain TCP to it).
5. `/etc/pure/backup.env` with the bucket, the instance role allowed to put there (`docs/backup.md`).
6. node_exporter with `--collector.textfile.directory=/run/pure` (or the CloudWatch agent on the same file); alerts on
   `pure_workers` below `PURE_WORKERS`, `pure_workers_stuck`, the p99 of `pure_answer_seconds`, the age of the newest
   backup, disk use of `/var/lib/pure`.
7. Logs: the journal (`journalctl -u pure`) or `--log FILE` with the framework's access line (`docs/logging.md`).

## What still needs a real machine or account (for Nat)

- **A run on Graviton.** ARM64 has only run under qemu. Every number here is the sandbox's x86-64 Xeon.
- **systemd itself.** The sandbox has no systemd (pid 1 is not an init): `Type=notify`, `MAINPID=` handover on reload,
  `Restart` on exit 70 and the sandboxing options are written to the documentation but unexercised. First thing to try
  on an instance: `systemctl reload pure` under load, then `kill -9` of a worker, then `systemctl stop pure`.
- **A load balancer in front.** ALB keep-alive to targets, deregistration delay and health checks against the drain.
- **EBS behaviour:** `fdatasync` latency on gp3/io2 (it bounds commit latency), crash-consistent snapshots as backups.
- **S3 shipping and restore drills** against a real bucket and instance role.
- **A multi-node cluster across availability zones:** the chaos test runs on one machine, where partitions are iptables
  rules and latency is loopback's.
- **Real traffic and real clients** (browsers, mobile apps) during a takeover, especially POSTs on reused keep-alive
  connections.
- **Monitoring wiring:** node_exporter or CloudWatch agent, alert routing.

## Next steps

- Tell `http.send` that the server is stopping (an input field) so the last answers carry `connection: close`.
- Check a new program's table layouts against the running database (read-only) before a takeover stops the old server.
- A worker blocked on its copy (`--primary`) could notice the follower's death sooner than its 10 s wait.
