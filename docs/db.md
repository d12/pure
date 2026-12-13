# The database as a persistent value

Status: the in-memory core is implemented (`src/db.c`, `examples/db.pure`, `tests/db-check.c`), and `pure serve` keeps a committed database between requests. The on-disk format, fixtures as data and the read-set selection rule are designed here but not built yet. Measurements are at the end.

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

Keys and values are bytes, ordered bytewise (shorter first on a tie). Typed tables are a library concern: a row is a record encoded into bytes, and a table is a key prefix, as `examples/db.pure` does with `user/` plus a big-endian id, so that keys sort numerically. A range scan is a bounded loop of seeks: the least key above `k` is `k` followed by one zero byte, so `(db-seek d (succ k) "")` steps forward. Loops need explicit bounds, and `(db-count d)` is always a sufficient one.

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

## On disk (designed, not built)

The disk format is the committed heap, appended to a file:

- **Append-only node log.** A commit writes the nodes that `db_keep` copies (exactly the new nodes reachable from the new root) to the end of one file, children before parents, with child pointers replaced by file offsets. Then it appends a root record (root offset, commit sequence number, the root's content hash, a checksum) and calls `fsync`. Recovery reads the last root record whose checksum is valid; a torn write at the tail is ignored. No write-ahead log is needed, because nothing is ever overwritten.
- **Read in place.** The node layout above uses offsets inside a node and would use offsets between nodes on disk, so the file can be mapped and searched in place, like the code pack (`src/pack.c`). Opening a database is reading one root record.
- **Content hashes.** Each node gets a BLAKE3 hash of its entries and its children's hashes when it is written. The root hash is then the identity of a database value: equal databases have equal hashes regardless of the order of writes that built them, and a structural diff of two versions skips every subtree whose hashes match.
- **Versions and compaction.** Old root records are old versions, kept for as long as configured. Compaction copies the nodes reachable from the retained roots into a new file and swaps it in, as a garbage collector would; the old file stays valid until the swap.
- **Concurrency.** One writer commits at a time. Readers take a snapshot by pinning a root and never block. Concurrent writers can run optimistically: each records its read set (below), and at commit its read set is checked against the keys written since its snapshot (the diff of two roots). If they are disjoint, the transaction is serializable after the intervening commits and its writes are replayed on the new root; otherwise it reruns. This is the read set used a second time, for isolation instead of selection.

## Tests from a fixed state

There are two ways to give a test its start state, and the second is what read sets are for.

1. **Seeds are code.** `(def seed () db ...)` builds the state, and a test calls it. This is what `examples/db.pure` does, and selection is exact with no new machinery: `seed` and everything it calls are in the trace of every test that used it.
2. **Fixtures are data** (designed). A large start state, such as a copy of production data, is a store definition `(fixture name "path")` whose shallow hash is the root content hash of the database in that file. Tests refer to it by name like a zero-argument function. Editing the fixture changes its hash, so under the plain trace rule every test that used it reruns, which is correct but coarse.

## Read sets join traces

In traced mode (`pure test`), each primitive's traced slot holds a wrapper that marks the primitive as executed and logs what it observed, as closed key intervals:

| call | observes | logged |
|---|---|---|
| `db-get d k`, `db-has d k` | whether `k` is present, and its value | `k` |
| `db-seek d k` returning `r` | no key in `[k, r)`, and `r` is present | `[k, r]`, or `[k, ..]` if none |
| `db-count d` | every key | `[.., ..]` |

Consecutive seeks of a scan coalesce into one interval. `pure test FILE --reads` prints each test's read set; in `examples/db.pure`, `get-existing` reads one key and `list-users` reads `["user/" "zzz"]` plus everything (its loop is bounded by `db-count`).

**The selection rule with read sets** (designed). Calls to fixtures are evaluated once per process, outside any test, and a call site gets the cached value, so a fixture's own code never enters a test's trace; the trace records the fixture's root hash instead. When a fixture changes from value F to F′:

1. Compute the diff of F and F′ as a set of key intervals: walk both trees together and skip every subtree with equal content hashes, so the cost is proportional to the change, not to the database.
2. A test that ran with F, whose trace is otherwise unchanged, reruns if and only if its read set intersects the diff.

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
| get, present keys in random order | 1.1 µs |
| get, absent keys (ascending, so cache-friendly) | 0.12 µs |
| range: full ordered scan by successor seeks | 0.21 µs/key |
| range: 10,000 scans of 100 keys from random starts | 0.26 µs/key |
| delete half the keys, committed transactions of 1,000 | 4.2 µs/delete |
| height of the tree | 5 |

For context on the same machine and keys: `std::map<std::string, std::string>` (a mutable red-black tree, g++ -O2) takes 1.8 µs per put and 1.75 µs per random get; SQLite 3.53 in memory through Python's `sqlite3` (a `WITHOUT ROWID` table, transactions of 1,000) takes 4.3 µs per insert, 4.5 µs per point select and 0.44 µs per key scanned; those include Python's per-call overhead, which was not separated out. The Pure tree's gets are faster than `std::map`'s while also keeping every old version; its puts are about 2x slower, because each copies about five 1.2 KB nodes.

Over HTTP (`pure serve examples/db.pure http`, `build/http_load PORT PATH 16 5`, load generator on the same 4 cores): `GET /users/500` with 1,000 users served 65,000 requests/s (p50 210 µs), the same rate as `examples/web.pure`'s hello world on that run (64,000/s), so the database read is invisible at this scale. `GET /users`, a range scan over all 1,000 users in Pure, served 6,100 requests/s.

In tests (`pure test examples/db.pure`): 9 tests in 1.9 ms including 1,000 puts and a 1,002-key scan; the same tests pass on ARM64 under qemu.

## Limits and next steps

- **Puts copy a path.** Inside one call, a node created by that call and not yet shared could be updated in place, as arrays will be once uniquely owned blocks are tracked; that would make a transaction of many puts cost about one path copy per node instead of one per put. Commit copies the new nodes once more into the heap; writing them straight into the heap when a call is known to be a transaction would remove that copy.
- **No disk yet.** The append-only node log, root records, content hashes and compaction above are the next piece, followed by fixtures as data, the read-set selection rule and its full-rerun check in `pure session`.
- **One committed database per process.** `pure serve --workers N` refuses a database handler for N > 1 until the database is a shared mapped file with a single writer.
- **Read sets are logged but not yet used for selection** (`pure test --reads` prints them).
- **Ordered queries are outside the proof fragment**, and counterexamples with database parameters are not yet rebuilt and confirmed on the machine.
- **ELF builds (`pure build`) have no database.**
- **The committed heap never returns memory to the operating system**; freed nodes go to per-size free lists.
