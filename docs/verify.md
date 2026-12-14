# Can we prove the C implementation has no memory bugs?

Nat asked (2026-12-13) whether Z3 or a similar tool could prove that the Pure implementation has no memory bugs, using an outside prover rather than Pure's own. Short answer: **yes for the parsers and other self-contained functions, one function at a time; no for the whole binary as it is built today.** This note records what was tried, what it costs and a plan. The first round proved copies of functions (`research/verify/`); the second round (below) proves the shipped code itself, with `make verify` (`tests/verify/`).

> **Update (framework split, `docs/architecture.md`):** the HTTP request parser (`process()` in the old `src/http.c`) and the C response writer whose header overflow the CBMC run found are gone. HTTP is parsed and rendered by `framework/http.pure`, in Pure, so that hostile input is now handled by total, bounds-checked code; `tests/verify/http_process.c` was removed with it. The host's remaining byte handling (`process()` and `apply_out` in `src/host.c`) only copies buffers and is a smaller target for a new harness.

## The tools

Z3 is a solver, not a C verifier: something has to turn C into formulas with a memory model first. The candidates:

| tool | how | proves "no memory errors"? | solver |
|---|---|---|---|
| **CBMC** (tried) | bounded model checking of C; unbounded with loop invariants and function contracts | yes: bounds, pointer validity, overflow, for all inputs (with contracts) or all inputs up to a size (without) | its own SAT backend, or Z3/CVC5 with `--z3`/`--smt2` |
| Frama-C WP + RTE (not tried) | deductive verification of ACSL-annotated C | yes, unbounded, every function needs a contract | Alt-Ergo, Z3, CVC5 via Why3 |
| Frama-C EVA (not tried) | abstract interpretation, no annotations | sound, but reports false alarms that someone has to rule out | none |
| ESBMC (not tried) | like CBMC, plus k-induction | bounded, sometimes unbounded | Z3 by default |
| KLEE (not tried) | symbolic execution | no: finds bugs, does not prove their absence | STP/Z3 |

CBMC is in Ubuntu (`apt-get install cbmc`, 5.95.1 here) and is the most practical starting point. It is a development-time dependency only, like Z3.

## What was tried (sandbox Xeon)

Harnesses are in `research/verify/`.

1. **Whole `process()` (the HTTP request-head parser, 30 lines), bounded.** `process-bmc.c` checks every buffer access and that every slice handed to `handle_one` lies inside the buffer. Even at 8-byte inputs CBMC used all memory and was killed, with both the SAT and Z3 backends. A bug in `Content-Length` needs about 22 bytes to express. Model checking a whole function with nested loops over a symbolic buffer does not scale. It has to be split into small functions, each with a contract.

2. **The `Content-Length` value parser, bounded** (`content-length-bmc.c`, inputs up to 12 bytes). On the code before PR #31 (`strtoll`), CBMC finds the out-of-bounds read that the fuzzer found (0.9 s SAT, 13.9 s Z3). On the fixed code it proves no out-of-bounds access for every input up to 12 bytes (1.7 s SAT, 5.1 s Z3).

3. **The same parser, unbounded** (`content-length-unbounded.c`). Each loop gets an invariant and a `decreases` clause, and `goto-instrument --apply-loop-contracts` turns it into a proof for every buffer size up to 1 GB. It took 2.1 s with SAT and 9.1 s with Z3. Written with pointers (`t < nl`), the same invariants did not go through: Z3 reported spurious failures and SAT hit the 250 s limit. Rewritten with indices (`a <= i && i <= b`), it proved on the first try. So code meant to be proved should index into buffers rather than walk them with pointers.

Z3 was 2-15x slower than CBMC's built-in SAT backend on every query here. Use Z3 as a cross-check (CBMC can run both), not as the default.

## What a proof can and cannot cover

- **Provable, function by function:** the code that reads untrusted bytes (HTTP head parsing, `dbs_txn_ok`, `bk_uv`/`bk_next`, the node-log root scan, the s-expression reader) and the self-contained data-structure code (`Buf`, the solver's clause arena and heap, BLAKE3). Each needs a contract: what it may read and write, its loop invariants, and what it guarantees to callers. Agents can write these. The cost is restructuring code into small, index-based functions.
- **Provable only after a design change:** the B+tree read in place from mmapped files. A tree whose hash checks is trusted by design (`docs/fuzz.md`), so a wrong child offset in it can make the walk read outside the mapping, and no tool can prove otherwise. A proof needs one of two things. Either a structural check when a tree is opened, which makes opening O(size) instead of O(1). Or bounds checks on every offset the walk reads, which costs a compare per node.
- **Out of reach of C-level tools:** the machine code the JIT emits. Its memory safety is a property of `codegen.c`'s output, not of C. The fitting approach is translation validation with Pure's own SMT encoding, which is already partly done by replaying every counterexample on the compiled code. Shared memory across forked workers, `siglongjmp` out of a trapped handler, and code at fixed addresses can also only be modelled by hand, which is the trust we wanted to avoid.

So "no memory bugs in Pure" can become "no memory bugs in a growing verified core, plus a short list of trusted pieces." The verified core would start with every byte that comes from outside. The trusted pieces would be the JIT output, trees read in place, the process and signal plumbing, and libc. That is the realistic version of the goal, and the same shape as other verified systems.

## Second round: proofs about the code that ships (`tests/verify/`, `make verify`)

The first round proved copies. A copy can drift from `src/`, and a proof of a copy says nothing about the binary. So the second round checks `src/pure.c` itself:

- Each harness `#include`s the whole unity build, unchanged (`main` renamed). `goto-cc` parses all of it in 1.8 s, GCC extensions included.
- `goto-instrument --drop-unused-functions` keeps only what the harness reaches. `--replace-calls f:g` cuts at a boundary: `g` either checks what `f` receives (an assertion) or stands for `f` under a stated assumption.
- `tests/verify/libc.c` holds reference models of the libc calls that CBMC does not model (`memmem`, `memchr`, and `strtoll` with glibc's skip-whitespace behaviour). These models are trusted, like libc itself.
- `make verify` runs every harness that finishes (today only `db_keys.c`) and fails on any unproved check. Harnesses build with `-DPURE_NO_SIMD`, which drops BLAKE3's 4-lane path (CBMC has no `__builtin_shufflevector`); the scalar path computes the same hash, checked by `make blake3-check` both ways. Set `CBMC_SOLVER=--z3` to run the same proofs on Z3.

Every run is CBMC 5.95.1 with `--bounds-check --pointer-check --pointer-overflow-check --unwinding-assertions` on the sandbox Xeon (4 cores, 15 GB). Memory was capped at 12 GB per run.

| harness | code | bound | result |
|---|---|---|---|
| `db_keys.c` | `kcmp`, `slice`, `succ_of`, `key_copy` (src/db.c): the key compare and search word that every tree operation uses, plus read-set merging | every pair of keys up to 12 bytes, any contents, any shared-prefix length | **proved**: 229 checks plus antisymmetry of `kcmp`, in 7 s (SAT), 12 s (Z3) |
| `http_process.c` (removed) | the whole `process()` (src/http.c): every buffer access, and every slice handed to `handle_one` lies inside the received bytes | every input up to HN bytes, plus 1-4 bytes of unconstrained slack | before PR #31's `Content-Length` rewrite: **proved** for HN = 10 in 55 s (Z3; it did not check the slices). After it, with the slice checks: **no result**. The SAT backend runs out of memory even at HN = 6 (66 s). With Z3, CBMC writes an SMT2 file of over 3M lines that Z3 rejects as malformed (403 s), with or without the slice checks. The new parser's loops made a whole-function proof too big again. Kept as a benchmark, not in `make verify`. |
| `db_leaf.c` | one tree operation (put, del, find, seek, next, prev, rank, nth) on a leaf built by `dn_new`, with `DB_B` = 4 so that five keys split | leaves of up to 4 keys, keys up to 3 bytes | **does not finish.** One `db_find` on a 2-key leaf with fixed key lengths is 2.3M variables and 30M clauses. With symbolic key lengths it runs out of memory in post-processing, on either backend. Kept as the benchmark for the fixes below. |

### A real bug: stack overflow in the response writer

Writing the harness for `handle_one`'s response side turned up a stack buffer overflow. `handle_one` copied response headers into `char h[4096]` and checked only `n < 3000` before each one. A header can add its field name, up to 1000 value bytes and 4 more bytes. So a response record with three bytes fields whose names are 362 to 495 characters, each holding a value of 1000 bytes or more, writes past `h`. A field name longer than what is left of `h` also made `snprintf`'s return value carry `n` past the end. The field names come from the program and the lengths from the handler's data. ASan confirms it: `stack-buffer-overflow ... WRITE of size 1 ... handle_one src/http.c` with 400-character names. The fix drops a header that does not fit in what is left of `h`, and ASan is clean on the same input. The CBMC harness for this path (field names up to 120 bytes, values up to 1100 bytes) ran out of memory: 1000-iteration copy loops are beyond bounded model checking. The fuzzer did not find the bug either, because it drives a fixed handler. Reading the code closely enough to write a harness for it is what found the bug.

### Why the tree does not go through, and what would fix it

CBMC models a pointer as an object plus an offset. Pure's database code passes pointers around as `i64` and stores children and key offsets as numbers read from memory (`DK`, `DV`: self-relative). Each `(DN *)integer` that CBMC cannot trace to one object becomes a case split over every object that could be there. Node sizes also depend on key lengths, so they are symbolic. Giving each node its own object (`--replace-calls db_alloc:harness_alloc`) did not help, and neither did Z3. The integer-pointer representation is a deliberate design choice: it lets a tree mean the same thing wherever it is mapped. That makes it the hard case for every C verifier that tracks objects. Three ways forward:

1. **A checked offset on every access (recommended).** Have `DK`/`DV`/`DS` go through one inline accessor that checks the offset against `x->size` (and, for a child, against the mapping it lives in), and traps if the check fails. Memory safety then follows from each function alone, with no tree invariant, and that is exactly what CBMC proves easily, as `db_keys.c` shows. It also closes the hole the first round found in trees read in place from mmapped files, because a corrupt child offset traps instead of reading wild memory. The cost is a compare and a branch per node visited. That has to be measured on `make db-check` (1M keys) before it lands.
2. **Contracts with a node predicate.** State "x is a well-formed node of size `x->size` whose children are well-formed" as a CBMC or Frama-C WP predicate, and prove each operation preserves it. This is sound and leaves no runtime cost. Recursive predicates over self-relative pointers are research-grade work for these tools, though, and the effort is in weeks.
3. **Keep the tree trusted** and rely on `make db-check`, `make fuzz` and ASan. That is today's position.

### Tooling notes

- **Frama-C** (25.0 from Ubuntu) cannot parse the unity build. Its libc has no `epoll`, the glibc 2.39 headers use `_Float32`, and it rejects the GCC `vector_size` types in `blake3.c` outright. It could only check modules extracted from the build, that is, copies. A newer Frama-C might do better, but the vector types would still need a fallback path.
- **ESBMC** (k-induction, Z3 by default) could not be installed: it is not packaged for Ubuntu, and the sandbox proxy blocks GitHub release downloads.
- **Z3 under CBMC** is slower than CBMC's own SAT solver wherever both finish, as in the first round. On the current `process()`, CBMC 5.95's 3M-line SMT2 output is malformed: Z3 rejects it with `unknown constant ...`. That is a CBMC bug, not a property of the code.
- **Bounded only.** Everything in this round holds for inputs up to the stated size. Turning a bounded proof into one for every size takes loop contracts, as the first round's `content-length-unbounded.c` did for one parser.

### Plan and cost to cover the rest

Sizes are of `src/` today (422 KB in total). Agent time is for an agent writing harnesses, contracts and index-based rewrites. Proof time is CPU time per `make verify` run.

| step | code | what it takes | agent time | proof time |
|---|---|---|---|---|
| 1 | untrusted-input parsers: `process`, the request half of `handle_one`, `dbs_txn_ok`, recovery scans, `bk_uv`/`bk_next`, the reader | split into small index-based functions, one contract each (round 1 shows a parser proves unbounded in about 2 s once written this way) | 2-3 days | under 1 min |
| 2 | `Buf`/`cbuf`, the arena bump allocator, the db heap's size classes, the response writer | contracts on each allocator; the callers rely on them | 1-2 days | under 1 min |
| 3 | the database tree (`db.c`, `dbfile.c`, 39 KB) | option 1 above: checked accessors, measured on `make db-check`, then per-function proofs | 3-5 days | minutes |
| 4 | the solver and SMT bridge (`solver.c`, `smt.c`, `theory.c`, 137 KB): clause arena, watch lists, term tables | contracts on the data structures; the algorithms stay unverified | 1-2 weeks | minutes |
| 5 | codegen and the code buffer (`codegen.c`, `elf.c`, 65 KB) | bounds on `cb[]`, the emit buffer, are provable in C; the safety of the emitted code is not (see below) | 3-5 days | minutes |
| trusted | JIT output, `siglongjmp` out of trapped handlers, `fork` and shared heaps, `MAP_FIXED` arenas, libc | not provable with C-level tools: translation validation of codegen with Pure's own SMT encoding is the fitting method | — | — |

That comes to about 4-6 weeks of agent time for steps 1-5. The result would be "no memory errors in everything but a named trusted base", proved for all input sizes where loop contracts are written, and for bounded sizes elsewhere. A whole-binary proof is not on offer from any tool tried here.

## Plan from the first round

Steps 1 and 2 have started: `tests/verify/` and `make verify` above.


1. Move the parsers into small index-based functions in `src/`, and have `tests/verify/` harnesses include the real source (as `tests/fuzz.c` does), so the proof is about the code that ships. Today's harnesses prove a copy.
2. `make verify`: run CBMC with contracts on each harness, with SAT by default and `--z3` as a cross-check, and fail on any unproved check. Expect seconds per function.
3. Rule: a change to a verified function keeps its proof green. That fits traceability, because a proof depends on one function and its callees' contracts.
4. Grow the core in this order: untrusted-input parsers, `Buf` and the arenas' bump allocator, the solver's data structures, the reader.
