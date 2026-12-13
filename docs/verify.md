# Can we prove the C implementation has no memory bugs?

Nat asked (2026-12-13) whether Z3 or a similar tool could prove that the Pure implementation has no memory bugs, using an outside prover rather than Pure's own. Short answer: **yes for the parsers and other self-contained functions, one function at a time; no for the whole binary as it is built today.** This note records what was tried, what it costs and a plan. Nothing here runs in the build yet.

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

## Plan, if wanted

1. Move the parsers into small index-based functions in `src/`, and have `tests/verify/` harnesses include the real source (as `tests/fuzz.c` does), so the proof is about the code that ships. Today's harnesses prove a copy.
2. `make verify`: run CBMC with contracts on each harness, with SAT by default and `--z3` as a cross-check, and fail on any unproved check. Expect seconds per function.
3. Rule: a change to a verified function keeps its proof green. That fits traceability, because a proof depends on one function and its callees' contracts.
4. Grow the core in this order: untrusted-input parsers, `Buf` and the arenas' bump allocator, the solver's data structures, the reader.
