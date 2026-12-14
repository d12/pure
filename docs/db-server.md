# The database over the network: a primary, replicas and application servers

Status: built (`src/dbnet.c`). Stage 1: `pure db serve` runs a database as a network server (the primary), `pure db replica` keeps a copy of it, and `pure serve ... --primary HOST:PORT` runs an application on its own local copy, committing through the primary; connections are authenticated with a shared key, and every worker keeps one connection to the primary. Stage 2: the primary can run conflicting transactions itself (`--app`), and workers pipeline the commits of a loop turn. Stage 4: TLS 1.3 on every connection, `pure migrate` and `pure db deploy` against a live primary, and clusters with synchronous replicas and automatic failover. Measurements and what is not built yet are at the end.

Until now the database lived inside the application process: `pure serve --db DIR` workers share one durable B+tree in memory and on disk (`docs/db.md`). That keeps every guarantee but ties the application to one machine. Nat (2026-12-14) asked for a database server that works over a network, with connections, connection pooling and read replicas, in a way that keeps the project's goals. This document is the design and the state of the build.

## What has to survive

Three properties carry the project, and a networked database must not cost any of them:

1. **A handler is a pure function of `(db, input)`.** Tests are exact, conflicting writes rerun without side effects, and proofs talk about the database as a value. A remote database must still hand the handler a whole, immutable version.
2. **Commits are serializable and durable.** An acknowledged commit survives a crash, and no client ever sees data a crash could take back.
3. **Reads cost microseconds.** A handler does many small reads (an index lookup, then the row, then a page of a range); at a network round trip each, the 2x read advantage over Postgres measured in `docs/db.md` turns into a 50x loss.

## The design: every reader holds a copy, one writer orders the commits

```
             commits (snapshot, read log, write set)                 log (TXN records, durable only)
 app server ───────────────────────────────────────►  primary  ─────────────────────────────────────►  replica
  (workers on a local copy) ◄──── DONE n / CONFLICT n ─────── (pure db serve)                         (pure db replica)
        ▲                                                         │                                        │
        └──────────────────────── log ─────────────────────────────┘ ◄─ or from a replica (--follow) ───────┘
```

- **The primary** (`pure db serve --db DIR`) is the one place commits are decided and made durable. It is the same store as a single-node database (`src/dbstore.c`: hash-chained TXN records, group commit, checkpoints, segments, compaction), run by one process with an event loop instead of by application workers.
- **A copy** is also the same store. It changes only by replaying the primary's TXN records in order through the ordinary commit path, so it holds exactly the primary's versions, under the same commit numbers, with byte-identical TXN payloads. A copy checkpoints, cleans and compacts its own file on its own schedule.
- **An application server** (`pure serve FILES ENTRY --db DIR --primary HOST:PORT`) keeps a copy in `DIR`. Its workers run handlers on the copy's newest version, exactly as they run on a single-node database: reads are local memory reads, with no round trip and no change to the handler, the language or the generated code. A separate follower process applies the primary's log to the copy.
- **A replica** (`pure db replica --db DIR --follow HOST:PORT`) is a copy with no application: it serves the log and copies onwards (fan-out, so the primary ships the log once per replica rather than once per application server), and it is a standby and a source for backups (`pure backup` reads its directory as it reads a primary's).

Every reader holds a copy because that is the only way to keep property 3 without giving up property 1: a handler gets a whole version at memory speed. The cost is disk and memory on each application server (the copy is the database's size; at 1M users in `bench/db` that is 2.1 GB after import, read in place through the page cache), and a replication delay, which the read rules below hide.

### Commits: optimistic, validated by the read log

The single-node server already logs, for each production handler, the key intervals it observed (`db-get`, `db-seek`, `db-next` and the rest log what they looked at; puts and deletes log their key; `db-empty`, `db-count` and the like log everything) and rebases a raced commit when no intervening commit touched them (`docs/db.md`, "Raced writes keep their result when they can"). The networked commit is the same check, moved to the primary:

1. A worker runs the handler on its copy at commit `s`. If the result's database differs from the input, it sends `COMMIT(s, read log, write set)`.
2. The primary, under its commit lock, looks at the TXN records of commits `s+1 .. current`. If none of their keys lies in the read log, the handler would have computed the same result on the current version (it is a pure function of what it read), so its write set applied to the current version is exactly the serial result: the primary applies it, appends one TXN record and answers `DONE n` after the group `fdatasync` that covers it.
3. Otherwise it answers `CONFLICT n`. The worker waits until its copy holds `n` and reruns the handler there. A rerun has no side effects to undo, because the handler is pure.

This is serializable: every committed transaction read exactly the state it would have read in the serial order the primary's log defines. It is the scheme FoundationDB uses (read versions, read conflict ranges checked by resolvers), with the read set coming for free from the language: no handler declares anything.

**Hot keys.** When every transaction writes one key (a counter, a table's id sequence), the copy with the most replication delay always loses: its snapshot is a little older, so its commit always conflicts. With one application server behind a replica and two on the primary, that server ran 73 commits/s while the others ran 2,400 and 3,000. So a worker whose commit conflicts twice asks for the commit lock (`LOCK`): the primary grants it when no other connection holds it, answering with its current commit `n`, and holds every other connection's commits until the holder commits, unlocks, disconnects or goes quiet for 100 ms. The holder reruns on its copy at `n`, which nothing can overtake, so its commit validates at once. The same run gave 2,400, 1,500 and 1,100 commits/s. This bounds unfairness; it does not make a hot key fast. The next two sections do.

### Hot keys: the primary reruns the transaction

The single-node server makes a hot key cheap by rerunning a raced handler under its commit lock, in shared memory, where many reruns join one group commit. Every typed table has such a key (its id sequence, `T.seq-key`, which each insert bumps), so this is the common case for inserts, not a corner.

`pure db serve --db DIR --app FILES... [--config FILE]... [--app-key NAME=FILE]...` loads the application's own code. Both sides compute a fingerprint: the BLAKE3 of the files' version (the hash `pure version FILES` prints, so the same files in the same order), of the `--config` files' bytes, and of the key material (`--key NAME=FILE` on the application server, `--app-key` on the primary). The primary sends its fingerprint in the handshake. When it equals the worker's, the worker's commits also carry the fingerprint, the entry's name and its input record (a word encoding of the typed value: ints as words, bytes length-prefixed, arrays, records and sums field by field). A commit whose read log conflicts is then not sent back: the primary runs the entry on its current version under its lock, commits the result (it joins the turn's group commit), and answers `DONE` with the rerun's output record. That output is exactly what the worker would have computed on the version the primary ran it on, because the entry is a pure function of `(db, input, config)` and both sides run the same code with the same configuration and keys; the input record already carries the request's clock and entropy. A trap on the primary (a missing key, an exhausted arena) answers `CONFLICT`, and the worker reruns as before. Without `--app`, or after a deploy that changed the code on one side only, fingerprints differ and commits fall back to stage 1's path.

What the primary runs is limited to entries of the shape `(def E ((d db) (x I) [config]) O ...)` whose output record `O` holds one `db` field: request handlers (measured below), and `--tick` steps and `--push` entries of that shape (wired the same way, not exercised yet). Flow entries (sums) keep the stage 1 path.

### Deploys: the program follows to the primary

`pure db deploy FILES --primary HOST:PORT [--key FILE] [--tls-ca FILE]` sends the application's files (the same files, in the same order, as the primary's `--app`) to a running primary. The primary applies them the way `pure serve --reload` applies a save (`docs/reload.md`): only the forms in changed bytes are parsed, only changed definitions are installed (one `put_group`, all or nothing) and compiled, and each slot is one pointer store, between two frames of its single-threaded loop, so no rerun ever runs a mixture. A save that does not check (a type error, a call to a removed definition) is refused with the compiler's message and the old program keeps running. On success the primary writes the files over its `--app` paths (so a restart loads the same), computes its new fingerprint, and binds the config record again at the next rerun.

Workers learn the new fingerprint without dialling again: every `CONFLICT` carries the primary's current fingerprint, and the first one after a deploy switches a matching worker to commits the primary can rerun (and to pipelining). A worker still on the old program sees a fingerprint that differs and keeps the stage 1 path, which is correct for any mixture of versions during a rolling deploy; only one version at a time gets reruns on the primary. The deploy order is: `pure migrate --primary` if tables changed, `pure db deploy`, then roll the application servers. A different set of files (one added or removed) still needs a restart of the primary with the new `--app`; so does a change to its `--config` files or keys.

Sandbox, `examples/db.pure` hot-counter POSTs, 16 connections, 4 workers on a server whose program differs from the primary's in one string: 5.0k req/s (every conflict rerun on the worker), `pure db deploy` of that file (1 form parsed, 1 definition changed, 3.8 ms on the primary), then 14.5k req/s with 53,900 conflicts rerun on the primary; a deploy with a type error was refused with the compiler's line and message.

### Pipelined commits

A worker no longer waits for each commit before running the next message. When the primary can rerun its transactions (the fingerprints match), a handler that wrote sends its commit and the worker goes on with the next ready connection; the connection that wrote waits (its later pipelined messages stay unread, so they see their own writes). After the turn's events, the worker reads every answer in order, waits once for its copy to reach the highest commit, and applies each answer: its own encoded result if the commit stood, the primary's output if the primary reran it, or a blocking rerun if the answer was `CONFLICT`. Then each connection goes on with its next message. One worker thus keeps as many commits in flight as it has connections with a ready request, and they share one round trip and one `fdatasync`.

The primary syncs as the single-node host does: inline when no `fdatasync` is in flight (lowest latency for a lone commit), otherwise on a sync thread while the event loop goes on reading and validating commits that join the next sync.

### Durability and what a client can see

- The primary answers a commit only after the `fdatasync` that covers its record, and ships records to copies only up to the durable commit. A copy therefore never holds a version that a crash of the primary could take back, and a copy's own file needs no `fdatasync` per record (after a crash it reopens at whatever it had and asks for the rest).
- **Read your writes.** With linearizable reads (the default) a worker answers a commit as soon as the primary says `DONE n`: any later request, on this server or another, takes a read version of at least `n` before it answers from reads alone, and a later read in the same loop turn waits for its copy to reach `n`. With `--stale-reads` there is no read version, so the worker waits until its copy holds `n` before the response leaves.
- **Linearizable reads, by default.** A transaction runs on the copy's newest version at once. If it wrote, it needs nothing more: its commit is validated on the primary against every commit since its snapshot, so it is as if it ran at its commit, which comes after it arrived. If it only read, the worker asks the primary for its durable commit number (`SEQ`, once per event-loop turn, shared by every read in the turn); if the copy already held that commit the answer stands, else the worker waits for its copy and runs the transaction again (it is pure, so the first run cost nothing but time). Every request in the turn arrived before that question, so it sees every commit acknowledged to anyone before it arrived, which is what a single-node database gives. Until stage 4 every turn asked first, writes included; dropping the question for writes took write-1 from 3.4k to 5.2k req/s and hot-counter write-16 (`--app`) from 15.1k to 23.2k on `examples/db.pure` (4 workers, two interleaved pairs; reads unchanged). `pure serve --stale-reads` skips the question: a read then sees a committed prefix that may lag the primary by the replication delay (about a hundred microseconds on one machine), still serializable and never older than the worker's own writes.
- **A connection that breaks during a commit** leaves its outcome unknown, as with any SQL database: the request traps (the `--trap` reply, a 500 from `framework/http.pure`) and the commit is not retried, because resending it could commit twice. A connection found closed before sending is dialled again first, and a `SEQ` question is simply asked again.

### Copies: start, follow, fall behind

- **Start.** An application server or replica whose `DIR` has no database asks for a copy (`SNAP`). A grandchild of the primary writes the current version from its copy-on-write image of the heap and its own mapping of the file, holding the shared lock on `DIR/readers` that keeps segments from being punched under a backup; commits go on meanwhile. The copy ends with the state sum of `pure backup` (count and sum of BLAKE3 over every entry), which the receiver checks before building the file bottom-up (the same writer as `pure backup import`) and renaming it into place.
- **Follow.** The copy subscribes from its own commit number (`SUB`), sending the hash of its last TXN payload; the primary checks it against its own record, so a copy of another database, or of a history that diverged, is refused. Records arrive as `REC` frames, at most 1 MB queued per subscriber per turn.
- **Fall behind.** The primary keeps the log back to its older superblock's checkpoint (at least 50,000 commits, `PURE_DB_CKPT_COMMITS`) and longer while the bytes are not yet reclaimed. A copy that needs older records gets `BEHIND`: a replica moves `DIR/data` aside to `data.stale` and restarts itself (`execv`), which copies the database afresh; an application server's follower stops the server's workers so that a restart does the same (systemd restarts it in `deploy/`).
- **Chains.** `--follow HOST:PORT` takes the log from a replica instead of the primary; commits still go to `--primary`. Read-your-writes and linearizable reads hold through a chain, since both wait for commit numbers, not for a particular source.

### Connections and pooling

The primary is one event loop: a connection costs a buffer, not a process or a thread, so thousands are cheap and there is nothing for a separate pooler (PgBouncer) to save. On an application server each worker process keeps one persistent connection to the primary, dialled on first use and again after a failure: `--workers N` is the pool size. The follower holds one more for the log. A request never opens a connection.

### Security

The server opens every connection with 32 random bytes; the client answers with HMAC-SHA256 of them under the shared key (`pure db serve --key FILE`, `pure serve --db-key FILE`), and the server compares in constant time. Without a key the server listens on loopback only and refuses `--bind` to anything else. The key never becomes a value a program can see, like the keys of `mac` and `presign`.

**TLS.** `pure db serve --tls-cert FILE --tls-key FILE` (PEM; a replica takes the same pair for the copies that follow it) wraps every connection in TLS 1.3, and a client that names a CA bundle (`pure serve --db-ca FILE`, `pure db replica --tls-ca FILE`) dials every database connection over TLS and checks the server's chain and its name (the `HOST` of `HOST:PORT`, an IP address against the certificate's IP SANs). Both ends are AWS-LC behind the foreign boundary (`docs/foreign.md`), in `src/foreign_tls.c` next to the outgoing client: TLS 1.3 only, no session tickets, the handshake blocking on the client (a dial happens off the request path, or once per broken connection) and non-blocking on the primary (`SSL_accept` under the epoll loop; a read that needs a write and the reverse are both retried on readability). The key challenge still runs inside the tunnel, so TLS adds privacy and server identity, and the key still decides who may commit. A client and server in different modes fail at the handshake with a message that names the missing flag (a plain client gives up after 10 s of silence). There are no client certificates: the shared key does that job.

Cost (sandbox, `examples/db.pure`, 4 workers, two interleaved pairs, req/s): write-1 4.0k plain vs 3.4k TLS, write-16 5.3k vs 4.9k, read-16 76k vs 69k. A write turn was then two small round trips (SEQ, COMMIT), so a record per frame is most of it; reads touch the primary once per loop turn.

### Migrations through the primary

`pure migrate FILES --db DIR --primary HOST:PORT [--db-key FILE] [--db-ca FILE] [--lock-s N] [--check]` runs the migrations of `docs/tables.md` against a live primary. `DIR` is a local copy, made by a snapshot the first time and caught up from the log after that (so keep it between deploys). The migration takes the primary's commit lock with a hold of `--lock-s` seconds (default 60; an application server's lock lasts 100 ms), catches the copy up to the version the lock was granted at, runs the migrations and `T.valid` there, and commits the result as one transaction. While it holds the lock, every other commit waits on the primary (reads go on), as an `ALTER TABLE` that rewrites a table holds writes in Postgres. The commit still carries a full read log, so if the lock expired and anything committed in between, it conflicts and nothing is written; a connection lost during the commit says so, and running `pure migrate` again finds the migration done or still pending.

Servers still running the old program must not write rows in the old layout into migrated tables. So an application server's follower checks every record it applies against its own tables' layout keys (the stamp of each table on an empty database gives the key and the value): a record that deletes or changes one marks the program out of date in shared memory *before* the copy holds the record, so no worker can commit after rerunning on the migrated version, and the follower stops the server (exit 76), naming the table's key. A server started with the old program afterwards refuses at its layout check, as with `pure serve --db`. The deploy order is therefore: `pure migrate --primary` with the new files, then roll the application servers onto the new files. Between the two, servers on the old program are down for writes to the migrated tables (they stop themselves); a migration that must not stop anything has to be split into steps each program version can run against, as with any database.

Checked on the sandbox: an application server (2 workers) on a table `pet` under 4 connections of inserts, then `pure migrate` with a v2 program that adds a field (`pet-v1 -> pet`, 4 legs each): 9,175 rows migrated in 62 ms and validated in 5 ms, 0.1 s under the lock; the old server stopped itself on the migration's commit; a server on v2 then counts 9,175 rows and 36,700 legs, and a v1 server is refused at start. A second `pure migrate` reports every table at its layout.

### What did not change

- **Handlers, the language and code generation.** A handler cannot tell whether it runs on a single-node database or on a copy.
- **Test selection and proofs.** Tests never touch a server: the database is still a value built by the test's own code, and the read sets used for selection are the ones the copy's commit path validates with. Proofs see the same `db` model.
- **The language/framework divide.** `pure db` speaks its own frames and no HTTP; it lives in the core next to the store (`docs/architecture.md`).
- **Operations.** A copy's directory is an ordinary database directory: `pure backup` works on it, and so does `pure db serve` (that is a manual failover, below).

## A cluster: synchronous replicas and automatic failover

`pure db serve --db DIR --cluster A,B,C --self B [--sync N] [--failover-ms MS]` runs one member of a cluster; every member gets the same list, and the members elect the primary among themselves (the others follow it as replicas). Application servers, replicas outside the cluster, `pure migrate` and `pure db deploy` name the whole list as `--primary A,B,C` (or `--follow A,B,C`): a client dials each member and takes the one that says it is the primary at the newest term.

**Commits.** The primary answers a commit once it and `N` other members hold it on disk (default `N` = half the cluster, rounded down: 1 of 3, 2 of 5). Each member applies the records it receives, `fdatasync`s, and acknowledges its durable commit; the highest commit `N` members acknowledged is the *commit point*. It also bounds everything a reader can see: application servers' copies and replicas outside the cluster receive records only up to the commit point, and the read version (`SEQ`) is the commit point. So no client ever sees a commit that a failover could take back.

**Elections.** The primary sends a heartbeat every 50 ms. A member that hears nothing for `--failover-ms` (default 2000) plus a random part of half that asks the others for a vote, first as a *pre-vote* that changes nothing (so a member cut off on its own cannot push terms up and disturb a healthy cluster), then for real at the next term. A member votes at most once per term (the vote is on disk, in `DIR/cluster`, before it is given), never while it still hears from a primary, and only for a candidate whose history is not older than its own: a higher last term, or the same last term and at least as many commits. The candidate becomes the primary with `cluster size - N` votes (at least a majority), writes an empty record that starts its term (the term and that commit go into the timeline every member keeps), and its commit point starts moving once that record is acknowledged. Because every electing set of members shares a member with every set that acknowledged a commit, and votes go only to histories that are not older, the new primary holds every commit any client was answered for.

**The old primary.** A primary answers read versions only while it holds a lease: the send time of a heartbeat that `N` members acknowledged, plus 0.9 x `--failover-ms`. A member that acknowledged that heartbeat does not vote until `--failover-ms` after it received it, so no new primary is elected while the old one can still answer a read. A primary whose lease has lapsed for `--failover-ms` steps down by itself; one that learns of a newer term (a vote request, a member's subscription) steps down at once. Its unanswered commits are lost to their clients like any commit whose connection breaks (the request traps), and when it rejoins, a history the new primary does not share (records it wrote but nobody acknowledged) is moved aside and the copy is made afresh; a history it does share (the usual case: it stopped or crashed) is simply continued.

**Members' connections** to each other (looking for the primary, asking for votes) are non-blocking connections in the same event loop (TLS included), so two members that dial each other at once never wait on each other.

Checked on the sandbox (3 members on one machine, `--failover-ms 1000`, an application server with 2 workers, 4 connections of inserts for 9 s):

- `kill -9` of the primary 3 s in: 18,496 inserts acknowledged, 1 failed (its outcome unknown), 18,497 rows stored; a second run 20,054 acknowledged and 20,054 stored. The killed member, restarted, followed the new primary at term 2 without copying.
- `SIGSTOP` of the primary for 3 s (a primary cut off, then back): the others elected a new one; the old one, resumed, stepped down ("no lease from the members") and followed at term 2. 15,994 acknowledged, 15,995 stored.
- Writes come back 1.24, 1.44 and 1.26 s after a `kill -9` of the primary (three runs: one write a time, until one succeeds).
- The same with TLS on every connection (members and application server).
- Cost against a single primary (examples/db.pure, 4 workers, two interleaved pairs, req/s): write-1 3.7k vs 2.4k (p50 236 vs 379 µs: a second `fdatasync` and a hop), write-16 5.3k vs 3.1k, read-16 79-108k vs 78-88k. Three database processes, the application server and the load share 4 vCPUs here. Records go to members only after the primary's own `fdatasync`; sending them first and syncing in parallel would take one sync off the path (Not yet).

### Under random faults (`tests/chaos-db.py`)

`tests/chaos-db.py [SECONDS] [SEED]` runs the cluster above with an application server and inserts while it kills,
stops and cuts off (iptables) the primary and followers and kills application workers, then checks that every
acknowledged insert reads back, that no more rows exist than acknowledged plus unknown outcomes, and that the three
members end on the same commit with the same rows. It found that a member re-executing itself to copy the database
afresh (after coming back with a tail the others never acknowledged) inherited its listening socket and died with
`cannot listen`, leaving the cluster on two members; fixed by marking every descriptor close-on-exec first. Members
now dial each other from their `--bind` address. 120 s, 28 faults: 274,708 inserts acknowledged, 48 unknown,
274,714 stored, none lost, members identical (`docs/deploy.md`).

## Commands

```
pure db serve   --db DIR [--port 5433] [--bind ADDR] [--key FILE] [--tls-cert FILE --tls-key FILE] [--app FILES... [--config FILE]... [--app-key NAME=FILE]...]
pure db serve   --db DIR --cluster A,B,C --self B [--sync N] [--failover-ms MS] [--key FILE] [--tls-cert F --tls-key F --tls-ca F]
pure db replica --db DIR --follow HOST:PORT [--port P] [--bind ADDR] [--key FILE] [--tls-ca FILE] [--tls-cert FILE --tls-key FILE]
pure db deploy  FILES --primary HOST:PORT [--key FILE] [--tls-ca FILE]
pure migrate FILES --db DIR --primary HOST:PORT [--db-key FILE] [--db-ca FILE] [--lock-s N] [--check]
pure serve FILES ENTRY --db DIR --primary HOST:PORT [--follow HOST:PORT] [--db-key FILE] [--db-ca FILE] [--stale-reads] [--workers N] ...
```

`--bind` defaults to `0.0.0.0` with a key and `127.0.0.1` without. The `PURE_DB_*` settings of `docs/db.md` apply to every store, primary or copy.

**Failover without a cluster.** Stop the primary, then run `pure db serve --db DIR` on a replica's directory. Commits the old primary acknowledged but had not shipped are lost (replication is asynchronous), and a copy that had received more than the new primary holds is refused as "ahead of this database" and must be moved aside to copy afresh.

## Wire protocol

Frames are a 24-byte header `[len u32][type u8][3 pad][a u64][b u64]` and `len` payload bytes, a multiple of 8, little-endian (both target machines are). Keys and values use the TXN record layout (`[len][bytes]` padded to 8; a value of length -1 is a deletion), so a record goes from the primary's file to the socket and from the socket into a copy's commit path unchanged.

| frame | from | a, b | payload |
|---|---|---|---|
| `CHAL` | server | version | 32 random bytes |
| `AUTH` | client | version | HMAC-SHA256(key, challenge) |
| `OK` / `ERR` | server | commit | `ERR`: a message |
| `COMMIT` | worker | snapshot; bit 0: the read log overflowed, bit 1: rerunnable | `[len]` and, if rerunnable, the fingerprint, the entry's name and the encoded input record; then the read log as `n` and `n` x (lo, hi) bounds (a key, or -1 for open); then ops |
| `DONE` / `CONFLICT` | primary | the commit, or the commit to rerun on; `DONE` b = 1: the primary reran it | `DONE` b = 1: the encoded output record |
| `LOCK` / `LOCKED` / `UNLOCK` | worker / primary | `LOCKED`: the commit to rerun on | |
| `SEQ` | worker, both | the durable commit (a replica: its own) | |
| `SUB` | copy | from commit | hash of the copy's last TXN payload |
| `REC` | server | commit | the TXN payload |
| `BEHIND` | server | the server's commit | |
| `SNAP` / `KV` / `SNAPEND` | copy / server | `SNAPEND`: commit, key count | ops; `SNAPEND`: the state sum |
| `CODE` | `pure db deploy` | | `n`, then each file as `[len][bytes]` |
| `HB` | cluster primary | commit point; b: term | heartbeat number |
| `ACK` | cluster member | its durable commit; b: the last heartbeat number it saw | |
| `VOTE` / `VOTED` | candidate / member | term asked; b: candidate's commit / `VOTED`: the member's term; b: granted | last term, candidate index, pre-vote flag |

In a cluster, `OK`'s b is `term << 1 | 1` on the primary (`term << 1` on a member), `SUB`'s b is `term << 1 | 1` from a member, and the primary's `OK` to it carries its timeline.

## Measurements

Sandbox Xeon, 4 vCPUs shared by everything (primary, application server, its follower, the load generator), loopback TCP, `examples/db.pure` over HTTP (`build/http_load`, keep-alive). Writes are `POST /users`, which increments one counter key, so every write conflicts with every other (the worst case for optimistic commits); reads are `GET /users/3`. In-process is `pure serve --db DIR`, remote is `pure db serve` plus `pure serve --db DIR --primary 127.0.0.1:5433`. One run each, 3 s.

| load | in-process | remote, linearizable reads | remote, `--stale-reads` |
|---|---:|---:|---:|
| read, 1 connection, 1 worker | 22,900/s (p50 40 µs) | 12,200/s (p50 75 µs) | 22,600/s (p50 41 µs) |
| write, 1 connection, 1 worker | 6,400/s (p50 108 µs) | 3,500/s (p50 247 µs) | 5,000/s (p50 177 µs) |
| read, 16 connections, 4 workers | 213,000/s | 73,000/s | 239,000/s |
| write, 16 connections, 4 workers (one hot key), stage 1 | 29,600/s | 5,500/s | |
| the same, primary with `--app` (reruns there), no pipelining | | 8,400/s | |
| the same, `--app` and 16 workers | | 14,400/s | |
| the same, `--app` and pipelining, 1 worker | | 15,600/s (p50 920 µs) | |
| the same, `--app` and pipelining, 4 workers | 26,900/s | 14,800/s | |
| two application servers of 4 workers, 16 connections each, one hot key | | 18,600/s together (9,500 + 9,100) | |

- **Reads from a copy cost what local reads cost**; the price of linearizable reads is the one `SEQ` round trip per loop turn, which at 16 connections on 4 shared cores is most of the work.
- **A write costs about 70 µs more than in-process** at one connection (stale reads, 177 against 108 µs): the round trip to the primary, then the record's trip back through the follower to the copy before the answer leaves. Workers wait on a futex the follower wakes (a 10 µs sleep loop cost 30 to 50 µs more).
- **A hot key serialized writes across the network in stage 1.** Each commit of the counter had to be on a copy before the next could be computed, so throughput was one over (round trip + `fdatasync` + replication), about 5,500/s here, against 29,600/s in-process where the rerun happens under a shared-memory lock. With the primary rerunning conflicts (0 of 100,274 commits went back to a worker in the two-server run; 93,503 were rerun on the primary) and commits pipelined, one hot key reaches about half the in-process rate on these 4 shared cores, where the primary, two application servers with their followers and the load generator compete; on separate machines the primary's share is its own.

### Against Postgres: `bench/db`

`U=200000 SECS=10 WARM=5 bench/db/run.sh pure pure-remote pg` (`pure-remote` is new: `pure db serve --app` plus one application server of 3 workers on a local copy, both on CPUs 0-2; the load generator on CPU 3). The social-app workload of `docs/db.md` at 200,000 users (12.6M keys in Pure, 0.9 GB in Postgres), 90% reads (`read`) or 50% writes (`write`), durable commits everywhere. Every engine gave the same digest over 3,000 checked operations, so the networked database computes the same answers. One run each, ops/s with p50 / p99 in µs:

| mix, connections | Pure in-process | Pure remote, linearizable | Pure remote, `--stale-reads` | Postgres |
|---|---:|---:|---:|---:|
| read, 1 | 12,900 (49 / 354) | 6,800 (101 / 616) | 7,400 (57 / 920) | 5,800 (72 / 720) |
| read, 16 | 43,800 (301 / 1,002) | 26,000 (547 / 1,793) | 26,600 (504 / 2,079) | 23,300 (458 / 3,421) |
| write, 1 | 8,000 (111 / 460) | 4,000 (211 / 792) | 3,600 (219 / 888) | 5,100 (144 / 705) |
| write, 16 | 22,300 (587 / 1,742) | 10,200 (1,436 / 3,317) | 12,000 (1,189 / 3,176) | 17,900 (678 / 3,802) |

The columns are not like for like, and the difference favours Postgres: the load generator talks SQL to Postgres directly over a Unix socket, while both Pure columns go through an application tier (HTTP parsing and the handler) and, remotely, through a second process boundary, with the primary, the application server and its follower sharing the same 3 CPUs Postgres has to itself. Remote reads still beat Postgres at both concurrencies; remote writes are 0.6 to 0.8 of it. The remote linearizable `write, 1` cost went from 272 to 211 µs at p50 when answers stopped waiting for the copy (above), and `write, 16` from 8,400 to 10,200/s; moving the primary's `fdatasync` to a thread did not change it measurably (8,400 to 8,700/s), so the primary's loop is not what bounds it. What remains per write turn is two round trips (the read version, then the turn's commits) and the context switches between four processes on three CPUs. Of 115,398 commits in the linearizable run, none went back to a worker and 17,611 were rerun on the primary (the workload's counters).

**Stage 4: writes without a read version.** Since writes stopped asking for a read version (Consistency, above), the same harness at `SECS=20` (one run each, same session) gave: Pure remote, linearizable: read-1 6,700 (101 / 572), read-16 23,200 (596 / 1,974), write-1 4,600 (192 / 661), write-16 10,100 (1,324 / 3,450); Postgres: read-1 6,000 (72 / 700), read-16 22,500 (475 / 3,524), write-1 5,000 (147 / 717), write-16 15,000 (842 / 4,500); same digest. So `write, 1` closed from 0.78 to 0.92 of Postgres. `write, 16` did not move. Timers in the workers (not kept) show where it goes: about 90% of a worker's time under that load is waiting on the primary, half for commit answers and half for read versions of the mix's read-only requests, at about 0.3 ms a round trip against 0.04 ms unloaded. Dropping the primary's `fdatasync` altogether, more workers (6, 12), answering a read version the moment it is read, and sending the turn's read version early so that it flies with the commits all left it at 9.4 to 11.1k/s, so the bound is the round trip through the primary's loop on CPUs it shares with four other processes, not its disk or its CPU time (52% of a core). One read version per server (Not yet) halves the read-version share; a primary on its own cores, as in any real deployment, is the measurement this sandbox cannot make.

Correctness runs (all on the sandbox): three application servers, one behind a replica, 8 connections of hot-counter writes each for 3 s: every server then reports the same count, equal to the number of acknowledged writes (14,883). An application server stopped, written past, and restarted resumes from its own commit; one stopped while the primary compacted (records gone) is told `BEHIND`, moves its file aside and copies afresh; a primary restart costs no request (each worker dials again before sending). A wrong `--key` is refused; `--bind 0.0.0.0` without a key is refused.

## Not yet

In order of value:

1. **Pipelining without `--app`**, which needs a worker to rerun a conflicting message mid-turn and splice its answer.
2. **Faster synchronous commits**: ship records to members before the primary's own `fdatasync` and sync in parallel; members that join or leave a running cluster (the list is fixed at start); a member that rolls back to the new primary's history instead of copying afresh.
3. **Streaming copies.** A new copy is built in memory (the whole database) before it is written; a streaming bottom-up build would bound that.
4. **One read version per server**, not per worker (a worker reuses a read version another worker asked for after its own turn began), which would take most `SEQ` round trips out of read-only turns under load; and a futex wait on macOS (it sleeps 20 µs there).
5. **A like-for-like comparison** with Postgres behind an application tier, and on separate machines (primary, application servers, load generator), which the 4-vCPU sandbox cannot give.
