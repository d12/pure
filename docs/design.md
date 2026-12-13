# Pure native prototype: design, status and roadmap

This was the handoff README written when development moved into this repository. It describes the native prototype in `src/`, what it measures today, and the plan from that point. Read `docs/PROMPTS.md` first for the goals in Nat's own words; prompt 3 is the current brief.

Where things now live:

| Path | What it is |
|---|---|
| `docs/PROMPTS.md` | The user's prompts, verbatim |
| `src/*.c` | The native prototype in C: a unity build rooted at `src/pure.c` (see AGENTS.md for the per-file map) |
| `src/drivers.c` | Command-line drivers (`run`, `test`, `prove`, `disasm`, `build`), included by `pure.c` |
| `examples/basics.pure` | Example program with tests and proofs |
| `examples/data.pure` | Arrays, bytes (strings) and proofs over them |
| `examples/records.pure` | Records (an order/line-item model) and proofs over them |
| `examples/sums.pure` | Sum types (shapes, an option, a parse result) and proofs over them |
| `examples/csv.pure` | A program built on the standard library (parse, sort and format a CSV row) |
| `lib/bytes.pure`, `lib/ints.pure`, `lib/hash.pure` | The standard library, written in Pure, with tests and proofs (see "Standard library") |
| `examples/db.pure` | The database as a value: a users API as `(db, request) -> (db', response)`, tests, proofs, and a `main` that serves it on the web framework |
| `framework/http.pure`, `framework/examples/web.pure` | The web framework (HTTP/1.1 in Pure) and a router on it; the language/framework divide is in `docs/architecture.md` |
| `examples/effects.pure`, `examples/objstore.pure` | Outgoing calls through contracts: a document service over a fake S3-like store, with tests, proofs and `effects.edits` |
| `docs/effects.md` | Contracts for external services: the `contract` form, flow handlers, molds, nonconforming fixtures, tests, selection and proofs |
| `examples/fixture.pure` | Fixtures as data (`examples/data/*.fixture`) and `fixture.edits`, where data edits rerun only the tests whose read sets meet the diff |
| `docs/db.md` | Database design: persistent B+tree, commit out of the arena, disk layout, read sets and selection, SMT encoding, measurements |
| `docs/backup.md` | Backups (format, integrity, export/verify/restore, measurements vs pg_dump/pg_restore) and running Pure on one node (data directory, systemd units, recovery, health, S3 shipping design) |
| `research/python-prototype/` | The earlier Python prototype and its experiments (selection versus ground truth, refactors, Z3 equivalence, Python tracing demo), plus `postgres/`, the Postgres hermeticity experiments |
| `research/reports/Precise test selection viability.md` | Report 1: literature, industry practice, the Crux test setup |
| `research/reports/Exact test selection system design.md` | Report 2: hermetic databases, exact tracing, Python prototype results |
| `research/notes/` | Sourced notes behind both reports |

## Build and run

```bash
make                                               # builds build/pure
build/pure test  examples/basics.pure                 # runs tests, records which definitions each executed
build/pure test  lib/bytes.pure lib/ints.pure examples/csv.pure   # several files load into one store
build/pure run   examples/basics.pure count-primes 200000
build/pure prove examples/basics.pure                 # own solver; PURE_SOLVER=auto|own|z3|check (see below)
PURE_PROVE_ONLY=app- build/pure prove FILES           # only the claims whose names start with app-
PURE_SHOW_MODEL=1 build/pure prove FILES             # also prints the solver model behind an `unknown` verdict
build/pure disasm examples/basics.pure send-points    # writes x86-64 and ARM64 code to /tmp/pure_*.bin
build/pure session examples/basics.pure examples/basics.edits   # the edit loop: one top-level form per edit
objdump -D -b binary -m i386:x86-64 /tmp/pure_x64.bin
aarch64-linux-gnu-objdump -D -b binary -m aarch64 /tmp/pure_a64.bin

# ARM64 under emulation (apt-get install qemu-user gcc-aarch64-linux-gnu)
make arm64 && qemu-aarch64 build/pure-a64 test examples/basics.pure

# Standalone ARM64 executable: runs FN on argv ints, prints the result. The host's format by default:
# static ELF on Linux, ad-hoc signed Mach-O on macOS (--target linux|macos to choose)
build/pure build examples/basics.pure count-primes -o build/count-primes
qemu-aarch64 build/count-primes 200000           # 17984; runs natively on Graviton
make blake3-check                                  # src/blake3.c against the official test vectors

# HTTP/1.1 on the web framework (framework/http.pure) over the host (src/host.c); bench/http.sh compares it with Ruby
build/pure serve lib/bytes.pure framework/http.pure framework/examples/web.pure main --frame http.framer --trap http.trap --port 8080 [--workers N]
curl localhost:8080/users/42                       # {"id":42,"name":"user-42"}
```

On Linux the JIT maps code read-write-execute. On macOS (arm64 only) `install()` maps the code region with `MAP_JIT`, toggles `pthread_jit_write_protect_np` around each write and calls `sys_icache_invalidate`. macOS reserves the low 4 GB (`__PAGEZERO`), so there the slot and trace tables sit at `0x10_0000_0000` instead of `0x1000_0000`; ARM64 codegen materialises the address with `a_movimm`, so the same code works for both. Every other OS difference is in `src/os.c`: kqueue for epoll, `F_FULLFSYNC` for `fdatasync` (on macOS `fsync` stops at the drive's cache), no `fallocate` (the log appends), one listening socket shared by the `serve` workers (BSD `SO_REUSEPORT` does not balance). The whole tree, including the `tests/*-check.c` drivers, compiles and links against the real Darwin headers and libSystem with `zig cc -target aarch64-macos` (`make macos`), but has not yet run on an M2: `docs/macos.md` and `tests/macos-smoke.sh` are the confirmation steps.

### The edit loop (`pure session`)

`pure session FILE EDITS [--no-check] [--no-prove]` (`src/session.c`) loads FILE, compiles it, runs every test, then applies each top-level form in EDITS as one edit: a new or replacement `def`, `test` or `prove`. For each edit it prints the time of each phase in microseconds: parse (read the form), hash (convert, shallow hash, `put_def` checks), codegen (both modes, or a cache hit), patch (slot stores), select (`rtest` plus `stale()`), and run (the selected tests). Then:

- for a function edit that selected tests, it may ask the solver whether the new version equals the old one on every input (`prove_equiv`). If so, no test reruns (*early cutoff*, below); otherwise it prints the counterexample and reruns the selected tests. Whether to ask is decided by a cost model (next paragraph); `--prove-always` asks on every such edit, with no deadline;
- a new `prove` claim is proved on entry;
- unless `--no-check`, it reruns every test from scratch without touching the recorded state and checks two things: each result equals the recorded one, and each definition executed is in the test's recorded trace with its current hash. The second is what keeps *future* selections sound; a check of results alone would miss a trace that forgot a callee.

A rejected edit (recursion, arity or type mismatch, changing a definition's kind) is reported and leaves the store unchanged. `examples/basics.edits` walks through each case (run it with `--prove-always` to exercise the cutoffs: its tests take microseconds, so the cost model skips every proof).

**The proof cost model.** A proof only pays if it is cheaper than the reruns it saves. Every test records the time of its last traced run, so the price R of rerunning the selected tests is known before deciding. Trying a proof costs about c, the median of the session's last 32 attempts (encoding included), and saves R with probability p, the share of attempts that proved equality (Laplace-smoothed). The session tries a proof only when p·R > c, and under a deadline of R: the deadline covers encoding, reaches the solver as `(set-option :timeout ms)`, and past it the answer is unknown and the tests rerun. So an edit never costs much more than 2R, a cutoff always costs less than R, and when tests take microseconds no proof starts. Verdicts are also cached by the pair of Merkle hashes, which fix both call closures, so an edit that is reverted and re-applied is not proved twice.

### Code cache on disk

Compiled code persists in `$PURE_CACHE` (default `.pure-cache` in the working directory; `PURE_CACHE=off` disables it), in three append-only files: `syms` (symbol names in id order), `code.pack` (code records) and `code.idx` (key, offset, length per record). `pack_open()` runs before anything else is interned, so a later process gives every name the same id, hence the same slot, so code keys match again. The generated code is position-independent (it names only the fixed slot and trace addresses), so on Linux `code.pack` is mapped `PROT_EXEC` and run in place: a warm start copies no code and touches only the pages it executes. On macOS the records are copied into the `MAP_JIT` region instead, since unsigned file pages cannot execute there.

A stale or diverged symbol table can only cost hits, never correctness: the key is everything the bytes depend on (shallow hash with callee names, own slot id, callee slot ids, target, mode). A process only appends to `syms` if nobody else has since it read the file, under `flock`; the pack lock covers both code files, so index offsets always point at complete records.

### Native executables (`pure build`)

`src/elf.c` writes a static ARM64 Linux ELF with no libc, loader or section headers: a 64-byte ELF header, two program headers, then code. The code is FN's static call closure, compiled by the same `codegen()` as the JIT in production mode, so what tests ran is byte-for-byte what ships. Calls still go through the slot table: the second segment is a zero-fill RW mapping at `SLOTS_P`, and `_start` fills each used slot with an `adr`-computed address, so the file needs no relocations. `_start` parses argv as decimal i64s (missing ones are 0), calls FN, writes the result and a newline with `write`, and exits 0 via `exit`. The output is identical whether built on x86-64 or ARM64. On macOS (`--target macos`, the default there) `src/macho.c` wraps the same code in a Mach-O: the kernel runs no static executable, so it names dyld and libSystem but imports and binds nothing; the entry is `LC_MAIN`, so `main` saves the callee-saved registers, maps the slot table and arena at their fixed addresses with the `mmap` system call (`svc #0x80`; segments would slide with the PIE image), and returns 0 to dyld. Apple silicon runs no unsigned code, so the file carries an ad-hoc signature (a CodeDirectory of SHA-256 hashes of 16 KB pages, SHA-256 in-tree): for a zig-linked binary it reproduces ld64's signature byte for byte. A Mach-O of `send-points` is 16.6 KB, most of it the 16 KB page padding of `__TEXT`. Not yet run on a Mac.

### The host and the web framework (`pure serve`, `framework/`)

The language and the web framework are separate layers (`docs/architecture.md`, Nat's rule). `pure serve` (`src/host.c`) is the language's host. It runs a Pure entry point over byte streams and knows no protocol: it binds an input record (`in`, `now`, `entropy`) and an output record (`used`/`out`/`close`/`need`, or with `--frame FN` a framer that finds each message's end) by field name. HTTP/1.1 is `framework/http.pure`, which is Pure: `http.framer` finds a request's end and answers 400/413 itself, `http.parse` builds an `http.request` (headers stay a raw block read with `http.header`), and `http.send` renders an `http.response`. An app is a handler plus `(def main ((x http.in)) http.out (http.send (handle (http.parse x))))`. `framework/examples/web.pure` routes seven paths in Pure, and its tests call `handle` on request values, so they run exactly the code a live request runs and get exact selection.

The host is one epoll (kqueue) loop per worker: non-blocking accept, keep-alive and pipelining as the framer decides, and a cap of 64 MiB unconsumed bytes per connection. For each call it resets the arena, copies the message in, calls the production JIT code and copies `out` back out, so there is still no GC. A trap becomes `--trap FN`'s answer (`http.trap`: 500 and close) instead of killing the server. `--workers N` forks after compiling, and each worker has its own `SO_REUSEPORT` socket. `--health-port N` is the host's operations port: one status line per connection.

`(now int)` and `(entropy bytes)` in the input record are filled by the host and carried into `http.request`. They are inputs, so handlers stay pure, tests pass literal values, and a write that reruns after a race sees the same values. `(blake3 s)` is a 32-byte BLAKE3 primitive (C code in the slot tables like the `db` primitives, outside the SMT fragment). `examples/app/feed.pure` uses all three for sessions. `docs/dogfood.md` lists what building it found missing.

An entry may take the database: `(def main ((d db) (x I)) O ...)`, where `O` has a `db` field (`http.dbout`, built with `http.send-tx`). The host passes the committed database, and after the call commits the result's `db` (copying its new nodes out of the arena) and releases the old root. A trap commits nothing. With `--db DIR` the database is durable and shared by `--workers` (see "The production database" in `docs/db.md`).

A flow step `(def main ((ev E)) N ...)` calls other services: `E`'s `start` carries the input record, and `N`'s `reply` carries the output record. See `docs/effects.md`.

Not yet, all in `framework/`: chunked request bodies, URL percent-decoding, cookies, sessions, forms and templates. Inbound TLS would go in the host.

## The language (native prototype)

The surface syntax is an interchange format for agents. The canonical program is the store of definitions, keyed by hash.

```
(def f (a (b T)) [T] expr)  function; a bare param is an int, the result type defaults to int; no recursion
(rec R (field T) ...)       record type: a fixed-layout immutable block; records may nest but not cycle
(sum S (variant (field T) ...) ...)  sum type: a tagged block; variants may have no fields
(test name expr)            closed int expression; passes iff it evaluates to nonzero
(prove name (x (y T)) expr) claim: expr != 0 for ALL values of the parameters
(summary name f (x (y T)) r post)  claim about one call: (let r (f x y) post) != 0 for all x, y; once proved,
                            every other proof sees f only through its summaries (see "Function summaries")
(contract C REQ OUT MOLD)   an outgoing call: request record, outcome sum (with a nonconforming variant), mold RAW -> OUT (docs/effects.md)
T: int | bytes | db | (arr T) | R | S
expr: int | "string" | var | (if c t e) | (let x v body) | (and a b) | (or a b)
      (for i lo hi acc init body)          fold acc over i in [lo, hi)
      (while i lo hi acc init cond body)   same, stopping early once cond = 0
      (arr n i body)    (arr T): element i = body, for i in [0, max(n,0))
      (bytes n i body)  bytes: element i = low byte of body
      (flat n i piece)  bytes: the pieces (bytes) for i in [0, max(n,0)) concatenated, built in one pass
      (len a)           length of an (arr T) or bytes
      (get a i d)       element i of an (arr T), or d if i is out of range
      (bget s i d)      byte i of bytes, zero-extended, or d if out of range
      (new R v...)      build a record
      (. R field e)     read a field (R is named so the offset depends on this body and R only)
      (make S variant v...)                 build a variant
      (case S e (variant (x ...) body) ...)  exactly one arm per variant; binds its fields by position
      (prim args) | (f args)
db primitives (docs/db.md): (db-empty) (db-put d k v) (db-del d k) (db-get d k x) (db-has d k) (db-seek d k x) (db-count d) (db-next d k x) (db-prev d k x) (db-rank d k) (db-nth d i x)
prims (ints only): + - * / % band bor bxor shl shr min max == != < <= > >= neg not
strings: "..." with escapes \\ \" \n \t \r \0 \xHH, any byte allowed
```

**Several files load into one store.** Every command takes one or more `.pure` files before its other arguments (`pure test lib/bytes.pure lib/ints.pure examples/csv.pure`, `pure session FILES EDITS`); they are read in order into the same flat store and checked together, and a name defined in two of them is an error. There is deliberately no `(use "path")` form. Names are global and calls resolve by name, so a definition's shallow and Merkle hashes, code key and traces are identical whichever file it came from and in whatever order the files are given: a file is only a way to ship definitions, and an edit names a definition, never a file. A `use` form would add a load-time dependency on the file system and on load order to the program's meaning without changing what any call resolves to. Library names carry a prefix instead of a module system (`bytes.find`, `ints.merge-sort`); the `make` targets read an example's optional first line `; load: FILES` to know what to load with it.

**Data is immutable blocks in a per-call arena.** A value is a 64-bit word: an int, or a pointer to `[len][elements]`, words for `(arr T)` and bytes for `bytes`. Blocks are never mutated, so a string literal lives inside the function's own machine code, and sharing is always safe. Every top-level call (a test, a `run`, later a request) starts with an empty bump arena (`ARENA` control words at a fixed address, 16 GB reserved with `MAP_NORESERVE`), and nothing but the result outlives it, so there is no GC. Allocation is inline: one load, add, compare and store. An arena overflow, or a length above 2^32, executes a trap instruction (`ud2`/`brk`) and the process exits with code 3: it is a resource limit like stack overflow, not a value, and proofs are about executions that do not trap.

**The type check is local.** `src/types.c` checks a definition against its own annotations and its callees' signatures only; `put_def` re-checks the direct callers when a signature changes, and a failed check leaves the store untouched. Types never reach code generation: every operation that reads memory names its element width in the syntax (`get` versus `bget`), so the machine code of a definition still depends only on its own body. Parameter and result types are part of the shallow hash. Accessors are total: reads take an explicit default for out-of-range indices (one unsigned compare covers negative indices), and constructors clamp negative lengths to 0.

**Records are dependencies like callees.** A record is a definition in the store. Users list it among their dependencies, so a record edit re-checks them (atomically), changes their Merkle hash, and enters their code-cache key (field offsets). For selection, a function's traced code also marks every record its body builds or reads as executed, one byte store each at entry; editing a record therefore reruns exactly the tests that ran code depending on its layout. Records are `[nfields][fields]` blocks; in SMT they are one-constructor datatypes. In `pure session`, a record edit recompiles and re-patches its direct users and selects the tests whose traces contain the record; `examples/records.edits` swaps fields, reorders an unused record (selects nothing) and adds a field (rejected, store unchanged), with selection sound on every edit.

**Loops with symbolic bounds are abstracted soundly.** A loop whose bounds are not small constants (`(for i 0 (len s) ...)`, `(for i 0 n ...)`) is encoded as its first 8 iterations exactly, then, if it is still running, the result of the remaining iterations as an *uninterpreted function* of everything they can read: the counter and accumulator at the cut-off, the bound, and the free locals of the condition and body (`smt_loop_abs`). In SMT-LIB that is a free array over a tuple datatype of those inputs, one per syntactic loop, named by the definition's Merkle hash and the loop. The real remainder is one such function, so `unsat` proves the claim for every input of any length. Because it is a *function*, two runs of the same loop on the same data agree: relational claims ("the response is the same whatever the email is") are ordinary claims, and a loop inside an `arr`/`bytes` element body is a function of the element index like any other local, so it is no longer outside the fragment. (Until December 2026 each occurrence got a fresh *oracle* constant instead: no consistency, and loops in element bodies were outside.) Results of block type are made canonical like parameters (length in `[0, 2^32]`, data zero beyond it).

**Opaque calls are uninterpreted functions too.** A callee whose body is outside the fragment, a fixture, `blake3` (whose result is pinned to 32 bytes), and a function with summaries (below) are encoded as applications of an uninterpreted function of their arguments instead of making the whole claim `outside fragment`. The database's ordered queries (`db-count`, `db-rank`, `db-next`, `db-prev`, `db-seek`, `db-nth`) are uninterpreted functions of the database's *key set* (a `(lambda k (is-dbsome (select d k)))` array) and their other arguments: exactly what they depend on, so a put that keeps the key set (overwriting a stored value) provably keeps their answers. Every abstraction marks the definition (`smt_abs`), so a `sat` model is checked on the machine as before and is `unknown`, never `REFUTED`, unless the code confirms it.

**Function summaries: prove a contract once, use it everywhere.** `(summary NAME f params r post)` is the claim `(prove NAME params (let r (f params...) post))`, proved like any other against `f`'s body. From then on every *other* proof sees `f` only through its summaries: a call `(f a...)` is the uninterpreted function's value at `a...`, and each proved summary is the axiom `(forall ((x Uf)) (post x (select uf x)))`, instantiated by the own solver at every application in the query's cone (by Z3 through the `:pattern`). An unproved summary is not assumed, but `f` stays opaque. So a whole-app claim never re-reads a handler: in `examples/app/feed.pure` each handler has a status summary proved against its own body, the routers' summaries (`run-pub`, `run-priv`) are proved from the handlers' summaries alone, and `app-private-routes-need-a-session` and `app-no-5xx` through `handle` from the routers' and `classify`'s. A summary's obligation sees through `f` itself and nothing else; summaries are proved before the claims that may use them (`prove_deps`, depth first, each at most once), and a summary never assumes itself. Expanding everything instead (no summaries) builds a 13.6 GB query for the same app; with them all 23 app claims take 1.0 s and 160 MB (own solver, sandbox Xeon). `examples/summaries.pure` shows the pattern on a small router; `examples/summaries.edits` breaks and restores a summary in `pure session`.

**Proof keys.** A claim's verdict depends on its closure (its Merkle hash) and on the summaries it may assume. `prove_deps` walks the closure, stopping at summarised functions but following their summaries' posts, and hashes the claim's Merkle hash with every reachable summary's Merkle hash and proved bit: the proof key. Verdicts are cached under it, so a claim is re-proved exactly when its code, a summary it rests on, or that summary's status changed. A summary's Merkle hash includes `f`'s, so editing `f` invalidates the summary (`invalidate_merkle` clears its proved state) and every key that included it. Which functions are summarised is part of each definition's SMT name (`smt_epoch`), so adding or removing a summary re-encodes callers. Axioms stay in the long-running solver after an edit: each is a proved fact about the content-addressed function it names, so it stays true.

**Inductive invariants bound the remainders.** For an int accumulator, `smt_invariants` runs Houdini over seven interval templates in `A` (the accumulator) and `E = i - lo` (iterations done): `A >= init`, `A <= init`, `A >= 0`, `A <= init + E`, `A >= init - E`, `A <= 1`, `A <= init + 255 E`, each vacuous past 2^55 steps so no bound can wrap. A template survives if it holds at entry and every step from a state satisfying all survivors preserves it, with every variable the loop reads left free. At the cut-off the remainder is kept if it satisfies the survivors at the exit (`i = hi`, or for a `while` loop a second uninterpreted exit counter clamped between the cut-off and `hi`), else by the largest surviving lower bound, which every reachable exit also satisfies. So "a count never exceeds the length" and "a byte sum is at most 255 times the length" are proved for every length. Properties that relate elements (`upper` leaves no lowercase `a`) still need richer invariants and stay `bounded`. Inference costs a few Z3 queries per abstracted loop: `count-le-len` takes 0.4–0.6 s; `PURE_SMT_DEBUG=1` prints the surviving template mask per loop.

`prove` then works in up to two rounds:

1. The full query. `unsat` is **proved**. `sat` gives a model.
2. If the model is not confirmed (below) and a parameter is a block, the query again with every block at most 8 long, where no loop over a length reaches its remainder. `unsat` there is **bounded**: proved for every input whose blocks have length at most 8. Claims that need induction land here; `make prove` accepts that only for claims named `bounded-*`.

**Every counterexample is confirmed on the machine.** The model is read back (a small parser for Z3's `as const`/`store`/`ite`/`let`/`lambda` array terms), the parameters are built in the arena exactly as the encoding describes them, and the claim's own compiled code is run on them. `REFUTED` is reported only when the real code returns 0. A model the code does not refute is `unknown` if it may rest on an abstraction (a loop remainder or an opaque call), and `MISMATCH` (an encoding bug, never a verdict) if no loop was abstracted. This also cross-checks the SMT encoding against both code generators on every refutation.

**Cached code is keyed by the compiler too.** `code_key` includes `PURE_BUILD_ID`, a checksum of the compiler sources set by the Makefile, so a pack written by one compiler is never executed by another whose code generator differs.

**Sum types are records with a tag.** A sum is a `[n][tag][fields]` block and a dependency of its users exactly like a record (same `D_REC` kind, same trace marks, code keys and re-checks). `case` desugars at conversion into a `let` and a chain of tag tests whose tag constants and field offsets the type check fills in from the sum's definition, so the code generator needed no new node kinds. The type check rejects a `case` that misses or repeats a variant; since an edit that adds a variant re-checks every user, it is rejected while any `case` is incomplete. In SMT a sum is a datatype with one constructor per variant; a `prove` parameter of a sum type is a free tag in `[0, nv)` choosing among canonically built variants. `examples/sums.edits` reorders variants (all tags change, 3 of 7 tests rerun), and drops or adds a variant (rejected, store unchanged).

**Proofs cover data.** A block type `T` is an SMT datatype `(mkT len data)` with an `(Array (_ BitVec 64) E)` data field. Constructors are Z3 lambdas that put the default element outside `[0, len)`, so values are canonical and SMT equality is observable equality. A block parameter of a `prove` is built the same way from a free length in `[0, 2^32]` and a free array, and a record parameter from its fields, recursively. Arrays of blocks or records as parameters (`(arr (arr int))`, `(arr item)`) are outside the fragment for now, since every element would need to be canonical. Constructors with symbolic lengths are fine. In `examples/data.pure`, `cat-len`, `cat-right`, `upper-len` and `upper-idempotent` are proved for strings of every length in 1 to 94 ms each, and the first draft of `cat-right` was refuted with a real counterexample (a negative index).

**Arithmetic follows the ARM64 hardware.** Arithmetic wraps at 64 bits; `x/0 = 0`, `x%0 = x`, `MIN/-1 = MIN`, and shift amounts are taken mod 64. This is the chosen target-specific design: ARM's `sdiv` and `msub` implement it with no branches, and SMT-LIB bit-vectors express it exactly, so proofs are about the real machine semantics. x86-64 emulates it with two branches around `idiv`.

## Standard library (`lib/`)

Written in Pure, each file standalone, every function total (indices clamp, missing results are `-1`, `""` or a caller-given default). Every function has tests; claims named plainly are proved for inputs of every length, `bounded-*` ones for blocks of length at most 8, and claims with an explicit size hypothesis (`(or (> (len a) 4) ...)`) are proved for exactly those sizes. Times are `pure prove` on the sandbox Xeon with Z3.

| file | functions | proofs |
|---|---|---|
| `lib/bytes.pure` | `eq compare match-at starts-with ends-with find contains index-of-byte count-byte slice concat split-count nth-byte-pos split-nth is-space trim to-upper to-lower is-int parse-int format-int` | proved: slice length and contents, concat length/left/right, upper length, upper∘lower = upper, trim never lengthens, split-count >= 1, format of 0..9999 is at most 4 long, **parse(format n) = n for 0..99** (4.3 s; wider ranges time out, so a test sweeps -10,000..10,000 and both extremes). Bounded: eq reflexive, compare = 0 iff eq, compare antisymmetric, p is a prefix of p ++ t, find's result really matches. |
| `lib/ints.pure` | `range slice concat reverse eq index-of contains count sum min max is-sorted insert-sorted insertion-sort merge-at merge-pass merge-sort` | proved: slice/concat/reverse lengths and contents, reverse twice = identity, min/max bound every element (arrays up to 8, 31 and 180 ms with the own solver; Z3 gives up on 8), and the two inductive steps of insertion sort: inserting into a sorted array keeps it sorted (up to 7 long, 4.3 s) and adds exactly one occurrence of x to the counts (up to 5, 1.7 s), so insertion sort's output is sorted and a permutation by induction over its fold. Bounded: index-of's result holds x. |
| `lib/hash.pure` | `fnv1a ushr mix bytes bucket` | proved: bucket is in `[0, n)`, one-byte inputs never collide, logical shift via mask; FNV-1a and the finaliser match reference values. |
| `lib/codec.pure` | `pct-encode b64url json-str json-count json-has xml-text` | proved: base64url length for every input. |
| `lib/s3.pure`, `lib/gmail.pure` | contracts for S3 (put, create-if-absent, get, delete) and the Gmail API (send, list), molds and request builders (`docs/effects.md`) | proved: transport failures and 5xx keep their meaning in every mold, for every body. |

- **Merge sort without mutation.** `ints.merge-sort` is bottom-up; each pass builds the merged array with one `(arr n k ...)`, computing output `k` alone by a merge-path binary search (p + 1 halving steps at width 2^p), so it is O(n log² n), stable and needs no in-place update. It sorts 10^6 ints in 0.88 s (insertion sort: 10^4 in 0.26 s, since every insert copies). Its claims are outside the proof fragment (a loop with a symbolic bound inside an `arr` element body), so `ints-sorts-agree` checks it equals insertion sort on 70 sizes and `ints-merge-sort-big` checks a sorted 20,000-element result with the same sum.
- **Where Z3 gives up:** `sum (a ++ b) = sum a + sum b` times out even for 3 + 3 elements, as do sortedness and permutation of the whole insertion sort (nested symbolic loops with a block accumulator). Proving the fold's step and inducting by hand, as above, is the pattern that works today; loop induction over block accumulators would make those direct proofs.
- Writing the library found two compiler bugs, both fixed here: x86-64 codegen wrote the result of `+ - band bor bxor` with a constant outside int32 to the wrong register (`examples/basics.pure`, `wide-immediates`, fails on the old compiler), and the SMT encoding of `(if c ...)` dropped a space when `c` was a bare variable, so such claims came back `unknown`.

## How the guarantees are bought

- **Exact test selection.** Calls are resolved statically by name, and there are no globals, I/O or load-time code. So a test's result is a function of the code of the definitions it executed. Traced builds add one byte store per function entry (`mov byte [TRACE+sym], 1`). A test is rerun iff a definition in its trace has a different shallow hash, or no longer exists. `stale()` and `run_test()` in `src/tests.c` implement this, with a reverse index from each definition to its tests (`rtest`).
- **One edit recompiles one function in the edit loop.** Every call goes through a slot table at a fixed address (`SLOTS_P`/`SLOTS_T`). Traced code (what tests run) depends only on its own body, and the code cache key (`code_key`) is the shallow hash plus slot ids, target and mode. Relinking is one pointer store. Production code inlines small callees (see "Inlining" under Code generation): its key also names every inlined body, and the production code of the definitions that inlined an edited one is rebuilt before production code next runs, not in the edit loop.
- **Proofs are cached by content.** Each definition is defined in the long-running solver exactly once, under its Merkle hash (`smt_define`). Equivalence of two versions of a function is one query (`prove_equiv`). Loops with constant bounds of at most 64 iterations are unrolled; anything else reports "outside fragment".
- **Proof-driven early cutoff.** Between edits every test's trace is fresh, so after an edit to `f` the stale tests are exactly those whose trace contains `f`, and only because of `f`. If `f` is proved equal to its previous version on every input (callees at their current definitions), each of those tests would compute the same result, so none reruns. Their traces then take `f`'s new hash *plus the static closure of the new body*: the new body may call definitions the old one did not, and a later edit to one of those must still select the test. `extend_trace()` does this; the session's full-rerun check verifies it.
- **Traces cost O(static closure), not O(symbols).** A test can only execute definitions in the static call closure of its body, so `exec_traced()` clears and scans the trace bytes of that closure alone (epoch-marked DFS), instead of the whole 1M-entry table.
- **Edits are atomic.** `put_def` checks callees exist, arity matches for the definition and its callers, and no recursion. A failing edit leaves the store untouched, so it is always well-formed.

## The own solver (`src/solver.c`)

`smt.c` writes SMT-LIB text to a `FILE *` and reads replies from another. `solver_open()` makes that pair an in-process stdio cookie, so `smt.c` does not know which backend answers. `PURE_SOLVER` picks one:

| Value | Behaviour |
|---|---|
| `auto` (default) | Own solver. A query it answers `unknown` (outside its fragment, or not finished within 1 s) is handed to Z3, which is started only then and replayed the transcript. Without `z3` on PATH such queries answer `unknown`. Every claim in `lib/` and `examples/` is now answered without Z3. |
| `own` | Own solver only; `unknown` outside its fragment or after 10 s. |
| `z3` | The Z3 process, as before. |
| `check` | Both on every query. Exits on any sat/unsat disagreement, and evaluates Z3's counterexamples under the own solver's semantics. |

A `check-sat` that adds more than 4M terms (beta reduction and the theory closure can blow up) answers `unknown`, so `auto` hands it to Z3 rather than exhausting memory. `PURE_SOLVER_STATS=1` prints per-query sizes and times; `PURE_SOLVER_LOG=file` saves the transcript.

Per `check-sat`:

1. **Terms.** Commands are parsed to hash-consed terms (Bool and bit-vectors of width 1 to 64; all of QF_BV that `smt.c` emits, plus the unsigned operations, `extract`, `concat` and the extensions). A `define-fun` body is a term over parameter leaves, and a call substitutes its arguments, so every definition is inlined and shared as a DAG.
2. **Rewrites at construction.** Constant folding with the same concrete semantics used for checking, Boolean and `ite` simplification, and `(= (ite c k1 x) k)` collapsing, which removes the 0/1 Booleans `smt.c` emits around every comparison. Sums of constant multiples of atoms are put in a linear normal form, so `(g+1)*100` and `g*100+100` are the same term and `points-rewrite` is proved before any bit-blasting. `min`/`max` (an `ite` choosing between the two operands of its own comparison) get one form for both operand orders, so `(max a b)` and `(max b a)` are the same term: that one rewrite took a refactoring's equivalence proof from 42 ms of CDCL to 0.6 ms.
   **Datatypes, arrays and lambdas** (`src/theory.c`) are eliminated here, so the SAT core only sees bit-vectors. A datatype value is a tuple `[tag, every field of every constructor]`, with the fields of the constructors it was not built with set to the sort's default, so two values are equal exactly when their tuples are; testers compare the tag, selectors pick a slot, and `ite` over two tuples is pushed into the slots. An array is a term (lambda, constant array, store, `ite`, or free array) and a read is resolved by read-over-write: it goes through `ite` and `store`, beta-reduces a lambda (substituting the index for its bound variable), and becomes the element of a constant array. A read of a free array at a closed index is a fresh variable. Terms that mention a `define-fun` parameter or a lambda's bound variable stay deferred and are resolved when substitution makes their operands concrete (every rebuild re-runs these rules). At `check-sat` the cone of the query is closed under two theories: every two reads of the same free array get `i = j -> a[i] = a[j]` (Ackermann), and an array equality is a fresh Boolean `e` with `not e -> a[w] != b[w]` for a fresh witness `w` and `e -> a[i] = b[i]` for every index read in the cone, iterated to a fixpoint. Each added constraint is implied by the theory (or a Skolemisation), so `unsat` is sound; `sat` is reported only when no array equality is true in the model (a false one is witnessed, so the model is real), otherwise `unknown`. Free arrays print in models as `store` chains over the reads, which `run_cex` already parses. One deliberate difference from SMT-LIB: a selector applied to the wrong constructor gives the default, not an unconstrained value; `smt.c` only selects under a tester, and `check` mode would show a disagreement if it ever mattered.
   **Order-only values shrink to a few bits.** A class of terms joined only by `ite` branches and `=`, `<s`, `<u` (no arithmetic, no bit access) is compared only by order. If its variables take N distinct values and its constants lie in `[-M, M]`, any model maps into k bits with `2^(k-1) >= M + N + 1` keeping the constants, the signs and both orders, and a k-bit model sign-extends back, so each such variable becomes the sign extension of a fresh k-bit one. The query is equisatisfiable; the 64-bit model is rebuilt by sign extension and checked against the original assertions. Array elements that are only compared (min, max, sorting, searching) go from 64-bit comparator chains to 4–6 bits: `ints-min-le-8` takes 31 ms, where Z3 gives up after 10 s. `PURE_SOLVER_NOSHRINK=1` turns it off.
   **Random simulation** then evaluates the conjunction of the assertions on 16 inputs (all zeros, all ones, 1, the sign bit, the largest positive value, small values, random words) with the same concrete semantics. A hit is an exact model, so the query answers `sat` without bit-blasting. An edit that changes behaviour usually differs almost everywhere, so its equivalence query is refuted in microseconds.
3. **Bit-blasting** to an And-Inverter Graph with structural hashing: ripple-carry adders, shift-and-add multipliers (rows taken from the operand with more constant-zero bits), division and remainder by a constant as a restoring divider and by a variable as a relation over fresh quotient and remainder bits (`b = 0`: `q = ~0`, `r = a`; otherwise `r < b` and `q*b + r = a` without overflow, checked with a (w+1)-bit product and the partial products whose bit positions add to at least w), which states `r < b` directly instead of hiding it in a divider (`hash-bucket-range`: 20 s and `unknown` before, 72 ms now; Z3 2 s); the relation is kept as a unit clause, so it also holds in later incremental queries, and barrel shifters with the over-width case.
4. **Tseitin CNF** over the cone of the assertions only.
5. **CDCL:** two watched literals with blockers, first-UIP learning with clause minimisation, VSIDS on a heap, phase saving, Luby restarts and LBD-based deletion of learnt clauses.
6. **Model check.** A `sat` model is re-evaluated against every assertion with the concrete semantics, so a bit-blasting bug cannot produce a wrong counterexample. `prove` then also runs the model on the compiled claim (`run_cex`).

**Uninterpreted functions, axioms and lazy extensionality (December 2026).** `smt.c` writes every uninterpreted function as a free array over a tuple datatype of its arguments, so the theory closure's Ackermann constraints are exactly functional consistency. An `(assert (forall ((x S)) body))` (what `smt.c` emits for a proved summary) is an axiom: at check-sat it is instantiated at every index of sort `S` read from a free array in the cone, including reads its own instances create, each instance a consequence of the axiom (anything the solver cannot read is dropped, which only weakens). Extensionality is instantiated lazily: first with witnesses only (an array inequality gets a fresh index where the two differ), which settles most `unsat` answers cheaply; only if the answer rests on an array equality the model cannot back does the same `check-sat` run again with one, then two, rounds of instances at the indices already read (`PURE_SOLVER_EXT_ROUNDS` caps it; default 2). Eager instancing fed itself through lambdas: on the app's `login` it grew 86 reads to 4,724 and 48M AIG nodes (9.8 s); lazily it is 8 ms. Two arrays that hold different constants at one of their first four indices, in every branch of an `ite` of constants, are unequal at construction: keys with distinct literal prefixes (`"u/" ++ id` against `"e/" ++ id`) no longer need a witness, which is what lets a read after an unrelated `db-put` simplify away. The main stack may grow to 1 GB (`setrlimit` in `z3_start`): whole-app terms are deep and the passes recurse.

The caller can bound a query with `(set-option :timeout ms)`; when that deadline, not the solver's own budget, is what ran out, `auto` mode does not hand the query to Z3.

**Incremental solving (opt-in, `PURE_SOLVER_INCR=1`).** The AIG, the bit-blasting memo (terms are hash-consed for the whole session, so a term is blasted once) and the clause database persist across queries. SAT variable v is AIG node v; a node's three Tseitin clauses are added the first time it enters any query's cone and stay, since they only define the node, so they and every clause learnt from them hold in every later query. A query asserts its root as an assumption at level 1 and decides only its own cone's variables (a model of the cone is all the query needs; it is still checked against the assertions). Everything is rebuilt past 4M AIG nodes. It is correct (5,250 random claims against Z3 with no disagreement) but not yet faster, so it is off by default: on four files of 150 unrelated fuzz claims, total proof time was 176–898 ms against 156–826 ms fresh, and on 30 claims sharing one 8-bit multiplier miter 112 s against 98 s. Learnt clauses from one query's assumption do not seem to transfer; reusing the AIG saves little because random simulation and rewriting now answer most queries before bit-blasting. Worth retrying with clause minimisation against the persistent database, or for sessions that re-prove claims after edits.

Soundness evidence for the structured fragment, division and width reduction (all in `check` mode, every refutation also confirmed by running the compiled claim): every claim in `lib/` and `examples/` (about 1,180 queries, including the contract examples), 1,200 random int claims weighted towards `/` and `%`, 360 random claims over bytes, int arrays, a record and a sum type (`bytes.concat`/`slice`/`to-upper`, `bytes`/`arr` constructors, reads in and out of range, `case`, loops), and 800 random order-only claims (min, max, `if`, comparisons; about 95% of their queries were width-reduced): no sat/unsat disagreement. Earlier, random int-only claims (helpers, `if`/`let`/`and`/`or`, all primitives, loops with constant and symbolic bounds) were run in `check` mode, with no sat/unsat disagreement in about 6,700 claims; Z3's counterexamples satisfied the own semantics wherever they were complete. The fuzzing also found two emitter bugs that made Z3 itself give wrong answers by desynchronising its replies: `K_IF` dropped a space (`(=l0 ...`), and two definitions with equal bodies were declared twice (also fixed independently in the data-types work). Both are fixed.

## Code generation

`codegen()` in `src/codegen.c` emits each definition twice, and everything it decides comes from that definition's body alone, plus, in production code only, the bodies of the small callees it inlines (below):

1. **A counting pass** emits the body with every local and temporary ("slot") in memory and logs each slot read and write, label, jump and call, weighting uses by loop depth. Temporaries are never reused, so each has one definition.
2. **Liveness and allocation.** The log is the control-flow graph. Backward liveness over its blocks gives an interference graph (at each write, the written slot interferes with every slot live after it; parameters, which arrive together, all interfere) and the set of slots live across a call. Slots are then coloured by weight: one live across no call may take a caller-saved register (rdi, rsi, r8–r11 on x86-64; x0–x8, x12–x15 on ARM64), otherwise a callee-saved one (rbx, rbp, r12–r15; x19–x28); a slot copied to or from another prefers that one's register, so the copy disappears (a `while` accumulator and the `let` that computes its next value share a register); parameters prefer the register they arrive in. The rest share stack slots by the same interference rule. A graph too large to analyse (over 2^23 words) falls back to every slot conflicting with every other.
3. **The real pass** emits for that allocation. Every emitter reads all its operands before it writes its destination, which is what makes register sharing safe; the x86-64 two-address forms check the one case that matters (destination equal to the second operand).

What it emits: three-address arithmetic (`lea` for adds, `imul r, r/m, imm`, ARM64's native three-operand forms), immediate shifts, `test`/`tst` for `(== (band x c) 0)`, ARM64 logical immediates, multiplies by 2^k, 3, 5 and 9 as shifts and `lea`/shifted adds, constant folding with the exact ARM64 semantics (`fold()`), comparisons fused into branches, rotated `for` and `while` loops (one conditional branch per iteration back), `(if c 1 0)` as `setcc`/`cset`, and an `if` whose two arms are at most two total arithmetic operations each as both arms plus `cmov`/`csel` (no branch to mispredict). Call arguments and incoming parameters go to their registers by a parallel move (cycles broken with `xchg` or x17). Frames are minimal: a leaf that fits the caller-saved registers has no prologue at all (`c8` is `imul rax, rdi, 3; xor rax, 5; ret`); x86-64 pushes only the callee-saved registers it uses, keeps spills at `[rsp + 8k]` with no frame pointer, and aligns rsp only when it calls; ARM64 saves x30 only when it calls. x86-64 jumps start as rel8 and are widened only when they do not reach (the body is re-emitted), and a jump to the next instruction is dropped. All of it is emitted straight to machine code: no assembler, linker or libc in the generated code.

**Loop facts.** Inside a `for`/`while` body: a product `(* i k)` of the loop counter and a value that the loop never rebinds (a local bound outside it, or a constant other than 0, ±1, 2^k, 3, 5, 9) becomes a running product, `t = lo*k` on entry and `t += k` per step, equal to `i*k` at every iteration under wrapping arithmetic, so nested's inner loop has no `imul`. A read `(get s i d)`/`(bget s i d)` where `i` counts from a constant ≥ 0 up to `(len s)` (a `for`/`while` bound, or an `arr`/`bytes` element loop over `(len s)`) and `s` is a local is in range, since locals are never reassigned and the bound is evaluated once: it is a plain load. Division and remainder by a constant 2 ≤ |d| ≤ 2^62 are a high multiply, shift and sign fix (Hacker's Delight 10-1), checked against C's `/` on 6M (n, d) pairs including INT64_MIN. `(and (>= x lo) (<= x hi))` on a local with constants (also `>`/`<`) is one unsigned compare of `x - lo`, which also lets such an `if` become a `cmov`/`csel`; and chains of `+`/`-` by constants fold into one add.

**Inlining** (production code only). A call to a function whose body has at most 48 nodes, counting its own inlined callees, is replaced by a copy of that body with fresh locals; parameters are bound by `let`, or substituted when the argument is a local or a constant (no effects to order). Inlining at a definition's own call sites stops after 1,024 added nodes. `PURE_INLINE=0` turns it off. This is the one place where codegen reads another definition, so the invariant "codegen depends only on the definition's own body" now holds for traced code and is replaced, for production code, by "codegen depends only on the definition's body and the bodies it inlined, all of which are in its code key":

- `code_key` for production code adds, for each call site in order, whether it is inlined and, if so, the callee's shallow hash, slot ids and record layouts and (recursively) its own expansion hash. Two programs with equal keys compile to identical code; the pack on disk stays exact.
- After an edit to `f` (or a record), `reinline()` walks `f`'s callers and marks those whose production key changed; a caller whose key is unchanged did not inline `f`, so its callers are not reached through it. `prod_sync()` rebuilds them before production code next runs (counterexample replay; `run`, `serve` and `build` compile from scratch). The inliner's two memos (clamped expanded size, expansion hash) are updated by the same kind of walk on `put_def`: a size is recomputed only while sizes change, so an edit does not pay for its whole caller cone. An expansion hash also records, per call site, whether the callee is inlinable, so when a callee's size changes, its direct callers' expansion hashes are invalidated too. The first version missed this: on the 100k-definition scale program (`gen_scale.py ... 100000 6000 200 10 0.3 0.05`), a caller that had not inlined `u` kept its hash after `u` became inlinable, so its key no longer described its code. The code still behaved correctly (it called `u` through its slot), but the session check reported 914 stale-code lines over 40 edits, and the code cache could have matched that key to the wrong code. With the fix, the check reports 0 over all 200 edits.
- Traced code never inlines, so a test's trace is still exactly the definitions it executed, selection is unchanged, and the edit loop still recompiles one definition (plus one production copy). Tests do not execute the inlined copies; the differential fuzzer (below) and `pure session`'s full-rerun check cover them: the check rebuilds pending production code, clears the memos and compares every installed code key with a freshly computed one, and reports stale code as unsound. Disabling the rebuild makes it report 39 stale copies on `examples/inline.edits`.

The alternative, inlining in traced code too with a trace mark at each inlined copy, was built and measured first: traces stayed exact, but each edit recompiled every traced inliner, and on the 100k-definition program the median edit's codegen went from 0.01 to 0.5 ms (total 0.26 to 0.93 ms) while test reruns gained less than that. Production-only inlining keeps the edit loop at 0.03 ms for codegen.

Correctness was checked differentially: about 8,500 random programs (`if`, `let`, `for`, `while`, calls with up to six arguments, arrays, bytes, records, all primitives, edge constants) gave identical results under the new and the previous code generator on x86-64, and 1,900 under qemu-aarch64 (the final version: 3,000 and 550, half of them with expressions nested 5–8 deep). The fuzzer found one bug in the old generator (with a 64-bit immediate, `+ - band bor bxor` left the result in rcx; also fixed independently on main) and one in the new allocator before it landed (parameters dead on entry could share a register).

Inlining, loop facts, constant division and range tests were checked the same way against the previous generator: 6,000 random programs on x86-64 and 1,400 under qemu-aarch64, with the fuzzer extended by counted loops over blocks (unchecked reads, counter products) and range tests, plus every `>=`/`>` × `<=`/`<` range over 13 edge constants on 16 inputs on both targets. The only disagreements were programs that exhaust memory or time out under both.

## Measured so far

From the native prototype, on this session's Xeon VM unless noted:

- `basics.pure`: 7 of 7 tests pass on x86-64, and on ARM64 under qemu.
- `data.pure`: 10 of 10 tests pass on x86-64 and on ARM64 under qemu; 24 definitions compile in 0.19 ms (3,880 bytes x86-64, 4,744 bytes ARM64). Proofs: 6 proved, `wrong-upper-first` refuted with `s = "pp"`.
- Loop proofs (`data.pure`, Z3 5.5): with invariant inference `count-le-len` (0.4–0.6 s) and `sum-bytes-le-255-len` (0.5 s) are proved for every length. Before inference, `count-le-len` was only bounded in 314 ms; `bounded-upper-has-no-lower-a` 66 ms, `bounded-eq-refl` 4 ms; `wrong-upper-identity`, `wrong-few-x` (a string with 3+ `x`) and `wrong-sum-nonneg` refuted in 7–45 ms, each confirmed by running the compiled claim.
- `sums.pure`: 7 of 7 tests on x86-64 and ARM64 (qemu). Proofs: `or-else-some` 1 ms, `scale-zero` 107 ms, `perimeter-doubles` 235 ms, `index-in-range` (a `while` search, every length) 0.3–0.5 s; `wrong-scale-keeps-perimeter` refuted and confirmed in 77 ms. Non-linear claims (`area (scale s 1) = area s`, three multiplications) still time out in Z3.
- `records.pure`: 5 of 5 tests on x86-64 and ARM64 (qemu). Proofs: `swap-twice` 10 ms, `line-total-no-qty` 2 ms, `rename-keeps-total` 0.3 ms, `manhattan-symmetric` 0.8 s; `wrong-discount-unbounded` refuted in 34 ms. Non-linear claims are where Z3 struggles: `(* s c) / 100 <= s` for `0 <= s <= 10^6` took 8.9 s, so it is left out of the example; it is a good benchmark for the in-tree solver.
- Bytes throughput: build a 100 MB string, upper-case it, count one byte (`(count-byte (upper (bytes n i (+ 97 (% i 26)))) 65)`, n = 10^8): Pure 534 ms; the same loops in C take 513 ms at -O0 and 258 ms at -O2 (`gcc`, wall time including page faults). Pure is at C -O0 here; the gap to -O2 is per-element bounds checks, the `%` branch pair and no vectorisation.
  - 19 definitions compile in 0.11 ms (1,195 bytes of x86-64 code; 1,764 bytes on ARM64).
  - `count-primes 200000` returns 17,984, correct, in 19.8 ms natively and 48.8 ms under qemu.
- Own solver over datatypes and arrays (sandbox Xeon, 4 cores, Z3 5.5.0): `pure prove` over every file in `lib/` and `examples/` (as `make prove` loads them) took 13.7 s in the default `auto` mode, against 81.3 s on main before this change, where every array, record and sum query went to Z3. No query is handed to Z3 now (`PURE_SOLVER_STATS=1` reports none). Claims Z3 gives up on (10 s per query): `router-status` 0.40–0.46 s, `ints-min-le-8` 31 ms, `ints-max-ge-8` 181 ms; `bounded-user-status` 50 ms against 11 s; `hash-bucket-range` 72 ms against 2.0 s. Insertion sort with no size hypothesis on the fold steps: `ints-insert-count` 0.6 s (3.9 s before width reduction), the whole sort's count preserved for 4 elements 2.2 s (Z3 2.4 s); for 6 elements, and sortedness for 8, both solvers answer `unknown`.
- Proofs on `basics.pure` (sandbox Xeon, own solver against Z3 5.5.0; `pure prove`, 3 runs each, `PURE_SOLVER=own` and `=z3`):
  - `penalty-bounded` 0.7 ms (Z3 10–11 ms; it is the first query, so this includes Z3 warm-up, measured at 290 ms on an earlier machine). 1,168 AIG nodes, 3,285 clauses, 7 conflicts.
  - `points-rewrite` under 0.1 ms, decided by the linear normal form (Z3 0.3–0.4 ms; without the normal form our CDCL needed 122k conflicts and 8 s).
  - `wrong-claim` (`x+1 > x`) refuted in 1.0 ms (Z3 4.2–4.4 ms) with the counterexample `x = 0x7fffffffffffffff`.
  - Whole process: 3.6 ms per `pure prove` against 18 ms with Z3 (mean of 20). Verdicts are identical.
  - 1,800 random int claims (300 fuzz files): total 12.0 s against 24.6 s, median 0.20 ms against 1.40 ms, p99 85 ms against 143 ms, max 2.05 s against 2.82 s.
  - Session proofs (`pure session`, `PURE_CACHE=off --no-check`): on `basics.edits` median 0.13 ms against 0.52 ms; on the 100k-definition scale program (`bench/gen_scale.py`, 111 equivalence proofs) median 54 ms against 336 ms, mean 437 ms against 1,426 ms. With random simulation and the min/max rewrite (below), the same 111 proofs take 169 ms in total (median 0.36 ms): every refutation comes from simulation, without bit-blasting.
  - Weak spot: division and remainder by a variable. One fuzz claim (`(% x y)` inside a comparison) is not decided by our CDCL in 10 s, which Z3 proves in 0.5 s; `auto` hands it to Z3 after 1 s. With symbolic loop bounds, our models sometimes pick a bound so large that `run_cex` cannot replay it within its 2 s deadline, so the verdict is `unknown` where Z3's smaller model is confirmed (2 of 360 fuzz claims); preferring small models (minimising the magnitude of loop-bound variables after `sat`) is the fix.

- Whole-app proofs with summaries (sandbox Xeon, `PURE_SOLVER=own`, `PURE_PROVE_ONLY=app- build/pure prove lib/bytes.pure framework/http.pure examples/app/feed.pure`): all 23 app claims proved in 1.0 s of process time, 160 MB peak RSS, no Z3. Through the full `handle`: `app-private-routes-need-a-session` (every route `classify` sends to a private handler answers 401 unless the request carries a live session) 7.6 ms, `app-no-5xx` 11.7 ms; non-interference `app-profile-ignores-email` (the public profile's status and every byte of its body are the same whatever the email stored for any user) 3.7–4.8 ms, decided by simplification alone. The per-handler status summaries take 0.5–290 ms each (`signup` 286 ms, `user-posts` 153 ms), `classify`'s summary (`app-only-gets-are-public`) 456–489 ms; `app-sessions-independent` 32 ms. Before this change `app-sessions-independent` and `app-only-gets-are-public` were `unknown` to the own solver (Z3 took 0.7 s and 10 s), and the whole-handler claims were outside the fragment. Without summaries the same whole-app claims build a 13.6 GB query; with eager extensionality `login`'s status summary took 9.8 s (48M AIG nodes), lazily 8 ms.
- `flat` (`examples/summaries.pure`, x86-64): `html` of 100,000 bytes that all escape (400,000 bytes out) in a test run of 12 ms for all 19 tests; the feed app's `json-str` and `pct-decode` were O(n²) (prefix sums plus a binary search per output byte, a rescan per output byte) and are now one pass. All 60 feed tests pass unchanged.
- Regression check of the encoder and solver changes (`PURE_SOLVER=check`, own solver against Z3 5.5 on every query): `lib/bytes`, `lib/ints`, `lib/codec`, `framework/http` and `examples/{basics,data,db,csv,sums,records}` give the same verdicts as before with 0 disagreements in 1,345 queries, except `bytes-int-roundtrip-0-99`, `unknown` before and proved now.

From the Python prototype (`research/python-prototype/`, report 2):

- Across 587 single edits, 300 multi-edit changes and a 400-edit chain, selection never missed an affected test.
- Memoised re-evaluation did 1.4% of a full run's work for logic edits.
- Normalised hashing plus Z3 cut needless reruns after behaviour-preserving refactors from 3.77 tests to 0.11.

- `pure build` (sandbox Xeon, gcc 13.2 aarch64 cross, qemu-aarch64 8.2):
  - `count-primes` builds to an **848-byte** executable (408 bytes of code in 2 functions, the rest headers, `_start`, argv parsing and printing) in 0.08–0.5 ms, and prints 17,984 for 200,000 under qemu.
  - The same algorithm in C: `aarch64-linux-gnu-gcc -O2 -static` (glibc, `printf`/`atol`) is 633,712 bytes (532,408 stripped); with `-nostdlib` and a hand-written `_start`, stripped, 1,056 bytes (468 of `.text`). gcc inlines both functions into 192 bytes of `main`, against Pure's 408.
  - Run time under qemu, mean of 5 (emulated, so only indicative): gcc -O2 no-libc 42 ms, gcc -O2 glibc 50 ms, Pure 74 ms. Pure's inner loop is the gap; benchmarks on real Graviton are still needed.
- BLAKE3 (`src/blake3.c`, portable scalar, -O2 on the Xeon): matches all 35 official test vectors (lengths 0 to 102,400, 131-byte extended output). It costs about 105 ns for 32 bytes, 330 ns for 100 bytes and 2.3 µs per KiB, against 15/55/500 ns for the old multiply-mix. A definition's hash input is usually under 200 bytes, so an edit pays well under 1 µs for its two hashes. NEON/AVX2 multi-chunk compression is not done; only inputs over 1 KiB would benefit.

- Edit loop and cache (sandbox Xeon, 4 cores, noisy; generated program of 106,000 definitions (five layers of 20,000 functions, each calling two in the layer below) and 6,000 tests; 200 random edits, about a quarter behaviour-preserving):
  - Per edit, with code not yet cached and no proofs: median parse 3.0 µs, hash 4.6, codegen 4.4, patch 0.1, select 0.1, run 0.1, about **13 µs end to end** (`pure session big.pure big.edits --no-check --no-prove`). 200 edits reran 62 tests where full reruns would have run 1,200,000.
  - With the full-rerun check on every edit: selection sound on all 200 (one full rerun of 6,000 tests is about 40 ms). On `examples/basics.edits` too, including cutoffs followed by edits to newly called helpers.
  - Equivalence proofs, before the cost model: 47 tried, 2 proved equal and cut off reruns. A proof cost a median 29 ms at this scale (Z3 must first be given each callee's definition) and 0.3–1.5 ms on `basics.pure`, while the reruns it saved cost microseconds. With the own solver, `bench/gen_scale.py`'s 200 edits (`--prove-always`) tried 111 proofs costing 85 s in total to save 0.36 ms of reruns. See "Making proofs pay" below for the cost model and the current numbers.
  - Code cache: cold compile of all 212,000 code objects (both modes) 600–670 ms; warm from disk 55–100 ms for compile plus 60–95 ms to open the pack (symbol table 30 ms, index 30–60 ms). Pack 23 MB plus a 6.8 MB index. Parsing the 106,000-definition source file was then the largest cost of a process start, at 500–1,000 ms; it is now 270–315 ms (below).
  - Running 6,000 tests (mean 6 definitions executed, static closure up to 31): 30–56 ms with closure-sized traces, against 120–158 ms when every test cleared and scanned the whole trace table.
  - `basics.pure` warm start: compile 0.007–0.02 ms from the pack, against 0.14–0.25 ms cold.

- `web.pure`: 16 of 16 tests on x86-64 (0.04 ms for all of them). `curl` against `pure serve` returns the same bodies for `/`, `/hello/Nat`, `/users/42`, `/users/abc` (400), `/add/40/2`, `/search?q=pure`, `POST /echo`, `/agent`, `/nope` (404) and `DELETE /` (405). Proofs (Z3): `not-found-is-404`, `index-status`, `echo-status` proved in 6–12 ms; `bounded-echo-is-body` 0.17 s; `bounded-user-status` (every `user` response is 200 or 400) 11 s; `wrong-text-always-ok` refuted. The whole-router claim "every status of `handle` is 200, 400, 404 or 405" (`router-status`) is proved by the own solver in 0.4–0.5 s for every request; Z3 answers `unknown` after 2 × 10 s. With the own solver, `bounded-user-status` takes 50 ms (Z3 11 s). Loops inside a `bytes`/`arr` element are outside the fragment, which is why `digits` uses a loop-free `pow10`.

## Benchmarks (`bench/`)

Measured 2026-12-13 on the sandbox Xeon (Intel Xeon @ 2.30 GHz, 4 vCPUs, KVM, x86-64 Linux), gcc 13.3, Ruby 3.3.6 built from source with `--enable-yjit`, Python 3.13.18, Node 22.23. ARM64 has not been timed: qemu numbers would mean nothing, and no Graviton or M2 was available.

**Speed** (`bench/run.sh /opt/ruby-3.3.6-yjit/bin/ruby`; the Pure and C columns were re-measured after the code generator rewrite, best of 5, the same day on the same machine type; Ruby, Python and Node are from the first run). Every implementation in `bench/kernels.{pure,c,rb,py,js}` runs the same algorithm and must return the same result. Times are the kernel alone, in ms, timed inside the process, best of 3 (one run when it takes over 2 s); Ruby, Python and Node first call the kernel 40 times on n = 50, because YJIT only compiles a method after 30 calls and cannot replace a running loop. Pure's time excludes load and compile (0.3 ms for the whole file). "C -O2 noinline" marks every function `noinline`, as Pure did before it inlined.

| kernel | Pure | C -O0 | C -O2 | C -O2 noinline | Ruby | Ruby YJIT | Python | Node |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| nested 10000 | 42.3 | 198.7 | 33.1 | 33.0 | 3,471 | 691 | 5,300 | 78.0 |
| primes 1000000 | 182.9 | 181.7 | 177.6 | 179.0 | 1,934 | 203 | 3,156 | 107.5 |
| chain 10000000 | 68.4 | 73.6 | 2.6 | 67.4 | 1,718 | 261 | 2,220 | 19.1 |
| collatz 1000000 | 204.4 | 347.2 | 181.1 | 180.4 | 5,395 | 848 | 7,035 | 1,228 |
| strings 100000000 | 437.3 | 508.7 | 265.5 | 268.4 | 5,341 | 4,292 | 3,208 | 422.4 |

Before the rewrite Pure took 55.9, 178.0, 77.5, 332.6 and 498.0 ms on these kernels.

After inlining, loop facts and constant division (2026-12-13, same machine type, a slower moment: best of 5, previous Pure build and C interleaved in one loop; `PURE_CACHE=off build/pure run bench/kernels.pure K N`):

| kernel | Pure | Pure before | C -O0 | C -O2 | C -O2 noinline | Pure / C -O2 |
|---|---:|---:|---:|---:|---:|---:|
| nested 10000 | 41.3 | 62.9 | 259.9 | 47.3 | 47.4 | 0.87 |
| primes 1000000 | 244.7 | 246.3 | 255.9 | 240.9 | 241.3 | 1.02 |
| chain 10000000 | 6.7 | 100.2 | 186.9 | 3.5 | 104.9 | 1.91 |
| collatz 1000000 | 268.1 | 276.4 | 491.2 | 264.3 | 268.0 | 1.01 |
| strings 100000000 | 291.9 | 681.3 | 812.0 | 268.7 | 268.7 | 1.09 |

Pure is now within 1.1× of gcc -O2 (with gcc's inlining) on four of five kernels and faster on nested. chain is 15× faster than before; the remaining 1.9× is gcc vectorising the inlined loop body. strings went from 2.5× to 1.09×: the range test is a `cmov`, `bget` in a counted loop is a plain load, and `% 26` is a multiply.

- nested: sum over i, j < n of `(i*j) xor (i+j)`, 10^8 inner iterations. primes: trial division up to √n, below 10^6. chain: a loop calling c1 → c2 → … → c8 (8 calls per iteration, 8×10^7 calls). collatz: total steps to reach 1 for every k < 10^6 (1.3×10^8 steps). strings: build a 100 MB string, upper-case it, count one byte. In Ruby and Python, the string build is a loop but `upcase`/`upper` and `count` are the C built-ins that real code would use.
- **Pure takes 1.01–1.28× the time of C -O2 noinline on nested, primes, chain and collatz** (chain 1.01×, primes 1.02×, collatz 1.13×, nested 1.28×) and 1.63× on strings; gcc's inlined chain is 26× faster. Collatz's C uses a branch per step that mispredicts; Pure's `if`-to-`cmov` beats a branchy C version of the same algorithm (gcc -O2, 211 ms). Pure is 1.1–16× faster than YJIT (1.1× only on primes, where 64-bit division dominates) and 11–82× faster than CRuby, so the "Ruby is the upper bound" goal holds. Node beats Pure on primes (V8 divides in 32 bits once it sees small integers; 64-bit `idiv` dominates every 64-bit implementation, so C -O2 gains nothing here), on chain (V8 inlines the chain, as gcc -O2 does) and on strings (V8 keeps the loops tight with no bounds checks).
- **Code size** (`bench/size.sh`): machine code for the 17 kernel functions against gcc's `.text` for the same functions (no `main`, no unwind tables, no CET padding; C's strings calls `malloc`/`free`, Pure's allocates inline from the arena).

| compiler | x86-64 bytes | ARM64 bytes |
|---|---:|---:|
| Pure | 1,129 | 1,332 |
| gcc -O0 | 1,066 | 1,348 |
| gcc -O2 | 893 | 936 |
| gcc -Os | 488 | 744 |
| gcc -O2 noinline | 781 | 952 |
| gcc -Os noinline | 462 | 792 |

With inlining, Pure's x86-64 code is 1.26× gcc -O2 (it was 904 bytes, 1.16× gcc -O2 noinline, before inlining; 2.6× before the rewrite); ARM64 is 1.42× gcc -O2 (1,364 bytes before inlining). Cold compile at 100k definitions is unchanged (1.8 µs per definition, 191 ms for production code, against 200 ms before) and the code is 5.0 MB instead of 8.0 MB.

**Codegen weaknesses that remain** (`build/pure disasm bench/kernels.pure FN`; the accumulator-only arithmetic, callee-saved-only allocation, fat prologues, `cl` shifts, unrotated `while` and parameter shuffles listed here before are fixed, above, and so are no inlining, no strength reduction and bounds-checked byte loops):

1. No vectorisation: gcc's chain and strings loops use SIMD (chain 1.9×, strings 1.09×). Byte loops whose reads are now unchecked are the natural first target (NEON on the real machines).
2. Traced code (tests) is not inlined, so tests run the slot-call version; the production copies are covered by the fuzzer and the session check, not by the tests themselves.
3. Inlining's cost at scale: on the 100k-definition program, where every function is small, cold production compile is 3.0× slower (770 against 260 ms) and its code 2.5× larger (12.5 against 5.0 MB). The limits (48 nodes, 1,024 per definition) are untuned guesses; a profile-guided choice (inline only what hot tests execute) would cut both.
4. Division by a variable is still `idiv`/`sdiv` with the two-branch zero and -1 guard on x86-64 (primes).
5. ARM64 moves a call's result from x0 to x9 before using it, and loads a multiply's constant into a register where `madd`/shifted forms would do; the ARM64 code is 1.5× the x86-64 code in bytes.

**Scale** (`bench/scale.c`, which includes `src/pure.c` with its own `main`; `bench/gen_scale.py` makes the program). The generated program has 100,000 functions in 10 layers, each calling two functions of the layer below, and 6,000 tests calling a random function of a random layer (mean trace 197 definitions): 6.4 MB of source. 200 single-definition edits follow, one at a time; three in four change a constant, one in four also retargets a callee.

```
python3 bench/gen_scale.py build/bench/scale.pure build/bench/scale.edits
gcc -O2 -w -o build/bench/scale bench/scale.c && build/bench/scale build/bench/scale.pure build/bench/scale.edits
```

Two runs of the same build varied by up to 1.7× (the sandbox is noisy); this is the faster one, with `PURE_CACHE=off`.

| phase | time |
|---|---:|
| read 6.4 MB file | 2.7 ms |
| parse + check + hash (BLAKE3), 106,000 definitions | 264 ms (2.5 µs/def; was 422 ms with eager Merkle hashing and a malloc per node) |
| cold compile, production / traced | 200 / 204 ms (1.9 µs/def; 8.0 / 8.9 MB of code) |
| warm compile from the in-process code cache, production / traced | 37 / 36 ms |
| run all 6,000 tests with traces, first time | 322 ms (54 µs/test) |
| rerun all 6,000 tests with traces / untraced production code | 244 / 53 ms |
| re-read the whole program into the live store, then relink from cache | 281 + 105 ms (was 473 + 69) |

Per edit (200 edits; mean 10.9 tests selected and 201 definitions re-hashed per edit):

| phase | median | mean | p90 | max |
|---|---:|---:|---:|---:|
| parse | 0.010 ms | 0.013 | 0.019 | 0.067 |
| put_def (callee, arity and recursion checks) | 0.023 ms | 0.043 | 0.108 | 0.265 |
| re-hash dependents (Merkle) | 0.025 ms | 0.238 | 0.819 | 3.11 |
| codegen + slot patch, both modes | 0.007 ms | 0.009 | 0.014 | 0.044 |
| select | 0.006 ms | 0.030 | 0.091 | 0.309 |
| run selected tests | 0.090 ms | 1.56 | 4.49 | 22.5 |
| **total** | **0.208 ms** | 1.90 | 5.37 | 25.8 |

Soundness: on every 10th edit all 6,000 tests were rerun; no test outside the selection changed (0 missed in 20 checks).

With production inlining (2026-12-13, same build run with `PURE_INLINE=1` and `=0`, `PURE_CACHE=off`): cold production compile 770 against 263 ms (12.5 against 5.0 MB of code; traced code is unchanged), all 6,000 tests on untraced production code 12.4 against 55.4 ms, relink from the cache 230 against 172 ms (keys walk the inlined call sites). Per edit, codegen + patch is 0.028 ms median (mean 0.034, max 0.13) against 0.009: the edited definition's production code now contains its inlined callees, and its callers' production keys are checked. Total per edit 0.26 against 0.23 ms median; 0 missed tests.

- **Compiling an edit is about 65 µs at the median at 100k definitions** (parse to slot patch); the median edit including its test runs is 0.21 ms, inside the 1 ms target. The tail is set by how many definitions and tests sit above the edited one: an edit to a leaf re-hashes up to a few thousand ancestors (3.1 ms) and reruns hundreds of tests (22 ms).
- **Tracing costs 4.6× the tests' own work** (244 ms traced against 53 ms untraced). The per-call byte store is cheap; the cost is per-test bookkeeping in `exec_traced`: recomputing the test's static closure (here up to 1,023 definitions), clearing and scanning it, `qsort` and fresh allocations. Caching each test's closure until an edit touches it would remove most of it.
- **Re-hashing dependents was the largest compile-side tail.** Merkle hashes of every transitive caller change on each edit (BLAKE3 since #4). Only shallow hashes drive selection and code keys, so Merkle hashes are now computed lazily, when the solver first names a definition; an edit only clears the cached hashes of callers that had one. `bench/scale.c` still re-hashes eagerly, to measure that cost.
- `put_def`'s recursion check clears a `nsym`-byte visited array for each callee: 2 × 106 KB per edit, most of its 23 µs median. An epoch-stamped visited array, as `closure()` already uses, would make it proportional to the reachable callees.
- Cold builds cost about 8 µs per definition end to end (parse, check, hash, both compiles), about 0.8 s for 100k definitions in one thread. Re-reading the whole file costs about 0.3 s, so the edit loop must keep the live store and apply edits rather than reload the file.

### Making proofs pay (`pure session` at 100k definitions)

Sandbox Xeon, `PURE_CACHE=off --no-check`, two runs each. Process start: loading the 106,000-definition file took 616–639 ms and now takes 268–315 ms (`pure run`), a warm `pure test` from the code pack 1.10–1.22 s and now 0.73–0.78 s wall. Where the time went (callgrind, 20,000 definitions): 35% malloc (one `calloc` per s-expression node and two per AST node), 23% BLAKE3, of which the eager Merkle pass was half. Parse trees are now bump-allocated and dropped per top-level form, AST nodes come from a slab (they are never freed), integers are parsed in place, and Merkle hashes are lazy, with a colour DFS at load for the recursion check that the Merkle pass used to do.

Proofs in the edit loop, on two programs from `bench/gen_scale.py` (the sum of rerun time and proof time over 200 edits):

| program | no proofs | `--prove-always` | cost model (default) |
|---|---:|---:|---:|
| default (3 in 4 edits change a constant, 1 in 4 retarget a call; tests take µs) | reruns 0.33 s | reruns 0.33 s + proofs 0.17 s (before this change: 85 s of proofs to save 0.36 ms) | reruns 0.31 s + proofs 7.7 ms (37 tried, 74 skipped) |
| `REFACTOR=0.3 HEAVY=0.05` (3 in 10 edits are behaviour-preserving rewrites; 1 in 20 tests loops 2,000 times) | reruns 1.02–1.05 s | reruns 0.52–0.61 s + proofs 0.14–0.16 s | reruns 0.50–0.51 s + proofs 0.04 s |

On the second program `--prove-always` tries 114 proofs: 39 prove equality, all by term rewriting (linear normal form, min/max, hash-consing), and 75 are refuted by random simulation; none reaches the SAT core, and the median proof is 0.45 ms. The cost model tries 65–66 of them (22–23 proved, 5 over their deadline) and skips 48–49 whose reruns were too cheap to be worth it, cutting reruns plus proofs to about 53% of running without proofs. With the full-rerun check on the first 60 edits, selection was sound on every edit in both modes. `bench/gen_scale.py OUT.pure OUT.edits 100000 6000 200 10 0.3 0.05` regenerates the second program.

### HTTP (`bench/http.sh`)

Keep-alive requests/s with `bench/http_load.c` (in-tree; no wrk or ab in the sandbox), 16 connections with one request in flight each, 5 s per row, server and load generator sharing the 4-vCPU sandbox Xeon (so these are floors, and the generator's 16 threads compete with the server). Ruby 3.3.6 without YJIT, Puma 8.2, the Rack app in `bench/hello.ru` (`[200, {...}, ["Hello, world!\n"]]`). Puma closes a keep-alive connection after 1,000 requests; the generator reconnects.

| server | route | req/s | p50 | p99 |
|---|---|---|---|---|
| `pure serve`, 1 worker | `/hello/world` (routing + `cat`) | 68,600 | 216 µs | 473 µs |
| `pure serve`, 1 worker | `/users/42` (parse + JSON) | 59,900 | 243 µs | 564 µs |
| `pure serve`, 2 workers | `/hello/world` | 173,300 | 82 µs | 256 µs |
| Puma, 1 process × 5 threads | `/` (constant body) | 8,500 | 1.7 ms | 4.0 ms |
| Puma, 2 workers × 5 threads | `/` | 16,600 | 0.76 ms | 3.0 ms |
| WEBrick | `/` | 352 | 44 ms | 52 ms |

One Pure worker doing real routing serves 8× single-process Puma's constant hello-world, and 10× with two of each. WEBrick's 44 ms is a delayed-ACK stall per request (it writes headers and body separately), not compute. Two runs agreed within 10% except Puma 1-process (8.5k–9.1k). Not yet measured: Puma under YJIT, Graviton, and a load generator on a separate machine.

## Next steps (the plan when this was handed off)

1. **Benchmarks and an edit-loop driver**:
   - *Session mode:* done (`pure session`, above). Still to do: multi-form edits applied atomically (so a signature change can update its callers in one step), deletions, re-proving the claims whose Merkle closure an edit touched, and a session that takes edits from stdin as a long-running agent server.
   - *Scale mode* and *speed*: done, in `bench/` (see Benchmarks above), and the codegen weaknesses they showed are fixed, including inlining (production code), loop strength reduction, unchecked reads in counted loops and constant division: Pure is within 1.1× of gcc -O2 on four of five kernels. Next: rerun on Graviton and the M2, then the remaining weaknesses listed there (vectorisation, tuning the inlining limits, variable division).
2. **Proof-driven early cutoff**: done, with a cost model and verdicts cached by the pair of Merkle hashes (see "Making proofs pay"). Next: run proofs in the background while the selected tests run, cancelling the reruns they make redundant (then a proof only has to beat the slowest test, not the sum); predict a proof's cost from the size of its new closure rather than the session median; and relational loop invariants, so refactorings of loops are proved by rewriting too.
3. **A persistent code cache on disk**: done (`src/pack.c`). Parsing is 2.3× faster (see "Making proofs pay"). Next: persist the parsed definition store too, so a warm start skips re-reading the source (still the dominant start-up cost, with BLAKE3 of every shallow hash its largest part), and compact the pack (it only grows).
4. **A minimal ELF writer**: done (`pure build`, `src/elf.c`), and the Mach-O counterpart with an ad-hoc code signature (`src/macho.c`). Still to do: running the ELF on real Graviton and the Mach-O on the M2.
5. **macOS support**: written and cross-compiled against the real Darwin headers (`make macos`): the `MAP_JIT` JIT, kqueue serving, `F_FULLFSYNC` durability, Mach-O builds. Needs one run of `tests/macos-smoke.sh` on the M2 (`docs/macos.md`).
6. **Data types beyond i64:**
   - arrays, bytes/strings, records and the per-call arena: done (`examples/data.pure`, `examples/records.pure`). Sum types: done (`examples/sums.pure`). Standard library: done (`lib/`, above). Next: richer loop invariants (element-wise templates such as "every element read so far satisfies P", relational ones between two loops for equivalence proofs, and caching inferred invariants by Merkle hash), so more `bounded-*` claims become full proofs, in-place update when an accumulator block is uniquely owned (to make array-building folds O(n));
   - the database as a persistent value (`Db -> Db` transactions), with per-test read sets as in the Python prototype and the Postgres experiments.
   - arrays, bytes/strings, records and the per-call arena: done (`examples/data.pure`, `examples/records.pure`). Sum types: done (`examples/sums.pure`). Next: a standard library of string and array functions written in Pure, richer loop invariants (element-wise templates such as "every element read so far satisfies P", relational ones between two loops for equivalence proofs, and caching inferred invariants by Merkle hash), so more `bounded-*` claims become full proofs, in-place update when an accumulator block is uniquely owned (to make array-building folds O(n));
   - the database as a persistent value (`Db -> Db` transactions): the in-memory core is done (`src/db.c`, `examples/db.pure`, design and measurements in `docs/db.md`): a `db` type, seven primitives, a persistent B+tree with path copying, commits out of the arena into a refcounted heap, read sets logged per test (`pure test --reads`), an SMT encoding for get/put/del/has, and `pure serve` committing a handler's database between requests. 1M keys: get 1.1 µs, put 3.6 µs in committed transactions, range scans 0.2–0.3 µs/key (`make db-check`). The append-only node log (`src/dbfile.c`: self-relative nodes read in place, hashed root records, recovery to the last complete commit), fixtures as data (`(fixture name "path")`) and read-set selection in `pure session` (a fixture edit reruns only the tests whose read sets contain a changed key; checked by the full rerun) are built (`examples/fixture.pure`, `make dbfile-check`). Backups (`src/backup.c`, `pure backup`, `docs/backup.md`): logical full and incremental backups taken from any commit (by number or by time) of a live `--db` directory or node log without blocking the server, hashed and chained frames, a content state sum checked on restore, restore by k-way merge and bottom-up bulk load; 1M keys: export 0.26 s, restore 0.6 s with fdatasync, against `pg_dump` 0.26 s and `pg_restore` 1.0 s (`make backup-check`); restore writes a new `--db` directory or a fixture. `pure serve --health PATH` answers a load balancer's check; `deploy/` has the systemd units. The production database (`src/dbstore.c`, `pure serve --db DIR --workers N`): one append-only file of hash-chained records (a logical write set per commit, the node tree per checkpoint), group commit, forward-replay recovery checked by 30 `kill -9` rounds, workers as processes over a shared heap with lock-free snapshot reads and serializable writes by rerunning under the commit lock; 42,800 durable writes/s with 1 worker and 266,000 reads/s with 4 over HTTP on the sandbox (`make dbstore-check`). Ordered primitives `db-next`, `db-prev`, `db-rank`, `db-nth`. Compaction copies the live tree in a forked child and swaps files under the lock (a generation per file, mapped at alternating reserved ranges in every worker). Next: background checkpoints, in-place update of nodes a transaction owns, and ordered queries in the proof fragment.
7. **An own solver** to drop the Z3 dependency: done for QF_BV, datatypes and arrays (see "The own solver"); every claim in the repository is answered without Z3, which remains the `auto` fallback and the `check` oracle. Next: whole-sort proofs (`is-sorted (insertion-sort a)` for 8 elements is still `unknown` in both solvers after 10 s; the SAT core makes only ~10k conflicts/s there); smaller models for loop bounds; recursive clause minimisation and inprocessing in the SAT core; making incremental solving pay (built, opt-in, not yet faster: see "The own solver"); and e-graph rewrites for equivalence proofs before any bit-blasting. Random simulation and canonical min/max are done.
8. **The web layer:** handlers as `(db, request, clock) -> (db', response)`. Integration and browser tests then become sequences of pure requests, selected by the same trace rule. Done for `request -> response`, now as a separate layer: the host (`pure serve`, `src/host.c`) and the web framework in Pure (`framework/http.pure`, `framework/examples/web.pure`; `docs/architecture.md`). Next: the `clock` argument (the `db` argument is done: `(def h ((d db) (req R)) S)`, see `docs/db.md`), percent-decoding and form parsing in Pure, chunked bodies, a sequence-of-requests test form, routes as a sum type (sums landed in #11), and the HTTP benchmark on Graviton. Outgoing calls: done as contracts and flow handlers (`docs/effects.md`), with non-blocking calls parked in the event loop, keep-alive pools, an in-tree TLS 1.3 client (`src/tls.c`, `src/crypto.c`) and SigV4/OAuth 2 signing in the runtime (`src/sign.c`, `src/client.c`); S3 and Gmail contract libraries (`lib/s3.pure`, `lib/gmail.pure`, `examples/receipts.pure`) and backups shipped to S3; next there: live probes, per-arm traces, durable flows and an outbox for flows that also write the database.

## Known limits and caveats

- **Content hashes are BLAKE3 truncated to 128 bits** (`hbytes`, in-tree in `src/blake3.c`): definition hashes, code-cache keys and proof keys. The old multiply-mix survives as `hfast`, only for the in-process symbol hash table, where a collision costs a probe and nothing is persisted.
- **No memory is reclaimed.** Code from replaced definitions leaks in the code region, and replaced AST nodes leak.
- **Fixed limits:** at most 6 parameters per function; ARM64 frames are capped at 4,095 bytes; symbol and trace tables are fixed at 1M entries.
- **Trace cost scales with a test's static closure,** not with the work it does: a test whose body could reach most of the program but executes little still pays for the whole closure. Fixing that needs the prologue to append to a list on first entry (codegen change).
- **The code pack only grows,** and concurrent processes that both add symbols keep only the first's symbol table (correct, fewer hits for the second).
- **Array-building folds are O(n²).** `(for ... acc (arr ...))` copies the accumulator on every step until in-place update of uniquely owned blocks lands.
- **`pure build` takes int arguments and prints an int result.** Functions inside may allocate: the ELF maps a 1 GB zero-fill arena segment after the control page at `ARENA`, and exhaustion kills the process with SIGTRAP.
- **Summaries are the unit of proof scaling, and they hide.** A function with a summary is opaque to every proof but its own summaries', so a claim that needs more of its behaviour must be a summary of it, or be stated about an unsummarised function (`app-profile-ignores-email` is about `profile`, which has no summary; `handle` reaches it through `run-pub`'s). A summary is a single-call postcondition: relational facts (two calls) cannot be summaries yet. Refutations through an opaque call are `unknown` unless the machine confirms the model, and a database parameter cannot be rebuilt from a model yet, so non-interference counterexamples are `unknown`, not `REFUTED`.
- **Per-element facts about loop results need induction.** A remainder is any function, so "no `<` survives `html`" holds only for inputs up to 8 bytes (`bounded-flat-html-no-angle`); invariants are still int-only.
- **Z3 is no longer needed by any claim in the repository**; it stays as the `auto` fallback for queries the own solver leaves `unknown` (some random nested-division claims it finds counterexamples to in 0.1–1.5 s) and as the `check` oracle.
- **ARM64 has only been tested under qemu,** not on real Graviton or M2 hardware; the macOS build has been compiled and linked (zig cc, real Darwin headers) but not run.
