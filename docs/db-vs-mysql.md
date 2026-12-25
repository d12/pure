# Pure's database, for a MySQL engineer

A candid comparison of Pure's database (`docs/db.md`) with MySQL 8.0/InnoDB, written for someone who has run InnoDB in production. It has two parts: what the numbers are, and which MySQL functionality exists here, exists in another shape, or does not exist. Every number comes from `bench/db/` (its README has the workload and the commands) and was taken on a small cloud sandbox, not on production hardware, so read the caveats first.

## The one thing to know first

Pure's database is not a server you connect to. It is a value inside the application process: a request handler is a pure function `(db, request) -> (db', response)`, compiled to machine code, and `pure serve --db DIR` runs those handlers in 3 worker processes over one shared, durable B+tree. In MySQL terms, every endpoint of the app is a stored procedure compiled to native code, the app server and the database are the same process, and there is no SQL layer between them.

That changes what a fair comparison is. The benchmark measures the whole app request in Pure (HTTP parsing, handler, commit, response over TCP loopback) against only the database round trip in MySQL and Postgres (a statement or stored procedure over a Unix socket). A Rails app on MySQL pays for Puma, ActiveRecord and the round trips on top of the MySQL numbers below; Pure's numbers already include its web tier.

It also limits what Pure can be compared on. There is no SQL, no ad hoc query, no second client, no replica. The feature matrix at the end is mostly about that.

## Hardware and caveats

- **Machine:** a KVM sandbox, Intel Xeon @ 2.1 GHz, 4 vCPUs, 15 GB RAM, x86-64. Servers pinned to CPUs 0-2, the load generator (`build/dbload`, C, libmysqlclient and libpq) to CPU 3. Production for Pure is Graviton4 (ARM64); nothing here was measured there.
- **Disk:** a virtual disk where `fdatasync` takes about 40-80 µs. EBS gp3 takes 0.5 to 1 ms and local NVMe 20-100 µs, so on EBS every engine's durable-write numbers drop and group commit matters much more. This flatters every engine's single-connection write latency equally.
- **Noise:** the sandbox varies by up to 1.7x between runs. Most rows are one run. Treat differences under about 30% as noise.
- **Versions:** MySQL 8.0.46 (Ubuntu package), Postgres 16, Pure at the commit of this document.
- **Two scales:** the 1M-user tables come from the benchmark runs recorded in `docs/db.md` (PRs 34, 40, 46, 50, 63, 67, 74). The 200k-user tables were run for this document in one session, all three engines on the same day, so they are the cleanest side-by-side.

## The workload and schema

A social app's core: users, login sessions, posts, follows, feeds. At U users: U users, U sessions, 10U posts with 100-byte bodies, 20U follow edges. At U = 1M that is 31M rows (63.6M keys in Pure, which stores each index entry as its own key). Ids are uniform, so the whole data set is the working set: no hot subset.

InnoDB schema (`bench/db/dbload.c`):

```sql
create table users (id bigint primary key, email varbinary(255) not null, name varbinary(255) not null,
  posts bigint not null, followers bigint not null, following bigint not null, logins bigint not null);
create table sessions (token varbinary(64) primary key, user_id bigint not null);
create table posts (id bigint primary key auto_increment, author bigint not null, body varbinary(1024) not null);
create table follows (follower bigint not null, followee bigint not null, primary key (follower, followee));
alter table users add unique index users_email (email);
alter table posts add index posts_author (author, id desc);
alter table follows add index follows_rev (followee, follower);
```

| op | MySQL | Pure |
|---|---|---|
| auth | `sessions join users` on two PKs | two gets |
| user | PK select | one get |
| email | unique secondary index | one get of the index key |
| posts | `where author = ? order by id desc limit 20` on `(author, id desc)` | prefix scan of a newest-first index + 20 gets |
| feed | `follows join posts ... order by p.id desc limit 20` | k-way merge of one cursor per followee |
| post | stored procedure: `insert` + `update users set posts = posts + 1`, in `start transaction ... commit` | one handler, 4 puts |
| follow | stored procedure: `insert ignore` into follows, then two counter updates if a row went in | one handler: `db-has`, 4 puts |
| login | stored procedure: insert a session, bump a counter | one handler, 2 puts |

The `read` mix is 90% reads, `write` is 50% writes. All three engines give byte-identical answers: `dbload check` runs 3,000 deterministic operations of every kind and all three print digest `0c1dd1cce9c4575d` at 200k users.

## Settings on each side

**MySQL** (`bench/db/setup.sh`):

```
innodb_buffer_pool_size=4G            # data fits (except the 2 GB cgroup run below, which uses 512M)
innodb_flush_log_at_trx_commit=1      # fsync redo on every commit
innodb_flush_method=O_DIRECT
innodb_redo_log_capacity=2G
skip-log-bin                          # binlog off, so sync_binlog does not apply
skip-networking                       # Unix socket only
max_connections=200
```

Everything else is the 8.0 default, checked on the running server: `transaction_isolation=REPEATABLE-READ`, `innodb_doublewrite=ON`, `innodb_adaptive_hash_index=ON`, `innodb_buffer_pool_instances=8`, `innodb_io_capacity=200`, `innodb_log_writer_threads=ON`, `thread_handling=one-thread-per-connection` (no thread pool in Community). The client uses the text protocol, as Rails' `mysql2` does, not server-side prepared statements. `analyze table` after loading, then a 10-20 s discarded warm-up.

The binlog is off because the deployment Pure targets is one node with no replicas, and Pure has no equivalent log for replicas to read. With `log_bin=ON, sync_binlog=1` MySQL would be paying a second fsync per commit through two-phase commit, so it would be slower than shown: the comparison is the most favourable durable configuration for MySQL, not a typical production one. A typical production MySQL has the binlog on, and Pure cannot do what that binlog is for (below).

**Postgres:** `fsync=on`, `synchronous_commit=on`, `full_page_writes=on`, `wal_level=minimal`, `shared_buffers=4GB`, `max_wal_size=8GB`, prepared statements, writes as one statement each (data-modifying CTEs).

**Pure:** `pure serve ... --db DIR --workers 3`. Every acknowledged commit is `fdatasync`'d before its response leaves (group commit across workers: one sync covers every record appended so far). A read also waits if the version it read is not yet durable, so no client ever sees data a crash could take back. There is no knob to relax this. No buffer pool: the database file is `mmap`'d and the OS page cache is the cache; only nodes changed since the last checkpoint live in process memory (about 1.7 GB RSS per worker at 200k users, most of it shared mappings).

## Connection model

| | MySQL | Pure |
|---|---|---|
| transport | MySQL protocol, text queries, Unix socket | HTTP/1.1 over TCP loopback (parsed in Pure, `framework/http.pure`) |
| server concurrency | one OS thread per connection | 3 forked worker processes, each an epoll loop; any number of connections per worker |
| round trips per operation | one (stored procedures for writes) | one |
| what one round trip includes | the SQL only | the whole app request: routing, handler, JSON/HTML out, commit |

16 client connections on 3 server CPUs means MySQL schedules 16 threads on 3 cores; Pure runs 3 loops. A thread pool (Percona, MariaDB, Enterprise) would likely narrow MySQL's 16-connection tail latencies; it was not tried.

## Throughput and latency

### 200k users, this document's run

12.6M keys in Pure, about 6M rows; ops/s with p50 / p99 in µs. One 15 s run each, all three engines in one session.

| mix, connections | Pure | Postgres | MySQL | MySQL, `innodb_log_writer_threads=OFF` |
|---|---:|---:|---:|---:|
| read, 1 | **14,700** (41 / 285) | 6,900 (60 / 597) | 3,100 (153 / 1,217) | 3,900 (129 / 998) |
| read, 16 | **52,200** (262 / 831) | 26,800 (426 / 2,830) | 10,200 (668 / 11,734) | 13,900 (643 / 7,793) |
| write, 1 | **9,200** (100 / 385) | 6,200 (120 / 588) | 2,100 (334 / 2,544) | 3,200 (243 / 1,027) |
| write, 16 | **21,800** (548 / 1,537) | 20,500 (598 / 3,275) | 7,500 (1,610 / 8,715) | 9,600 (1,172 / 6,385) |

**Single operations on one connection** (p50 µs; below about 60 µs this is mostly the round trip):

| | auth | user | email | posts | feed | post | follow | login |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Pure | 38 | 37 | 38 | 55 | **105** | 119 | 145 | 123 |
| Postgres | 50 | 43 | 43 | 60 | 433 | 123 | 161 | 121 |
| MySQL | 78 | 70 | 65 | 105 | 715 | 309 | 402 | 337 |
| MySQL, `innodb_flush_log_at_trx_commit=2` | | | | | | 162 | | 154 |

### 1M users (from `docs/db.md`)

Pure served from a `pure backup import` file (the counterpart of `LOAD DATA`); one run each, durable on all sides.

| mix, connections | Pure | Postgres | MySQL | MySQL, `flush_log_at_trx_commit=2` |
|---|---:|---:|---:|---:|
| read, 16 | **43,800** (314 / 1,114) | 22,200 (489 / 3,546) | 7,900 (697 / 15,519) | 9,400 |
| write, 16 | 17,800 (655 / 2,598) | 17,800 (692 / 3,667) | 5,700 (1,973 / 13,661) | 9,000 |
| read, 1 | **11,200** (46 / 444) | 5,300 (67 / 706) | 2,600 (167 / 1,613) | 3,000 |
| write, 1 | **6,100** (125 / 466) | 5,500 (135 / 663) | 1,700 (439 / 2,531) | 3,400 |

Later Pure runs at 1M users (PR 68, served after an HTTP load) gave read 16 at 45,400/s (p99 1.0 ms) and write 16 at 19,800/s (p99 1.8 ms). MySQL and Postgres were not rerun then.

### Why MySQL is that far behind, and how much is the setup

MySQL is 2-3x behind Postgres on this harness, which is more than a MySQL engineer would expect, so treat the MySQL column as "MySQL as configured here", not as MySQL's ceiling. What the measurements show:

- **The feed query.** `EXPLAIN` gives `follows` by `PRIMARY` (`Using index; Using temporary; Using filesort`), then `posts_author` per followee: it reads all ~200 posts of the 20 followees, materialises them and sorts, 715 µs. Postgres does the same nested loop with a top-N heapsort (433 µs). Pure reads only the 20 index keys it returns, newest first across 20 cursors (105 µs). The feed is 15% of the read mix and most of MySQL's read time. A `LATERAL` rewrite (8.0.14+) limiting each followee to 20 would help MySQL and Postgres alike; it was not tried, to keep the SQL ordinary.
- **The commit path.** Durable stored-procedure writes are 309-402 µs on one connection against Postgres' 121-161 µs on the same disk. With `flush_log_at_trx_commit=2` they drop to about 160 µs, so roughly 150 µs per commit is the redo flush path (`O_DIRECT`, the dedicated log writer and flusher threads, and the hand-offs between them). Turning `innodb_log_writer_threads` off, which MySQL recommends for low concurrency, gave 25-50% across all four mixes in one run.
- **Not tried:** server-side prepared statements (binary protocol), a thread pool, `innodb_flush_method=O_DIRECT_NO_FSYNC`, disabling the adaptive hash index (often a contention point at 16 threads), or a larger `innodb_io_capacity`. Each is plausible for tens of percent; none would change the feed's shape.

### Where Pure wins and why

- **Reads are a function call into a mapped tree.** No parse, no plan, no row format, no buffer pool latch: a get is a walk of a 32-ary persistent B+tree in the page cache, about 1.1 µs at 1M keys, and readers never take a lock (they pin a version, MVCC by construction).
- **Ordered access is exposed directly.** `db-seek`/`db-next`/`db-prev` give cursors, so the feed is a k-way merge that stops after 20. `db-rank`/`db-nth` (subtree counts in every node) make `count(*)` over a range and `OFFSET 100000` O(log n).
- **Commits are small.** A commit appends a logical write set of about 200 bytes and one `fdatasync`; pages (nodes) are written once per checkpoint, never per commit, and there is no doublewrite buffer because nothing is overwritten in place.

### Where Pure loses or ties

- **Write-heavy concurrency.** All commits pass through one commit lock (about 28 µs held per write). A handler that raced another commit is rebased if their keys do not overlap, otherwise rerun serially. At 16 connections Pure only ties Postgres on writes, and Postgres without fsync is faster still (23,300/s at 1M). Hot rows (one counter every write touches) serialize completely: correct, but no row-level parallelism like InnoDB's.
- **Disk under sustained writes.** Since compact leaves (PR 81), Pure is the smallest of the three when fresh (2.09 GB at 1M users against InnoDB's 3.5 GB), but an append-only file carries garbage until checkpoints reclaim it: 3.16 GB after 2 minutes of the write mix. It stays below InnoDB's data plus redo, but it moves, and InnoDB's footprint does not.
- **Loading through the application.** Loading 1M users over HTTP through the handler takes 232 s and leaves a file 2-3x its live size until segment cleaning catches up; the fast path is the offline `pure backup import`.

## Bulk load

1M users, 31M rows / 63.6M keys:

| | time |
|---|---:|
| Pure, `dbload kv | pure backup import` (sorts, builds the tree bottom-up, 30/32-full nodes) | **25 s** (27-33 s before compact leaves) |
| Postgres, `COPY` then indexes, `vacuum analyze` | 66-85 s |
| MySQL, `LOAD DATA` then `alter table add index`, `analyze table` | 116-121 s |
| Pure, through the running app over HTTP, 200 users per transaction | 232 s |

At 200k users today: Pure import 6.4 s, Postgres 12.5 s, MySQL 22.7 s.

Import is offline: it writes a new database directory. There is no online `LOAD DATA` into a live database other than ordinary transactions.

## Crash recovery

`kill -9` during the write-16 mix at 1M users, time from restart to the first answered query:

| | time | what it does |
|---|---:|---|
| Pure | **1.6-1.7 s** | map the newest checkpoint, replay up to 50,000 commits of logical write sets forward, checking every record's hash and chain link (16 prefetch threads warm the tree ahead of the replay) |
| Postgres | 12.4 s | 9.7 s of WAL redo |
| MySQL | 15.7 s | redo apply, then undo of in-flight transactions |

Pure checkpoints every 50,000 commits or 64 MB of log, which bounds replay. A clean SIGTERM checkpoints first, so a normal restart replays nothing (start in 0.03 s). Recovery walks forward record by record and truncates at the first record whose magic, length, sequence, chain link or BLAKE3 hash is wrong, so a torn write is detected, not guessed at. `make dbstore-check` kills a writer at random 30 times, also cuts copies at random lengths and flips random bits, and checks every acknowledged commit survives and nothing unacknowledged appears. There is no doublewrite buffer and no torn-page problem: records and nodes are append-only and never rewritten, and `fdatasync` is on a file preallocated 64 MB ahead.

## Disk

| | 200k users (fresh) | 1M users (fresh) | 1M users after the benchmark |
|---|---:|---:|---:|
| Pure | 0.42 GB | **2.09 GB** | 3.16 GB (after 125 s of write 16) |
| Postgres | 0.95 GB + 0.87 GB WAL | 4.45 GB + up to 8 GB WAL | |
| MySQL | 0.71 GB data + indexes (3.1 GB datadir with 2 GB redo) | 3.5 GB + 2 GB redo | |

Pure's numbers are with compact leaves (PR 81): a leaf stores the keys' common prefix once, then each entry as a varint suffix length, the suffix, a varint value length and the value inline, which took the 1M-user import from 4.91 GB to 2.09 GB (the 200k figure was measured for this document on the same commit). Before that change InnoDB's clustered index was the most compact of the three; now Pure's fresh file is about 60% of InnoDB's data and indexes, without counting InnoDB's 2 GB redo. Pure has no WAL beside the data: the log records are in the same file and are reclaimed with it. Pure's file is one append-only log of records; space is reclaimed in place: per-8 MB-segment live-byte accounting at each checkpoint, cleaning of sparse segments, and `fallocate(PUNCH_HOLE)` of dead ones, with a full background compaction as the fallback. Under sustained writes at 200k users the file stays between 1.4x and 2.5x its live size.

## Bigger than RAM

Each server in a 2 GB memory cgroup that also charges page cache, buffer pools 512 MB, 1M users (about 5 GB of data in Pure's format before compact leaves; not rerun since, and a 2 GB file would now nearly fit), one run, p99s of 50 ms to 3 s: treat as orders of magnitude.

| | read, 16 | write, 16 |
|---|---:|---:|
| Pure | **1,130/s** | 530/s |
| Postgres | 37/s | 260/s |
| MySQL | 270/s | **1,250/s** |

Everything becomes bound by the sandbox's random reads. Pure relies on the kernel's page cache with no read-ahead policy or eviction control of its own, which is fine for reads (the tree is shallow, 5 levels at 1M keys) but loses to InnoDB on writes, where InnoDB's change buffer and buffer pool flushing batch random writes and Pure's checkpoints must read each node path it changes. Pure's design target is a node with RAM larger than the live data; this regime has had no tuning.

## MySQL functionality: present, different, absent

"Present" means the guarantee or capability exists; "different" means the need is met in another shape; "absent" means there is nothing equivalent today.

| MySQL feature | Pure | How |
|---|---|---|
| SQL | **absent** | Queries are Pure functions compiled into the app. There is no query language and no parser at runtime. |
| Ad hoc queries (`mysql` client, a console) | **yes, read-only** | `pure sql FILES --db DIR "SELECT ..."` (`docs/sql.md`) answers PostgreSQL-dialect SQL over the tables. `pure query FILES --db DIR [EXPR...]` (`docs/query.md`): Pure expressions over one snapshot of the live store, in the program's own compiled code, beside the running server; a console on standard input, `--at SEQ` for an older state. No ad hoc writes: a change is still a deployed function or a migration. |
| Primary keys, clustered storage | present | The database is one ordered map from bytes to bytes (a B+tree). Typed tables (`docs/tables.md`) generate row keys from 1-5 int key fields, and rows are clustered by key. |
| Secondary indexes | different | Extra keys written in the same transaction. Typed tables generate and maintain them (`(index IX f...)`), and `T.valid` checks rows and indexes agree. No covering indexes or index-only scans as a concept: an index entry is a key, and you read the row by a second get. |
| Unique constraints | present | `(unique IX f...)`: `save` answers `taken` and writes nothing. Proved correct for every database by generated claims. |
| Foreign keys, cascades | **absent** | No referential integrity. A `(fn-db F)` check can require a referenced row at save; deletes do not cascade. |
| `CHECK` constraints, `NOT NULL` | different | `(check ...)` validations on tables (length, range, presence, characters, arbitrary function, function of the database). There is no NULL: fields are `int` or `bytes`, always present. |
| Column types | different | `int` (64-bit) and `bytes` only. Dates, decimals and enums are encoded by the app (`lib/time.pure`, `(codec S)` for sums). |
| Transactions | present | A request handler is one transaction: everything it writes commits or nothing does. There is no `BEGIN`/`COMMIT` and no multi-request transaction. |
| Isolation level | present, stronger | Serializable, always (equivalent to executing commits one at a time). There is no READ COMMITTED or REPEATABLE READ; no phantoms, no write skew, no gap locks needed. |
| MVCC | present | Every committed version is an immutable tree sharing nodes with its neighbours. Readers pin a version and never block or are blocked. No undo log, no purge thread, no history list length. |
| Locking | different | No row or gap locks and no deadlocks: one commit lock held about 28 µs per write, and optimistic execution with rebase-or-rerun. No `SELECT ... FOR UPDATE` (not needed). Hot rows serialize. |
| Durability | present | Every acknowledged commit `fdatasync`'d, group commit, no way to turn it off. Equivalent to `flush_log_at_trx_commit=1`. |
| Crash recovery | present | Forward replay from the last checkpoint, every record hash-checked (above). |
| Auto-increment / sequences | different | A counter read-modify-written in the transaction; tables generate `T.next-id` (never reused). Every insert then contends on that key, which is one reason write-heavy concurrency is weak. |
| Joins | different | No join operator. The app writes the access path (loop over one index, get from another; or a k-way merge). Typed tables give has-many ranges. Fast for the paths written, but every new join is code. |
| `ORDER BY ... LIMIT`, range scans, pagination | present | Ordered cursors forward and backward; `T.before`/`T.after` pages; `db-rank`/`db-nth` make `COUNT` over a range and deep `OFFSET` O(log n), where InnoDB scans. Order is only by the key: sorting by anything else means an index or code. |
| Aggregates (`GROUP BY`, `SUM`, `COUNT DISTINCT`, window functions) | **absent** | Only counts over key ranges are built in. Anything else is a loop in a handler or a job, or a counter maintained on write. Rollups are planned (`docs/crux-gaps.md`, gap 10). |
| Full-text search | **absent** | No `FULLTEXT` index. An inverted index can be built as keys by the app; nothing provides it. |
| JSON columns | different | Values are bytes; `lib/json.pure` encodes and decodes. No JSON path queries or indexes on JSON fields. |
| Large values (BLOB/TEXT) | different | Bytes values in the tree, or content-addressed blobs on disk or S3 (`docs/storage.md`) for files. |
| Triggers | different | No triggers; the save function a table generates is the single place that maintains indexes and checks, and the app calls it. |
| Stored procedures | different | Every handler is, in effect, a stored procedure compiled to machine code. There is nothing else. |
| Views, generated columns | **absent** | A function. |
| Query planner, optimizer, statistics | **absent** | By design. The access path is the code, so plans never change under you, and they never adapt either. |
| `EXPLAIN` | different | `pure test --reads` prints the exact key intervals every test read, and `pure disasm` the machine code. No estimated cost model. |
| Slow query log | **absent** | `PURE_PERFMAP` lets `perf` profile the generated code; there is no per-request timing log in the server. |
| Performance schema, `SHOW ENGINE INNODB STATUS` | **absent** | No live introspection of waits, locks, I/O or memory. `--health-port` answers one line: pid, calls served, and the committed and durable sequence numbers. |
| Replication (async, semi-sync, group) | async | `pure db serve`, `pure db replica`, `pure serve --primary` (2026-12-14): asynchronous log shipping to replicas and to application servers' local copies; `--cluster`: synchronous members (a commit answered once N members hold it on disk, like semi-sync with `AFTER_SYNC`) and automatic failover by election (like group replication's single-primary mode), TLS (`docs/db-server.md`). |
| Binlog, CDC (Debezium-style) | **absent** | The database file is a hash-chained log of logical write sets, which is the right raw material, but nothing streams it out. |
| Point-in-time recovery | different | `pure backup export --at SEQ` or `--at-time NS` exports any commit still in the file, and backups are full plus incrementals (diffs of two versions, about 1-2 µs per changed key). Old log segments are punched after two checkpoints, so continuous PITR across days needs frequent incrementals; there is no binlog-style archive yet. |
| Backups | present | `pure backup export/verify/restore/list/ship`: logical, online (no locks), BLAKE3-checksummed frames, hash-chained incrementals, a state hash checked on restore, shipped to S3. 1M keys export in 0.26 s, restore in 0.6 s. No compression yet (`pg_dump -Z6` is 4x smaller). |
| Online DDL (`ALGORITHM=INSTANT/INPLACE`) | **absent** | Schema changes are `(migration ...)` functions run by `pure migrate` offline, as one transaction (bounded to about 1M rows written today); the server refuses to start on a mismatched layout. Adding a field rewrites every row. Batched, online migrations are planned. |
| Users, grants, roles | **absent** | No users or privileges: the only client is the app's own code. Authorization lives in the app. |
| TLS to the database, auth plugins | not applicable | There is no network protocol to the database. |
| Partitioning, sharding | **absent** | One B+tree on one node. Key prefixes separate tables. |
| Character sets, collations | **absent** | Keys compare as raw bytes (`memcmp`), like `varbinary`. Case-insensitive lookups need a normalized key. |
| `information_schema` | different | Table layouts are known at compile time and their hashes stamped in the database; there is no runtime catalog to query. |
| Formal guarantees | Pure only | Generated claims (a save stores its row, a unique lookup finds it, a delete removes it, tables never write outside their prefix) are proved by an SMT solver for every database; test selection knows the exact keys each test read. MySQL has nothing comparable, and it is the point of the project. |

## In one paragraph

On one machine, with the data in RAM and durable commits on both sides, Pure's embedded database answers this web workload 2x faster than Postgres and 4-5x faster than MySQL as configured here, with lower tails, ties Postgres on write-heavy load, loads 3-5x faster offline and recovers from `kill -9` 8-9x faster. Most of that comes from not being a separate server: no protocol, parser or planner, and readers that never lock. It costs what a MySQL engineer would guess: no SQL or ad hoc access, no joins or aggregates without code, no replication, binlog or online DDL, no introspection, one commit lock, and untuned behaviour beyond RAM. On disk it is now the smallest of the three fresh (2.09 GB against InnoDB's 3.5 GB at 1M users), though an append-only file grows under writes until checkpoints reclaim it. The MySQL numbers are from a near-default configuration on a 4-vCPU sandbox and should be read as a floor; the next fair step is a MySQL-tuned rerun (log writer threads off, prepared statements, a thread pool) on real Graviton hardware with EBS.
