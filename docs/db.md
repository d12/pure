# The database as a persistent value

Status: the in-memory core is implemented (`src/db.c`, `examples/db.pure`, `tests/db-check.c`), and `pure serve` keeps a committed database between requests. The append-only node log (`src/dbfile.c`, `tests/dbfile-check.c`), fixtures as data and the read-set selection rule (`examples/fixture.pure`, `examples/fixture.edits`) are built; The production database (`pure serve --db DIR --workers N`: durable group commit, checkpoints, crash recovery, many workers on one database) is built in `src/dbstore.c` and described in "The production database" below. Measurements are at the end. Over a network (a primary, replicas, application servers on local copies): `docs/db-server.md`.

## Why a value

Exact test selection rests on one fact: a test's result is a function of the code it executed. A conventional database breaks that, because a test's result also depends on rows that some other code wrote earlier, so every test that touches the database has to rerun on every change. Pure removes the hidden input. The database is an ordinary immutable value of type `db`, and a transaction is a function `db -> db`:

```
(def handle ((d db) (r req)) tx ...)   ; tx is a record holding the new db and the response
```

A test builds the state it starts from with code, `(handle (seed) (new req ...))`, so the start state is part of the test's trace like any callee. Editing `seed` reruns exactly the tests that called it; editing a handler reruns exactly the tests that ran it. Nothing new is needed for soundness. Read sets (below) only make selection more precise when the start state changes.

The same choice gives the other properties for free: a request can never see a half-applied write (it either returns a new database or traps, and a trap commits nothing), any old version stays readable for as long as someone holds it (snapshots, time travel, diffing two versions), and proofs can talk about the database because it is a value with a simple SMT model.

## The language surface

`db` is a type like `int` or `bytes`: it can be a parameter, a result, a record field, an array element or a loop accumulator. Its operations are seven primitives with fixed signatures. Each is total, like every other primitive:

| primitive | type | meaning |
|---|---|---|
| `(db-empty)` | `db` | the empty map |
| `(db-put d k v)` | `db bytes bytes -> db` | `d` with `k` set to `v` |
| `(db-del d k)` | `db bytes -> db` | `d` without `k` (the same `d` if `k` is absent) |
| `(db-get d k x)` | `db bytes bytes -> bytes` | the value at `k`, or `x` |
| `(db-has d k)` | `db bytes -> int` | 1 if `k` is present, else 0 |
| `(db-seek d k x)` | `db bytes bytes -> bytes` | the least key `>= k`, or `x` |
| `(db-count d)` | `db -> int` | number of keys |
| `(db-next d k x)` | `db bytes bytes -> bytes` | the least key `> k`, or `x` |
| `(db-prev d k x)` | `db bytes bytes -> bytes` | the greatest key `< k`, or `x` |
| `(db-rank d k)` | `db bytes -> int` | number of keys `< k` |
| `(db-nth d i x)` | `db int bytes -> bytes` | the key of rank `i` (from 0), or `x` |
| `(db-fold d lo hi k v acc init body)` | a loop | `body` for every key `k` in `[lo, hi)` in order (`hi` = `""`: to the last key), `v` its value, `acc` the running result from `init`. A form, not a primitive: it is converted into `(for i (db-rank d lo) (db-rank d hi) acc init ...)` with `k = (db-nth d i "")` and `v = (db-get d k "")`, so it is an ordinary counted loop (traced, owned accumulators, proofs see a `for`), costs O(log n) per key, and its reads are one rank interval. `examples/fold.pure`. |

In a WebAssembly module the same primitives are `lib/wdb.pure`, a sorted array (docs/frontend-wasm.md, "The database in Wasm"), so code over a db runs unchanged in the browser. Keys and values are bytes, ordered bytewise (shorter first on a tie). Typed tables are built on top, in the language and library, not in the database: a `(table ...)` form expands into a record codec, key prefix, indexes kept in step, lookups and pages over these primitives (`docs/tables.md`); `examples/db.pure` shows the same by hand with `user/` plus a big-endian id, so that keys sort numerically. A range scan is a bounded loop of seeks: the least key above `k` is `k` followed by one zero byte, so `(db-seek d (succ k) "")` steps forward. Loops need explicit bounds, and `(db-count d)` is always a sufficient one.

The primitives are ordinary definitions to the compiler: a signature, no body, and C code in both slot tables. A call to one is `call [slot]` like any other call, so code generation did not change, the type check uses the signature like any callee's, and a primitive cannot be redefined (the edit is rejected and the store is unchanged). The generated code already follows the C calling convention (16-byte aligned stack, callee-saved registers preserved), which is what makes this work; a future register convention for Pure-to-Pure calls must keep treating primitives as C functions.

## The persistent tree

The map is a B+tree with up to 32 entries per node and at least 16 in every node but the root. Internal entries are `(minimum key of the child, child)`, so separators are exact child minima, and every node stores its subtree's key count, so `db-count` is O(1).

- **Structural sharing.** `db-put` and `db-del` copy the nodes on one root-to-leaf path and share everything else, so they cost O(log n) time and memory and leave their argument intact. A delete of an absent key returns the same pointer. Underfull nodes pool their entries with a sibling and re-split, or merge.
- **Node layout.** A node is `[rc][leaf][n][size][cp][count]`, then n `(slice, key offset, value or child)` triples, then the keys themselves, each a `[len][data]` block. Keys live inside their node, so a search touches one contiguous region per level instead of chasing a pointer per comparison. Every key in a node shares its first `cp` bytes (the common prefix of its first and last key), and the slice is the next 8 bytes, big-endian. Slices that differ order their keys, so binary search compares machine words and reads a key only when slices tie.
- **Values** are bytes blocks referenced from leaves; `db-get` and `db-seek` return pointers to blocks that already exist (a key returned by `db-seek` points into its node), so reads allocate nothing.

`seek` is one root-to-leaf walk: in each internal node it remembers the separator to the right of the chosen child, which is the answer if the leaf has no key at or above `k`.

## Memory: transactions in the arena, commits in a refcounted heap

The design keeps the hot path free of malloc and garbage collection.

1. **During a call** (a test, a request), new nodes are allocated in the per-call arena like every other block: one bump of a pointer. Old nodes, from the committed database the call started with, are only read.
2. **Commit** (`db_keep`) runs after the call, on the root the handler returned. It walks only the nodes in the arena (new this call): it copies each into the committed heap with a reference count of 1, copies value blocks that live in the arena, and adds a reference to each committed node or value it reaches. A copied arena node is overwritten with a forwarding pointer, so a node reachable twice is copied once. Then the arena is reset and everything else the call allocated disappears at once.
3. **Release** (`db_release`) drops the previous root. Nodes whose count falls to zero are freed recursively, which frees exactly the nodes that no retained version shares.

The committed heap is its own reserved address range with a size-class allocator, so the owner of any block is decided by its address: arena (copy on commit), heap (share and count), or neither (a string literal inside machine code: immutable and never freed, so shared without a count). A heap value block is `[class][rc][len][data]`; a key inside a heap node has a zero word where a count would be, so storing a key as a value copies it instead of corrupting the node.

`pure serve` uses this when the handler is `(def h ((d db) (req R)) S ...)` and `S` has a `db` field: each request gets the committed root, and after the call the server commits the result's `db` and releases the old root. A resource trap (arena exhaustion) aborts the request and commits nothing. A database handler runs in one worker, because the committed database lives in one process.

Reference counts are only touched at commit, never by generated code. That is safe because generated code can only reach committed nodes through the root it was given, which the runtime holds until the call ends.

## On disk

Built in `src/dbfile.c`: the append-only log, root records, recovery and reading in place. Content hashes per node, versions and compaction, and concurrency below are still design.

Backups of a log (logical full and incremental files, verification, restore by bulk load) are in `src/backup.c` and `docs/backup.md`.

- **Self-relative pointers.** A child or value reference inside a node is stored as the target's address minus the slot's own address, in memory and on disk alike, so a tree means the same thing wherever it is mapped: a file is opened with one `mmap` and searched in place, with nothing decoded or relocated. Mapped nodes are a third kind of block next to arena and heap: immutable and uncounted, like string literals in machine code, so commit and release skip them. A committed heap node remembers its file offset (the high bits of its heap block header), so it is written once.
- **Commit** (`dbfile_commit`) appends the nodes and value blocks the root reaches that the file does not hold yet, children first, then an 80-byte root record (root offset, sequence number, key count, the BLAKE3 hash of the commit's bytes, the hash of the record itself), in one `pwrite` and one `fdatasync`.
- **Recovery** (`dbfile_open`) takes the last root record whose two hashes check, scanning back from the end in 8-byte steps, and truncates the file after it. Write order inside a commit does not matter: the record is checked against the bytes, not trusted. `make dbfile-check` truncates a file of 120 random commits at every commit boundary and 2,760 random lengths, with and without random garbage after the cut, and flips a byte inside the last commit of each prefix; every one of 3,120 files reopens at the last complete commit with exactly that commit's contents.

The rest of this section is the original design:

- **Append-only node log.** A commit writes the nodes that `db_keep` copies (exactly the new nodes reachable from the new root) to the end of one file, children before parents, with child pointers replaced by file offsets. Then it appends a root record (root offset, commit sequence number, the root's content hash, a checksum) and calls `fsync`. Recovery reads the last root record whose checksum is valid; a torn write at the tail is ignored. No write-ahead log is needed, because nothing is ever overwritten.
- **Read in place.** The node layout above uses offsets inside a node and would use offsets between nodes on disk, so the file can be mapped and searched in place, like the code pack (`src/pack.c`). Opening a database is reading one root record.
- **Content hashes.** Each node gets a BLAKE3 hash of its entries and its children's hashes when it is written. The root hash is then the identity of a database value: equal databases have equal hashes regardless of the order of writes that built them, and a structural diff of two versions skips every subtree whose hashes match.
- **Versions and compaction.** Old root records are old versions, kept for as long as configured. Compaction copies the nodes reachable from the retained roots into a new file and swaps it in, as a garbage collector would; the old file stays valid until the swap.
- **Concurrency.** One writer commits at a time. Readers take a snapshot by pinning a root and never block. Concurrent writers can run optimistically: each records its read set (below), and at commit its read set is checked against the keys written since its snapshot (the diff of two roots). If they are disjoint, the transaction is serializable after the intervening commits and its writes are replayed on the new root; otherwise it reruns. This is the read set used a second time, for isolation instead of selection.

## The production database

Built in `src/dbstore.c`, checked by `make dbstore-check`. `pure serve FILES H --db DIR --workers N` serves one durable database from N worker processes. What a web application needs, and how this database provides it without the shape of a SQL engine:

| need | here |
|---|---|
| multi-key atomic transactions | a handler is `(db, request) -> (db', response)`: everything it writes commits together or not at all, serializably |
| durability | an acknowledged commit survives `kill -9` and power loss: its record is fdatasync'd before any response leaves |
| uniqueness constraints | inside the transaction: `(db-has d (index-key ...))` before the put; serializability makes check-then-put race-free |
| secondary indexes | more keys written in the same transaction (`email/<email> -> id` next to `user/<id> -> row`); they can never disagree with the rows |
| counters, sequences | read-modify-write in the transaction (`examples/db.pure`'s `seq`) |
| range and prefix queries, newest-first | `db-seek`/`db-next` forward, `db-prev` backward, one tree walk per step and no key building |
| counts and pagination | `db-rank` (keys below k) and `db-nth` (key at rank i) are one walk each, from per-node subtree counts: a range count or a jump to page 5,000 costs O(log n), where SQL engines scan |
| data larger than RAM | the tree lives in a file mapped in place; only the nodes changed since the last checkpoint are in memory |
| backups | `pure backup` (`src/backup.c`, `docs/backup.md`) |
| bounded disk use | segments: live bytes counted per checkpoint, sparse segments cleaned, dead ones punched out of the file; compaction in a forked child as the fallback (below) |

### One file of chained records

`DIR/data` is append-only. A 4 KB header (magic `PUREDB02`) holds two superblock slots; then records, each an 80-byte header `[hash][magic][kind][len][seq][time][aux][prev]` and a payload. `hash` is BLAKE3 over the rest of the header and the payload, and `prev` is the hash of the record before, so the records form a hash chain and each record's hash identifies the database's whole history up to it.

- **TXN** records are the logical write set of one commit: the keys at which the new database differs from the one it replaced, each with its new value or a tombstone. They come from `db_diff` of the two versions (it skips every shared subtree, so it costs what changed) and are written as `[len][key][len][value]` blocks, so replay hands values to the tree by pointer, straight out of the mapped file.
- **CKPT** records (with **NODES** records before them when a checkpoint is large) are the tree itself in `src/dbfile.c`'s node format (self-relative nodes, read in place), only the nodes not in the file already, with the root's offset in `aux`. After one is fdatasync'd, a superblock slot is pointed at it (alternating slots, each hashed).

A commit writes one small record (about 150 bytes for `examples/db.pure`'s create-user, against 4.7 KB for appending its node path as `src/dbfile.c` does); node paths are written once per checkpoint (by default every 50,000 commits, 64 MB of TXN records or 1 GB of changed nodes in memory, whichever comes first: `PURE_DB_CKPT_COMMITS`, `PURE_DB_CKPT_MB` and `PURE_DB_HEAP_MB`), so a node that many commits touch, the root first of all, is written once per checkpoint rather than once per commit. After a checkpoint the server swaps the heap root for the mapped one, and the heap nodes are freed once no reader holds them, so memory holds only what changed since the last checkpoint and the rest is paged by the kernel.

**Recovery** takes the newest superblock whose hash and checkpoint record check, maps that checkpoint's root, and replays the records after it forward. It walks record by record, so key or value bytes that happen to look like a record are never parsed as one (a hazard of scanning backwards for a magic number); it stops at the first record whose magic, length, sequence number, chain link or hash is wrong, and truncates the file there. A crash between a checkpoint and its superblock is harmless: the replay meets the checkpoint record and switches to it.

**Replay speed (PR 65).** Replay is one thread applying each logged write to the checkpoint's tree, and recovery is as slow as the longest log a checkpoint leaves behind (64 MB, about 95,000 to 150,000 commits). Two costs dominated, measured on a 200k-user database (15.7M keys) with 149,081 commits (536,506 writes) to replay: on a cold page cache every write waited on random reads of the mapped tree, and the replayed tree was copied into the counted heap after every commit. Now 16 prefetch threads walk the same records ahead of the replay (header checks only; the replay thread still checks every hash) and descend the checkpoint's tree for each key, so those reads are in flight together; and recovery folds the replayed tree into the heap once per 256 MB of arena rather than per commit, changing nodes it alone owns in place meanwhile (`db_mut_lo`; never during requests, whose older roots stay readable). The prefetch threads only read, so the recovered state cannot depend on them: the full backup of the recovered database has the same state hash before and after. Replay of that log: cold cache 3.0 s to 1.4 s, warm 1.6 to 1.9 s to 1.2 to 1.4 s; time from start to recovered, cold, 3.7 to 4.1 s to 2.1 to 2.6 s. `PURE_DB_NO_PREFETCH=1` turns the threads off.

**Replay window (PR 68).** At 1M users a commit's record is about 200 bytes, so 64 MB of log held 200k to 310k commits and recovery took 4 to 15 s (about 20 µs a commit warm, 75 µs cold). A checkpoint now also comes every 50,000 commits, which bounds replay at about 1 s warm and 4 s cold at that size. At 200k users under write 16 (3 workers, three interleaved 30 s pairs) the cap cost nothing measurable: 22,400/s against 21,700/s without it; a 20,000-commit cap was about 10% slower. A clean stop (SIGTERM, as systemd sends, or SIGINT) now checkpoints before exiting: each worker sets a flag in the handler, and its event loop takes the commit lock, checkpoints if any commit came after the newest checkpoint, and exits, so a normal restart replays nothing (149,081 pending commits at 200k users: a 2.9 s stop, then 0 replayed).

### Many workers, one database

Workers are processes, because the arena and slot tables sit at fixed addresses. Before forking, the store maps the committed heap (its allocator state included) and a control block `MAP_SHARED`, and maps the file over a reserved 1 TB range, so every worker sees every committed node at one address and self-relative pointers between heap and file mean the same everywhere.

- **Reads never block.** A request pins the current version (an epoch, read under a seqlock, with a full fence between storing the pin and reading the root; a committer publishes, fences and then reads the pins, so either it sees the pin or the reader sees the new version and retries) and runs the handler with no lock.
- **Writes are serializable by rerunning.** A handler whose result database differs from its input takes the commit lock. If nothing committed since its snapshot, its result commits as is. Otherwise it reruns on the current version under the lock, and that rerun is exactly the serial execution. This is sound only because a handler is a pure function of `(db, request)`: no read sets, write locks or validation are needed, and a rerun cannot have side effects. Superseded versions are freed when no pin is at or below their epoch.
- **Group commit.** A worker runs every request that is ready in one `epoll` round, then makes sure the highest commit it wrote or read is durable before sending any of the responses: whoever takes the sync lock first runs one `fdatasync` covering every record already appended, for all workers. A read waits too if the version it read is not yet durable, so no client ever sees data a crash could take back.
- A resource trap in a handler releases the lock and pin and commits nothing.

### Compaction

Superseded nodes and old TXN records are garbage in an append-only file. After a checkpoint, if the file is larger than twice the size of the last compacted file plus `PURE_DB_COMPACT_MB` (default 256 MB; the live size is kept in the superblock, so a restart does not forget it):

1. The checkpoint has just left the current tree entirely in the file, so a forked child (a grandchild, adopted by init) rebuilds exactly that tree into `DIR/data.new`: it walks the keys in order and builds the tree bottom-up with nodes of 30 of 32 entries (nearly full, with room for the first inserts), as NODES records of about 8 MB and a final CKPT, then a superblock and an `fdatasync`. It reads only the mapped file; workers keep committing to `DIR/data` meanwhile.
2. The child then catches up: it copies the TXN records appended since the copy began into the new file (re-chained, with their original sequence numbers and times), replays them onto the new tree in a private heap of its own, checkpoints it there, and repeats until less than 1 MB of records is left (at most 64 rounds).
3. The first commit after the child finishes, under the commit lock, copies and replays only that short tail, syncs, renames `data.new` over `data`, syncs the directory, and publishes the result as a new *generation* followed by a checkpoint. The pause is bounded by the tail, not by the database: the benchmark thread saw 8 to 18.5 s under the lock at 7 to 12 GB before the catch-up existed.
4. The file of generation g is mapped at reserved range g mod 2 in every worker, so self-relative pointers between the shared heap and the file keep their meaning; a worker remaps when it first sees a new generation. A result computed on an older generation reruns (the commit token includes the generation). The previous range is unmapped, which frees the old file's blocks, once no worker pins a version from before the switch and every older version has been released; only then may another compaction reuse that range.

A crash at any point leaves either the old file (an unfinished `data.new` is deleted at open) or the complete new one. Over HTTP (`PURE_DB_CKPT_MB=8 PURE_DB_COMPACT_MB=32`, 4 workers, 25 s of `POST /users` at 32,500/s): 38 MB compacted to 13 MB (copy and catch-up 60 ms in the background, switch 1.9 ms under the lock with 242 commits replayed), 64 to 30 MB (107 ms, 2.3 ms), 94 to 51 MB (195 ms, 2.7 ms). Before the catch-up the same run paused 4.3, 8.9 and 22 ms, growing with the database.

**Background, not foreground.** The child keeps normal CPU priority and the lowest best-effort I/O level. An idle CPU class (`SCHED_IDLE`, nice 19) was tried first: it did not help the workers, and it starved the copy whenever they were busy. At 200k users under read 16, a 3.2 GB file took 8.9 s to compact instead of 2.7 s. At 1M users, a bloated file stayed at 18.6 to 22 GB for minutes and served 15 to 28% slower than a compact one (benchmark thread, PR 40). The cost to the workers is in the disk: a worker's `fdatasync` makes the device write back everything dirty, including the child's megabytes. So the child writes back its file in 8 MB steps (`sync_file_range`, waiting for the step before, so at most 16 MB is ever dirty) and keeps under `PURE_DB_COMPACT_MBPS` (default 64 MB/s, 0 for no limit). With the limit, read 16 during a copy ran 43-62k/s with p99 under 1 ms, indistinguishable from no compaction; unlimited, it ran 38k/s with p99 1.3 ms. The limit is lifted while the file is larger than (ratio + 0.5) times its live size, because then finishing matters more than the workers' tail latency: a 3.2 GB file with 1.1 GB live compacted in 2.7 s, with one 5 s window at 11.9k/s. `PURE_DB_COMPACT_RATIO` (default 2) sets when a compaction starts.

**Packed nodes on disk.** In the heap, every key of a node sits behind a zero word, so a key taken as a value reads as an uncounted block and is copied rather than shared. A node in the file is immutable and uncounted, so the word is useless there. Checkpoints, compaction and import therefore write nodes packed, without it, which saves 8 bytes per key, and mark them with `pad = 1`. `ins()` never byte-copies a packed node into a node that could be committed; it rebuilds it with `dn_new`. An empty value is no block at all: it points at file offset 16, a zero word of the header that nothing writes, which reads as length 0. Most values in index entries are empty (40M of the 63M at 1M users in `bench/db`). Dropping the zero word took the 1M-user import from 5.44 GB to 4.91 GB (Postgres 4.45 GB, InnoDB 3.5 GB). At 200k users, an import and 20,000 deterministic operations served from the packed file gave the same `dbload check` digest and the same final state hash as on main. Read 16 and write 16 at 1M users were unchanged (53.1k/s and 23.6k/s in one run).

**Compact leaves (PR 81).** Leaves are 97% of the file's nodes, and a packed leaf still spent 77 bytes on a key and its value whose data averages 34 (bench/db: 15.6-byte keys, 18.4-byte values): a 24-byte slot (slice, key offset, value pointer), an 8-byte length word, padding to 8, and for a non-empty value a separate block with its own length word. Every leaf written now (checkpoints, cleaning, compaction, import) is a compact leaf, `pad = 2`: after the header, an offset per entry (u16, or u32 in a leaf over 64 KB), the keys' common prefix once, then each entry as a varint suffix length, the suffix, a varint value length and the value, with the value inside the leaf. Searching one is the same binary search, comparing suffix bytes instead of slices. Nothing outside `src/db.c` reads its bytes: a read copies the key or value it returns out as a block (`dk`/`dv` into the arena, `dks`/`dvs` into a caller's scratch for whole-file walks), and `ins`/`del` rebuild a compact leaf as an ordinary node, as they already did for packed ones. Internal nodes stay packed (3% of nodes, and their slices make the descent cheap). Older files keep working: a packed leaf and its value blocks are read as before and become compact when a checkpoint or compaction writes them again.

| 1M users (63M keys) | before | compact leaves |
|---|---|---|
| `pure backup import` file | 4.91 GB | **2.09 GB** (Postgres 4.45, InnoDB 3.5) |
| import time | 33 s | 25 s |
| after 125 s of write 16 from the import | | 3.16 GB (23,500/s) |

At 200k users (3 workers, sandbox): read 16 59.7k/s on both, write 16 29.6k/s against 27.8k/s, and disk after 65 s of write 16 777 MB against 1.56 to 1.78 GB. `dbload check` gives the same digest on both formats. Recovery's prefetch threads now probe with `db_touch` (a descent that copies nothing): a read that copies into the arena must not run beside the replay thread, whose arena it is.

**Cold start.** A restart keeps the page cache, so only a reboot or a new instance starts cold. At 1M users with the sandbox disk (about 1 GB/s), write 16 ran at 20-22k/s in the first 5 s after `drop_caches` against 24-28k/s with a warm cache. Under an EBS-like throttle (cgroup blkio, 125 MB/s and 3,000 IOPS, gp3's baseline) the first 15 s served almost nothing (188, 712 and 5,236 ops/s in 5 s windows), then full speed (24k/s): the working set is the whole file, so warming is bound by reading 2 GB at the volume's bandwidth (16 s; 7 GB took 3.5x longer before compact leaves). A background thread reading the file sequentially from the start did not help: it filled the cache in the same 15 s but starved the requests' own reads meanwhile (43, 139 and 537 ops/s, then 23k/s), so it is not in. Provisioned gp3 throughput (up to 1,000 MB/s) is the lever for a faster cold start. A restart that replayed many commits also pays one large checkpoint under the commit lock on its first commit (about 50,000 commits' worth); that stall is gone (PR 85): a recovery that replayed 1,000 commits or more checkpoints them inside `dbstore_open`, before any worker serves. At 200k users with 149,081 commits to replay (warm cache, 3 workers, write 16 in 2 s windows right after the port opened), main was up after 1.2 s but ran 5.8-8.2k/s and 11.6-13.4k/s (p99 2.9 ms) in the first two windows. With the change it was up after 3.5-3.8 s (2.2-2.4 s of checkpoint) and ran 30.7-31.5k/s (p99 1.0-1.2 ms) from the first window. The server is unavailable a little longer and never stalls; a clean stop (SIGTERM) still leaves nothing to replay.

**Raced writes keep their result when they can.** A handler whose snapshot is no longer current used to rerun under the lock. With `pure serve --db`, production code now calls logging versions of the primitives (`dbl_*` in `src/db.c`): each records the closed key interval it observed, with no copying, because the keys live in the request's arena or in pinned nodes. Puts and deletes are logged too, and `db-empty` logs everything. Under the lock, `dbs_rebase` walks the TXN records of the commits since the snapshot; their offsets are kept in a ring of 1,024, and the walk only happens if the file generation is the same. If none of those keys lies in the log, the handler would compute the same result on the current version, so its own write set (`db_diff` of snapshot and result) is replayed onto the current version and committed. Otherwise it reruns. Logging writes makes a blind write to a key another commit changed a conflict, so the replay writes exactly what the rerun would. At 200k users under write 16, 72% of races were kept (66,600 against 26,000 reruns), and the per-user counters stayed consistent with the index keys after 16 connections of mixed posts, follows and logins on 300 users. Throughput barely moved, though: 26.2k and 28.6k/s against 25.3k and 27.3k/s on main. Reruns were cheap (these handlers do a few gets and puts), and a first version that validated by diffing the two trees was slower than rerunning. The write mix is bound elsewhere: by the lock hold for append and publish, and by group-commit latency.

**Where write-heavy time went, and what changed.** A profile of write 16 at 200k users (phase timers per worker) showed that the commit lock was the bottleneck: it was held 55 µs per write, about 75% busy across 3 workers, and 30 µs of that hold was `dbs_commit`, 14 µs of it diffing the snapshot against the result to build the write set. The rest of the hold was the append (4 µs), copying the new nodes into the heap (9 µs) and publishing (5-10 µs). Workers also spent about 25% of their time blocked in `fdatasync`. Two changes:

- The write set comes from the keys the handler put or deleted (`db_wkeys`, logged with the reads), looked up in its result while the new paths are still in cache, and it is built before taking the lock. When `db-empty` was used the full diff is still taken, because such a result can drop keys nobody wrote. The set is a superset of the diff: a key put back to its old value is written again, which recovery replays as a no-op, and a rebase already requires that no commit since touched that key. The lock now covers only the check, the append, the copy into the heap and the publish: 28 µs instead of 55 µs.
- Group commit no longer always blocks the event loop. When no sync of this worker is in flight, the loop syncs inline as before, which gives a lone request the lowest latency. When one is in flight, the loop hands the highest pending commit to a per-worker sync thread and goes on serving; the thread fsyncs its own descriptor of `DIR/data`, reopened when the generation moves, then wakes the loop through a pipe. An answer still leaves only once the commit it reports, or the version it read, is durable. A thread-only version measured earlier, while the lock was the bottleneck, gained nothing and cost about 15 µs on a single connection; the hybrid costs nothing there.

Means of repeated interleaved runs against main at 200k users (sandbox, 3 workers): write 16 at 30,700/s against 26,900/s (+14%, four pairs of 20 s runs, every pair in the same direction), read 16 at 70,200/s against 61,300/s (+14%), and write 1 at 11,500/s against 10,400/s (+10%) (three pairs each). The workers are now CPU-bound: CPUs 0-2 at about 90% including the kernel's loopback TCP.

**Compaction under sustained writes.** The output is the live copy plus whatever the catch-up rewrites. Every leaf dirtied while the copy runs is written again by the final checkpoint. At 200k users under write 16, a 16.7 s copy of 954 MB of live data switched in at 1,472 MB. The catch-up now checkpoints by heap use (`PURE_DB_HEAP_MB`) instead of every 64 MB of log. Under a bulk load, the per-64 MB checkpoints had left copies at 2.2x their live size (686 MB live, 1,519 MB file), now 680 MB live and 1,087 MB file. A compaction child that dies (killed, or out of memory) used to leave the state "running" for good, so no compaction ever started again. A plausible cause of the 1M-user file that stayed at 12.8 GB. The next checkpoint now notices that its pid is gone and starts over. Segments (below) now keep a constantly written file near its live size without a copy; compaction is the fallback.

### Segments: reclaiming space without a copy

Compaction bounds the file at about twice its live size but gets there by copying everything, and under sustained writes the file swings between 1.4x and 2.7x. Segments reclaim the garbage where it lies (PR 61):

1. **Layout.** The file is cut into aligned 8 MB segments (header word 3 is log2 of the size; 0 marks a file from before segments, which runs as before until its next compaction writes a new one). No record crosses a boundary unless it is larger than the rest of a segment: a pad record (a NODES record of zeros) fills the rest first. A record larger than a segment spans and is padded at its end (`DbRec.pad` bytes, not payload) so that it never leaves less than a header. So every segment starts with a record and can be read on its own.
2. **Live bytes.** Each checkpoint keeps a table of live bytes per segment: the nodes and value blobs its tree reaches. Bytes are credited when written and debited when the next checkpoint no longer reaches them: the old tree is walked from its root down to the subtrees the new one reuses (the reused offsets are collected as the new nodes are written). The walk needs no reference counts because every value blob belongs to one leaf: a leaf written again copies its values with it, right before it, in the same record. The table goes into the CKPT record after its last nodes (`PURESEG1`, its offset in the last word), so recovery loads it instead of walking 5 GB. `PURE_DB_ACCT_CHECK=1` checks it against a full walk at every checkpoint (`make dbstore-check` sets it).
3. **Dead segments.** A segment below where the newest checkpoint began, with no live bytes, is dead: its old nodes, values and log records are unreachable from that checkpoint and not needed to replay after it. It is punched out of the file (`fallocate(PUNCH_HOLE)`, `F_PUNCHHOLE` on macOS) one checkpoint later, so the older superblock's checkpoint and the log after it stay whole (the fallback if the newest superblock is torn, point-in-time reads, incremental backups), and only once no worker pins and no pending version is older than that checkpoint's publish. Offsets keep growing, so nothing is ever written into a hole and recovery is unchanged; the reserved range is now 16 TB per generation, and a compaction resets offsets past half of it.
4. **Cleaning.** Segments where a few live nodes remain would never die. While the file uses more than `PURE_DB_CLEAN_RATIO` (1.25) times its live bytes, not counting segments already dead, a checkpoint picks the sparsest segments (under 3/4 live) up to about one checkpoint's worth of live bytes, reads the first key of every node in them, and walks from the root along those keys, writing again every node it meets in a marked segment (and the path above it). Their old copies die and the segments are punched later.
5. **Readers.** A worker holds a pinned version without a lock, so a result computed before a checkpoint may still hold nodes the checkpoint replaced. The commit token is therefore the generation and the publish epoch, which moves at checkpoints too: such a result is rebased onto the checkpointed tree (its write set applied), and a value it took from its snapshot that lives in the file is copied, since that blob may be punched once the snapshot is released. `pure backup` reading beside the server holds `DIR/readers` shared, and the server punches only when it can take that lock exclusively; the backup picks its commit from a superblock's checkpoint forward (the log before it may have holes) and refuses a commit older than both checkpoints. The scrub skips zeros up to a segment boundary.

Measured at 200k users (3 workers, imported file 983 MB, 150 s of write 16 in 15 s rounds; sandbox): on main the file grew to 3.2-3.5 GB and compacted twice back to 1.7-1.8 GB, a sawtooth from 1.45 to 3.54 GB, mean 2.38 GB. With segments it stayed between 1.46 and 2.50 GB on disk (`du`), mean 1.98 GB, for 1.0 to 1.36 GB live (the workload adds data), with no compaction; 1.7 GB of the 6.6 GB written was cleaning. Throughput was the same: 28,800/s against 28,200/s. The overhead left is mostly the two checkpoints' worth of garbage that waits for punching, the current log and the 64 MB allocated ahead; at 200k users one checkpoint rewrites a large share of the tree, so at 1M users the ratio should be lower. Under `PURE_DB_ACCT_CHECK`, 90 s of write 16 with a `kill -9` in the middle, then four full backups taken during 40 s of writes, all exported as many records as the root counts and verified.

**Preallocation.** The log is extended with `fallocate` 64 MB ahead of its end, so an append writes inside the file and its `fdatasync` does not have to commit a size change: 75 µs per sync becomes 42 µs on the sandbox's ext4 (a write into explicitly zeroed blocks: 35 µs). Recovery stops at the zeros. A single connection's durable `POST /users` went from p50 122 µs to 78 µs (11,600 durable commits/s on one connection). The file is up to 64 MB larger than its contents.

**Scrub.** Recovery checks every record after the newest checkpoint, which is where a crash can tear the file. A checkpoint also reuses nodes from older records, and those are checked by `dbs_scrub`, which walks the whole hash chain from the first record and returns the offset where it breaks (past a punched segment it resumes at the next boundary, where the chain cannot be verified across the hole). That is a check for media corruption rather than crashes, at the cost of reading the whole file. Per-node checksums verified on first read would make it incremental.

### Measured

Sandbox Xeon (4 vCPUs, KVM, virtual disk where an `fdatasync` costs about 80 µs), `build/http_load` on the same 4 cores, `pure serve examples/db.pure http --db DIR`:

| load | 1 worker | 4 workers |
|---|---:|---:|
| `POST /users` (read-modify-write of a shared counter + insert, durable) | 42,800/s, p50 0.71 ms | 36,400/s, p50 0.80 ms |
| `GET /users/500` | 78,900/s, p50 0.39 ms | 266,000/s, p50 0.07 ms |

Every POST increments one counter key, so with 4 workers almost every write conflicts and reruns under the lock; writes are serial by design, and the 4-worker figure is the serial rate minus the wasted optimistic runs. 117k POSTs with a checkpoint every MB, `kill -9`, restart: the server replayed 6,454 commits after the last checkpoint and came back with all 116,838 users. The file grew by about 150 bytes per commit.

`make dbstore-check`: 30 rounds of a writer committing deterministic transactions (one `fdatasync` per acknowledged commit, a checkpoint every 16 KB, a compaction every ~100 KB of growth) killed with `SIGKILL` at a random moment; every reopen held every acknowledged commit and exactly the contents of the commit it reported, and the next writer continued from there. Each round also cuts a copy at a random length and flips a random bit after the newest checkpoint in another (all reopened at a consistent earlier commit), and flips a random bit anywhere after the header in a third (the scrub found every one). 4 workers doing 20,000 durable read-modify-writes of one counter, with checkpoints every 64 KB and 4 to 5 compactions in forked children during the run, lost no increment (17,000 commits/s, 1.7 commits per `fdatasync` because each worker syncs after every commit there), and the file reopened to the same database. A deliberately wrong check (requiring 1,000 more commits than acknowledged) fails, so the check is live.

`make db-check` also checks `db-next`, `db-prev`, `db-rank` and `db-nth` for every key of a 1M-key tree against the sorted reference: 0.78 µs for all four per key; a scan by `db-next` costs 106 ns per key and by `db-prev` 117 ns (a scan by `db-seek` of a built successor key: 164 ns).

### Not yet

- **Hot keys serialize writes.** Rerunning is exact but wastes the optimistic run when every write conflicts (a global counter). Options: a worker that keeps conflicting takes the lock before running; or per-key commutative updates.
- **Checkpoints run under the commit lock** (about 1 MB of nodes per ms of pause); a background checkpoint from a pinned version would remove the pause.
- **Large transactions** cost about 2.7 µs per written key on the sandbox (12,600 puts of 150-byte values per commit: 1.1 µs in puts, 1.4 µs in the commit, mostly BLAKE3 over the record and the diff). Before this change it was 4.1 µs: hashing now runs four BLAKE3 chunks per vector (SSE2/NEON, 650 to 1,280 MB/s), a put that neither splits nor changes a node's first or last key copies the node's bytes instead of rebuilding it, and the commit record comes straight from the diff walk. Each put in a transaction still copies a root-to-leaf path; in-place update of nodes the transaction owns is the next step.
- A worker that crashes while holding the commit lock (a bug in C, not a handler trap) leaves the shared state inconsistent; the server should then restart all workers, which recover from the file.

## Against Postgres and MySQL

`docs/db-vs-mysql.md` restates these results for an InnoDB engineer, adds a 200k-user run of all three engines with per-operation latency and MySQL tuning checks, and lists which MySQL features exist here.

`bench/db/` (see its README) runs one social-app workload three ways: users, sessions, posts, follows and feeds, with point reads, a unique secondary key, newest-first prefix scans, a fan-in feed (k-way merge in Pure, a join with `order by ... limit 20` in SQL) and multi-key write transactions. Every engine gets the same data from the same generator and gives byte-identical answers (`dbload check`: one digest over 3,000 operations of every kind). The SQL engines get every advantage that is fair: one round trip per operation (single statements and stored procedures), Unix sockets where Pure pays for HTTP over TCP, 4 GB buffer pools, `vacuum analyze`, and a 20 s warm-up. Durability is equal: Postgres `fsync` and `synchronous_commit` on, InnoDB `flush_log_at_trx_commit=1` (binlog off), Pure `--db` (fdatasync per acknowledged commit, group commit).

Setup: sandbox Xeon (4 vCPUs, KVM, 15 GB RAM, virtual disk where `fdatasync` takes about 50 µs, where EBS gp3 takes 0.5 to 1 ms), Postgres 16.16, MySQL 8.0.46, Pure at PR 35 with `--workers 3`. Servers on CPUs 0-2, load generator on CPU 3. 1,000,000 users, 10M posts, 20M follows: 63.6M keys in Pure, 4.45 GB in Postgres. `U=1000000 SECS=20 bench/db/run.sh` (Pure loaded through its handler over HTTP), `PURE_LOAD=import ... run.sh pure` (Pure served from `pure backup import`'s file, the counterpart of loading Postgres by `COPY`), then `MEM=2G bench/db/bigdata.sh`. All four columns come from one session, one run each; the sandbox varies by up to 1.7x between runs.

**Mixes** (ops/s, p50 and p99 latency in µs; `read` is 90% reads, `write` 50% writes):

| mix, connections | Pure, imported | Pure, HTTP-loaded | Postgres | MySQL | Postgres, no fsync | MySQL, no fsync |
|---|---:|---:|---:|---:|---:|---:|
| read, 16 | **43,800** (314 / 1,114) | 37,000 (331 / 1,336) | 22,200 (489 / 3,546) | 7,900 (697 / 15,519) | 22,100 | 9,400 |
| write, 16 | 17,800 (655 / 2,598) | 12,800 (965 / 3,436) | **17,800** (692 / 3,667) | 5,700 (1,973 / 13,661) | 23,300 | 9,000 |
| read, 1 | 11,200 (46 / 444) | **11,700** (44 / 377) | 5,300 (67 / 706) | 2,600 (167 / 1,613) | 6,900 | 3,000 |
| write, 1 | **6,100** (125 / 466) | 5,800 (137 / 914) | 5,500 (135 / 663) | 1,700 (439 / 2,531) | 7,000 | 3,400 |

The HTTP-loaded file is the slower one because it is 18.6 GB after the load (3.4x its live data) and compaction, now paced to 64 MB/s at idle priority, was still working through it during the runs (22.2 GB after them); the imported file starts compact (5.5 GB) and grew to 6.9 GB. After PR 42 (compaction at normal CPU priority, rate limit lifted past (ratio + 0.5)x live), the HTTP-loaded file served as fast as the imported one: read 16 at 44,000/s (p99 1.1 ms), write 16 at 16,500/s (p99 3.1 ms), read 1 at 11,000/s, write 1 at 6,800/s, recovery 2.3 s. Its size did not come back to the imported 5.4 GB: the last compaction during the load wrote 9.6 GB (from 14.2 GB), and the file grew to 12.8 GB over the runs with no further compaction. A compacted copy of the same live data is about 1.75x the size `pure backup import` writes. After PR 47 (no checkpoints during the catch-up, a dead compaction child detected) the same run ended differently: the file was 11.6 GB after the 239 s load, then a compaction during the first runs took it from 10.2 GB to 5.4 GB (live copy 4.85 GB, 18 s in the background, 157 ms switch), and it was 6.1 GB after all the runs; import now writes 4.91 GB. Throughput in that run: read 16 at 40,100/s (p99 1.3 ms), write 16 at 15,700/s (p99 2.6 ms), read 1 at 11,300/s, write 1 at 6,900/s, recovery 3.5 s. After PR 61 (space reclaimed in place: per-segment live bytes, cleaning, hole punching) and the framework split (PR 43, HTTP parsed in `framework/http.pure`), the HTTP-loaded run gave read 16 at **50,300/s** (p99 0.95 ms), write 16 at **19,200/s** (p99 2.1 ms, now ahead of Postgres' 17,800), read 1 at 13,200/s and write 1 at 7,700/s (p50 106 µs). Disk use was 6.2 GB after the load and 7.0 GB after the runs, measured as allocated blocks (`du -sB1`; the apparent size is 23.6 GB because dead segments are punched out). Recovery after `kill -9` took 9.6 s, replaying 95,488 commits after the last checkpoint (up from 1.6 to 3.5 s). After PR 65 (prefetch threads ahead of the replay, fewer folds) the suite measured 14.7 s, replaying 193,791 commits (697,560 writes) in 14.6 s right after the mixes; three more `kill -9`s after 3, 8 and 15 s of write-16 took 4.4, 4.3 and 6.4 s for 194,212, 199,234 and 311,126 commits. The replay window (up to 64 MB of log, about 200 bytes per commit here) now holds 200k to 310k commits, so recovery is 4 to 15 s depending on the cache, against Postgres' 12.4 s. Throughput in that run: read 16 at 39,900/s, write 16 at 18,500/s, disk 6.5 GB after the runs. After PR 68 (a checkpoint every 50,000 commits as well as every 64 MB, and one on SIGTERM/SIGINT), `kill -9` right after the mixes took **1.7 s** (47,053 commits replayed in 1.66 s), and a SIGTERM stop took 3.9 s (the final checkpoint) after which a start took 0.03 s with nothing to replay. Throughput did not drop: read 16 at 45,400/s (p99 1.0 ms), write 16 at 19,800/s (p99 1.8 ms), read 1 at 12,300/s, write 1 at 8,300/s (p50 104 µs), disk 7.0 GB after the runs. After PR 81 (compact file leaves: prefix-compressed keys, varint lengths, values inside the leaf), the space gap closed. Imported: `pure backup import` took 28 to 36 s and wrote **2.09 GB** (4.91 GB before), 2.16 GB on disk when served and 2.77 GB after the runs; read 16 at 43,800/s (p99 1.0 ms), write 16 at 18,900/s (p99 2.1 ms), read 1 at 11,900/s, write 1 at 8,000/s, `kill -9` recovery 1.0 s. HTTP-loaded (219 s): 2.91 GB on disk after the load and 2.97 GB after the runs; read 16 at 44,300/s, write 16 at 17,200/s, read 1 at 11,300/s, write 1 at 7,800/s, recovery 1.0 s. That is below Postgres (4.45 GB plus WAL) and InnoDB (3.5 GB data and indexes plus 2 GB redo) for the same data. Earlier runs, for the trend: before PR 32 (compaction paused writes for up to 18 s) read 16 was 41,000/s and write 16 15,900/s; at PR 32 a run that overlapped an unpaced 34 s compaction fell to 19,700/s and 11,500/s.

**One operation on one connection** (p50 µs; this is mostly round-trip time below 60 µs):

| | auth | user | email | posts | feed | post | follow | login |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Pure | 39 | 38 | 36 | 65 | **137** | 132 | 178 | 116 |
| Postgres | 56 | 48 | 47 | 66 | 634 | 139 | 255 | 134 |

The feed is where the shapes differ most: Postgres fetches every post of every followee (about 200 rows) and sorts them, while the merge reads 20 index keys and 20 bodies.

**Load, size and recovery:**

| | Pure | Postgres | MySQL |
|---|---:|---:|---:|
| initial load | **33 s** (`dbload kv` piped into `pure backup import`); 232 s through the handler over HTTP, 200 users per transaction | 85 s (`COPY`, then indexes, `vacuum analyze`) | 116 s (`LOAD DATA`, then indexes) |
| on disk | 5.44 GB imported, 6.9 GB after the runs; the HTTP-loaded file 18.6 to 22 GB while compaction catches up | 4.45 GB, plus up to 8 GB of WAL | **3.5 GB** data and indexes, plus 2 GB redo |
| `kill -9` during the write mix, to the first answer | **1.6 s** imported, 4.0 s HTTP-loaded | 12.4 s (9.7 s of redo) | 15.7 s |

(The per-operation table above is from the PR 32 session.)

**Bigger than RAM** (each server in a 2 GB memory cgroup that also charges page cache, buffer pools 512 MB): every engine becomes bound by the sandbox's random reads. read 16: Pure 1,130/s, Postgres 37/s, MySQL 270/s; write 16: Pure 530/s, Postgres 260/s, MySQL 1,250/s. One run, with p99s of 50 ms to 3 s; treat these as orders of magnitude.

What this says. With durable commits on both sides and the data loaded the fast way on every engine, Pure serves the read-heavy mix at 2.0x Postgres and 5.5x MySQL with a third of Postgres' p99, ties Postgres on the write-heavy mix at 16 connections with lower tails (17,800/s each; 3.1x MySQL), is ahead on both mixes on one connection, loads 2.6x faster than `COPY`, and recovers from a crash 8x faster. Postgres without fsync still writes faster (23,300/s), which is the headroom group commit leaves on this fast disk. It still loses on space (5.4 to 6.9 GB against 4.45 and 3.5 GB) and, after a large load through the handler, on everything until compaction catches up. The open items:

- **Compaction competes with serving.** A forked copy of a 10 GB file takes 34 to 63 s of one CPU and the page cache; on 3 server CPUs that halved read throughput and quadrupled p99. Addressed after this run: the copy now runs at idle CPU and I/O priority, paced by `sync_file_range` and 64 MB/s by default (Compaction, above); a 200k-user rerun showed no measurable loss during a copy. At 1M users the pacing has the opposite cost: after a 232 s load through the handler the file stayed at 18.6 to 22 GB through 3 minutes of runs, and that file served 15 to 28% less than the compact one. Pacing by the ratio of file to live size, rather than a fixed 64 MB/s, would catch up after a bulk write.
- **Space.** 63.6M keys for what SQL stores as 31M rows plus indexes: every index entry is a full key with its own slot. Empty values no longer take space in the file, and an import fills nodes 30/32: `pure backup import` of the 1M-user data set writes 2.09 GB with compact leaves (4.91 GB with packed nodes, 6.2 GB compacted before them), less than Postgres (4.45 GB) and InnoDB (3.5 GB).
- **Bulk load.** Over HTTP, 4.3 µs per key end to end. `pure backup import` is the counterpart of `COPY`: `build/dbload kv pure 1000000 | pure backup import - -o DIR` loads the same 63,000,001 keys in **27.0 s** (read 7.5 s, sort 10.4 s, build and write 9.0 s; Postgres `COPY` plus indexes 66 s, MySQL 121 s), with the same state hash as the HTTP load (checked at 200k users with `pure backup export` of both). Served from that file in one run on the sandbox: read 16 at 56,100/s (p99 0.75 ms), write 16 at 22,800/s (p99 1.4 ms), `dbload check` with no errors. One run, not a rerun of the whole table.
- **Write-heavy concurrency.** Writes are serial under one lock with 3 workers; Postgres overlaps its writers' work and only serializes the WAL flush. Measured at 200k users, write 16: 53% of commits rerun under the lock (every post reads the global post-id counter `q`, as a SQL sequence would not), 1.65 commits per `fdatasync` of about 75 µs, and the workers use about 55% of their CPUs each, so neither the CPU, the lock nor the disk is saturated. Moving each worker's `fdatasync` into a thread so the event loop kept serving was measured and gave nothing (26.5k and 23.9k/s against 26.0k and 23.0k/s) while it cost the single connection about 15 µs, so it was dropped. What should help is not rerunning a raced handler whose reads the intervening commits did not touch (validate its read set against their diff, then replay its writes), and a non-transactional id allocator for counters like `q`.
- Every Pure number is through `pure serve`'s HTTP path, which Postgres and MySQL do not pay; an application on Postgres pays for its own HTTP server on top of the numbers above.

## Tests from a fixed state

There are two ways to give a test its start state, and the second is what read sets are for.

1. **Seeds are code.** `(def seed () db ...)` builds the state, and a test calls it. This is what `examples/db.pure` does, and selection is exact with no new machinery: `seed` and everything it calls are in the trace of every test that used it.
2. **Fixtures are data** (built). A large start state, such as a copy of production data, is a store definition `(fixture name "path")`, the path relative to the file that names it. The file is either a database log (opened in place; the shallow hash is the hash of its last root record) or text, a sequence of `("key" "value")` pairs with the string escapes of `.pure` source (the shallow hash is the hash of the text; a key given twice is an error). Tests call it like a zero-argument function. It is loaded once per process, outside any test, and its code is a C stub per fixture (up to 64) that returns the installed version's root and, in traced mode, marks the fixture as executed, so the fixture's hash enters the trace like a callee's. Under the plain trace rule every test that called a fixture reruns when it changes; the read sets below narrow that.

## Read sets join traces

In traced mode (`pure test`), each primitive's traced slot holds a wrapper that marks the primitive as executed and logs what it observed, as closed key intervals:

| call | observes | logged |
|---|---|---|
| `db-get d k`, `db-has d k` | whether `k` is present, and its value | `k` |
| `db-seek d k` returning `r` | no key in `[k, r)`, and `r` is present | `[k, r]`, or `[k, ..]` if none |
| `db-count d` | every key | `[.., ..]` |

Consecutive seeks of a scan coalesce into one interval. `pure test FILE --reads` prints each test's read set; in `examples/db.pure`, `get-existing` reads one key and `list-users` reads `["user/" "zzz"]` plus everything (its loop is bounded by `db-count`).

**The selection rule with read sets** (built, in `pure session`). Each test keeps the read set of its last run. When a fixture changes from value F to F′:

1. Compute the diff of F and F′, the sorted keys at which they differ (`db_diff`): walk both trees in key order together, and when both walks stand at the first key of the same subtree (the same node in memory, or the same offset of the same file, since an append-only file never changes an offset) skip it. Two versions of one database cost time proportional to the change: 10 changed keys of 1M take 604 steps. Two independent builds (two text fixtures) cost a merge of both.
2. A test that ran with F, whose trace is otherwise unchanged, reruns if and only if its read set contains a changed key. A test that does not rerun takes F′'s hash in its trace.
3. After an equivalence-proved edit (early cutoff) the recorded read set belongs to the old body, so it is widened to everything: the test reruns on the next fixture change. (Keeping it would also be sound, because the new body returns what the old one returns on every input, but then the recorded set would no longer be the one a rerun logs, which is what the full-rerun check compares.)

The session's full rerun after each edit now also checks every test's read log against the recorded one (exact equality, or a widened set), so a skipped test is checked on both its result and what it read. Making `db_reads_meet` always answer "no" makes that check report `UNSOUND` on the first edit that renames a user, as it should.

`examples/fixture.edits` (8 tests, every one calls the `users` fixture): adding `config/theme` reruns 2 (the theme lookup and the `db-count`-bounded scan); renaming user 2 reruns 3 (two lookups of user 2, one of which now fails, and the scan); the same map written in another order changes the file's hash but the diff is empty, so nothing reruns; returning to the first data after a proved rewrite of `name-of` reruns all 8 with z3 (6 widened sets) and 4 without. Each fixture edit costs 6 to 12 µs to hash and select, and every full rerun agrees.

One caveat, the same as for the arena everywhere: a resource trap is not a value. A `db-put` on F′ copies nodes whose size depends on neighbouring keys the test never read, so arena use can differ between F and F′. The arena is 16 GB and a trap ends the process, so this cannot turn a pass into a different pass, only into a crash that a rerun would see.

Why this is sound. A test observes a database only through the primitives, and each primitive's result is determined by the argument's contents on the logged interval. Every database a test can hold is F, or F after puts and deletes made by the test itself. At a key the test wrote, the result does not depend on F; at any other key, the database agrees with F. So the log over-approximates the keys of F that the test's results depend on (it also lists keys the test wrote itself, which only costs precision). If F and F′ agree on every logged interval, each primitive returns the same value in both runs, so by induction over the run the test executes the same code and returns the same result. The same argument covers a seed written as code once seeds are cached like fixtures, keyed by their Merkle hash, and the session's full-rerun check (`pure session`) is how such an optimisation gets verified before it is trusted, as with proof-driven early cutoff.

`examples/db.edits` shows the gap this closes: adding an unrelated key to `seed` reruns all 9 tests that called it under the trace rule; their read sets show that only the 3 bounded by `db-count` could observe it.

## Proofs

The SMT encoding gives `db` the sort `(Array bytes DbE)` with `DbE = dbnone | (dbsome value)`. `db-empty` is the constant `dbnone` array; `db-put` and `db-del` are `store`; `db-get` and `db-has` are a `select` and a test on its constructor. Every value a program stores is a canonical bytes block, so `select` and `store` are exactly `get` and `put`. A `db` parameter of a `prove` claim is a free array whose present values are passed through a canonicalising lambda (length clamped to the block limit, data zero outside it), so a `db-get` can only return a value a program could build.

In `examples/db.pure`, put-then-has, delete-then-missing, a get after a put returning the put value's length, the default on a missing key, "delete then get is 404" and "create never removes an existing user" are proved for every database and every key in 0.4 to 15 ms; `wrong-put-has-other` is refuted with a counterexample that the machine code confirms. `pure session` proves a rewrite of `delete-user` equal to the original on every database, so the tests it selects do not rerun.

Outside the fragment for now: `db-seek` and `db-count` (they need the key order, so quantifiers), and confirming a counterexample whose parameters include a database (the model is an array over datatypes; it is reported as unknown rather than refuted).

## Measurements

Sandbox Xeon (Intel Xeon @ 2.10 GHz, 4 vCPUs, KVM, x86-64 Linux), gcc 13 -O2, `make db-check` (one run; the sandbox varies by up to 2x between runs). Keys are `user/` plus 8 hex digits (13 bytes) in a scattered order, values 2 to 7 bytes. Every result is checked against a sorted reference, the tree invariants (node fill, order, separators, counts, uniform leaf depth) are checked after each phase, and after every root is released the number of nodes freed equals the number kept.

| operation, 1,000,000 keys | time |
|---|---:|
| put, committed transactions of 1,000 puts | 3.6 µs/put (of which commit 1.3 µs) |
| put, one transaction of 1M puts entirely in the arena | 4.9 µs/put (5.3 GB of arena: every put copies a path) |
| get, present keys in random order | 0.78 µs (1.25 µs before the node search below, 1.0 µs before prefetching) |
| get, absent keys (ascending, so cache-friendly) | 0.12 µs |
| range: full ordered scan by successor seeks | 0.21 µs/key |
| range: 10,000 scans of 100 keys from random starts | 0.26 µs/key |
| delete half the keys, committed transactions of 1,000 | 4.2 µs/delete |
| height of the tree | 5 |

A node's search (`rank`) compares the keys' shared prefix inline (no libc call for a short prefix), finds the first slice not below the key's by a binary search that moves with a conditional move instead of a branch per level, and settles tied slices by length alone when neither key goes past the slice (`kcmp_tail`); a found key is checked by length first. On the same run, present gets went from 1,240 to 1,020 ns (two runs each); absent ones, which stop at the root's prefix, from about 80 to 110 ns. The search then requests every cache line of a node's entries before its first probe (`__builtin_prefetch`): the probes of a binary search depend on each other, so in a cold node they were one miss after another, and requested together they overlap. Present gets went from 1,036 to 782 ns, puts in committed transactions from 2,893 to 2,637 ns, and `examples/uniq.pure` on 10^6 lines of 32 bytes (940k distinct) from 2.3 to 2.1 s.

For context on the same machine and keys: `std::map<std::string, std::string>` (a mutable red-black tree, g++ -O2) takes 1.8 µs per put and 1.75 µs per random get; SQLite 3.53 in memory through Python's `sqlite3` (a `WITHOUT ROWID` table, transactions of 1,000) takes 4.3 µs per insert, 4.5 µs per point select and 0.44 µs per key scanned; those include Python's per-call overhead, which was not separated out. The Pure tree's gets are faster than `std::map`'s while also keeping every old version; its puts are about 2x slower, because each copies about five 1.2 KB nodes.

Over HTTP (`pure serve examples/db.pure http`, before the framework split (`docs/architecture.md`), `build/http_load PORT PATH 16 5`, load generator on the same 4 cores): `GET /users/500` with 1,000 users served 65,000 requests/s (p50 210 µs), the same rate as `examples/web.pure`'s hello world on that run (64,000/s), so the database read is invisible at this scale. `GET /users`, a range scan over all 1,000 users in Pure, served 6,100 requests/s.

On disk, same machine, `make dbfile-check` (the sandbox's virtual disk; an fdatasync costs 0.1 to 0.6 ms here and will differ on EBS or NVMe):

| operation | result |
|---|---:|
| bulk load of 1M keys in key order, 1,000 durable commits of 1,000 puts | 2.4 µs/put, 0.58 ms write+fdatasync per commit, 91 MB file |
| 1,000 commits of one random put each (request-sized) | 203 µs per commit, of which write+fdatasync 186 µs; 4.7 KB appended per commit |
| reopen the 1M-key file | 0.08 ms (find and check one root record) |
| get every key from the mapped file, page cache warm | 1.2 µs/get (the heap tree: 1.1 µs) |
| diff of two versions of the file, 10 of 1M keys changed | 1.2 ms, 604 steps |

A random put appends its whole root-to-leaf path (about 4.7 KB at 1M keys), so a log of small commits grows fast; compaction (below) is what bounds it.

In tests (`pure test examples/db.pure`): 9 tests in 1.9 ms including 1,000 puts and a 1,002-key scan; the same tests pass on ARM64 under qemu.

## Limits and next steps

- **Puts copy a path.** Inside one call, a node created by that call and not yet shared could be updated in place, as arrays will be once uniquely owned blocks are tracked; that would make a transaction of many puts cost about one path copy per node instead of one per put. Commit copies the new nodes once more into the heap; writing them straight into the heap when a call is known to be a transaction would remove that copy.
- **The log is not wired into `pure serve`**, and has no per-node content hashes, compaction or retention policy yet; that belongs to the production database workstream. A fixture's identity is its file's bytes (text) or its last root record (log), not a canonical content hash, so a rewrite with equal contents is detected as a change with an empty diff.
- **Fixtures:** at most 64 per process, text fixtures are parsed with the source reader (fine for thousands of pairs, slow for millions; a log is the format for big ones), and a fixture call is outside the proof fragment.
- **Ordered queries are outside the proof fragment**, and counterexamples with database parameters are not yet rebuilt and confirmed on the machine.
- **ELF builds (`pure build`) have no database.**
- **The committed heap never returns memory to the operating system**; freed nodes go to per-size free lists.
