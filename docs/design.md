# Pure native prototype: design, status and roadmap

This was the handoff README written when development moved into this repository. It describes the native prototype in `src/`, what it measures today, and the plan from that point. Read `docs/PROMPTS.md` first for the goals in Nat's own words; prompt 3 is the current brief.

Where things now live:

| Path | What it is |
|---|---|
| `docs/PROMPTS.md` | The user's prompts, verbatim |
| `src/*.c` | The native prototype in C: a unity build rooted at `src/pure.c` (see AGENTS.md for the per-file map) |
| `src/drivers.c` | Command-line drivers (`run`, `test`, `prove`, `disasm`, `build`), included by `pure.c` |
| `examples/basics.pure` | Example program with tests and proofs |
| `research/python-prototype/` | The earlier Python prototype and its experiments (selection versus ground truth, refactors, Z3 equivalence, Python tracing demo), plus `postgres/`, the Postgres hermeticity experiments |
| `research/reports/Precise test selection viability.md` | Report 1: literature, industry practice, the Crux test setup |
| `research/reports/Exact test selection system design.md` | Report 2: hermetic databases, exact tracing, Python prototype results |
| `research/notes/` | Sourced notes behind both reports |

## Build and run

```bash
make                                               # builds build/pure
build/pure test  examples/basics.pure                 # runs tests, records which definitions each executed
build/pure run   examples/basics.pure count-primes 200000
build/pure prove examples/basics.pure                 # needs `z3` on PATH (pip install z3-solver)
build/pure disasm examples/basics.pure send-points    # writes x86-64 and ARM64 code to /tmp/pure_*.bin
objdump -D -b binary -m i386:x86-64 /tmp/pure_x64.bin
aarch64-linux-gnu-objdump -D -b binary -m aarch64 /tmp/pure_a64.bin

# ARM64 under emulation (apt-get install qemu-user gcc-aarch64-linux-gnu)
make arm64 && qemu-aarch64 build/pure-a64 test examples/basics.pure

# Standalone static ARM64 Linux executable (no libc): runs FN on argv ints, prints the result
build/pure build examples/basics.pure count-primes -o build/count-primes
qemu-aarch64 build/count-primes 200000           # 17984; runs natively on Graviton
make blake3-check                                  # src/blake3.c against the official test vectors
```

On Linux the JIT maps code read-write-execute. On macOS (arm64 only) `install()` maps the code region with `MAP_JIT`, toggles `pthread_jit_write_protect_np` around each write and calls `sys_icache_invalidate`. macOS reserves the low 4 GB (`__PAGEZERO`), so there the slot and trace tables sit at `0x10_0000_0000` instead of `0x1000_0000`; ARM64 codegen materialises the address with `a_movimm`, so the same code works for both. The macOS path has been type-checked against stub Darwin declarations (`clang --target=aarch64-linux-gnu -D__APPLE__`) but not yet compiled with the real SDK or run on an M2.

### Native executables (`pure build`)

`src/elf.c` writes a static ARM64 Linux ELF with no libc, loader or section headers: a 64-byte ELF header, two program headers, then code. The code is FN's static call closure, compiled by the same `codegen()` as the JIT in production mode, so what tests ran is byte-for-byte what ships. Calls still go through the slot table: the second segment is a zero-fill RW mapping at `SLOTS_P`, and `_start` fills each used slot with an `adr`-computed address, so the file needs no relocations. `_start` parses argv as decimal i64s (missing ones are 0), calls FN, writes the result and a newline with `write`, and exits 0 via `exit`. The output is identical whether built on x86-64 or ARM64.

## The language (native prototype)

The surface syntax is an interchange format for agents. The canonical program is the store of definitions, keyed by hash.

```
(def f (a b) expr)        function on 64-bit integers; no recursion, so every call terminates
(test name expr)          closed expression; passes iff it evaluates to nonzero
(prove name (x y) expr)   claim: expr != 0 for ALL 64-bit values of x, y
expr: int | var | (if c t e) | (let x v body) | (and a b) | (or a b)
      (for i lo hi acc init body)          fold acc over i in [lo, hi)
      (while i lo hi acc init cond body)   same, stopping early once cond = 0
      (prim args) | (f args)
prims: + - * / % band bor bxor shl shr min max == != < <= > >= neg not
```

**Arithmetic follows the ARM64 hardware.** Arithmetic wraps at 64 bits; `x/0 = 0`, `x%0 = x`, `MIN/-1 = MIN`, and shift amounts are taken mod 64. This is the chosen target-specific design: ARM's `sdiv` and `msub` implement it with no branches, and SMT-LIB bit-vectors express it exactly, so proofs are about the real machine semantics. x86-64 emulates it with two branches around `idiv`.

## How the guarantees are bought

- **Exact test selection.** Calls are resolved statically by name, and there are no globals, I/O or load-time code. So a test's result is a function of the code of the definitions it executed. Traced builds add one byte store per function entry (`mov byte [TRACE+sym], 1`). A test is rerun iff a definition in its trace has a different shallow hash, or no longer exists. `stale()` and `run_test()` in `src/tests.c` implement this, with a reverse index from each definition to its tests (`rtest`).
- **One edit recompiles one function.** Every call goes through a slot table at a fixed address (`SLOTS_P`/`SLOTS_T`). Machine code therefore depends only on its own body, and the code cache key (`code_key`) is the shallow hash plus slot ids, target and mode. Relinking is one pointer store.
- **Proofs are cached by content.** Each definition is defined in a long-running Z3 process exactly once, under its Merkle hash (`smt_define`). Equivalence of two versions of a function is one query (`prove_equiv`). Loops with constant bounds of at most 64 iterations are unrolled; anything else reports "outside fragment".
- **Edits are atomic.** `put_def` checks callees exist, arity matches for the definition and its callers, and no recursion. A failing edit leaves the store untouched, so it is always well-formed.

## Code generation

`codegen()` in `src/codegen.c` runs two passes:

1. A counting pass that weights every slot use by loop depth.
2. A real pass that keeps the heaviest locals and temporaries in callee-saved registers (rbx and r12–r15 on x86-64; x19–x28 on ARM64), with the rest in stack slots.

Comparisons fuse into branches, `for` loops are rotated, and results stay in the accumulator register when the consumer is next. All of it is emitted straight to machine code: no assembler, linker or libc in the generated code.

## Measured so far

From the native prototype, on this session's Xeon VM unless noted:

- `basics.pure`: 7 of 7 tests pass on x86-64, and on ARM64 under qemu.
  - 19 definitions compile in 0.11 ms (1,195 bytes of x86-64 code; 1,764 bytes on ARM64).
  - `count-primes 200000` returns 17,984, correct, in 19.8 ms natively and 48.8 ms under qemu.
- Proofs:
  - `points-rewrite` proved in 0.7 ms.
  - `penalty-bounded` proved in 292 ms; it is the first query and includes Z3 warm-up.
  - `wrong-claim` (`x+1 > x`) refuted in 5 ms with the counterexample `x = 0x7fffffffffffffff`.

From the Python prototype (`research/python-prototype/`, report 2):

- Across 587 single edits, 300 multi-edit changes and a 400-edit chain, selection never missed an affected test.
- Memoised re-evaluation did 1.4% of a full run's work for logic edits.
- Normalised hashing plus Z3 cut needless reruns after behaviour-preserving refactors from 3.77 tests to 0.11.

- `pure build` (sandbox Xeon, gcc 13.2 aarch64 cross, qemu-aarch64 8.2):
  - `count-primes` builds to an **848-byte** executable (408 bytes of code in 2 functions, the rest headers, `_start`, argv parsing and printing) in 0.08–0.5 ms, and prints 17,984 for 200,000 under qemu.
  - The same algorithm in C: `aarch64-linux-gnu-gcc -O2 -static` (glibc, `printf`/`atol`) is 633,712 bytes (532,408 stripped); with `-nostdlib` and a hand-written `_start`, stripped, 1,056 bytes (468 of `.text`). gcc inlines both functions into 192 bytes of `main`, against Pure's 408.
  - Run time under qemu, mean of 5 (emulated, so only indicative): gcc -O2 no-libc 42 ms, gcc -O2 glibc 50 ms, Pure 74 ms. Pure's inner loop is the gap; benchmarks on real Graviton are still needed.
- BLAKE3 (`src/blake3.c`, portable scalar, -O2 on the Xeon): matches all 35 official test vectors (lengths 0 to 102,400, 131-byte extended output). It costs about 105 ns for 32 bytes, 330 ns for 100 bytes and 2.3 µs per KiB, against 15/55/500 ns for the old multiply-mix. A definition's hash input is usually under 200 bytes, so an edit pays well under 1 µs for its two hashes. NEON/AVX2 multi-chunk compression is not done; only inputs over 1 KiB would benefit.

## Next steps (the plan when this was handed off)

1. **Benchmarks and an edit-loop driver** (`src/drivers.c`):
   - *Session mode:* load a program, run all tests, then apply edits one at a time. For each edit, time parse → hash → codegen → slot patch → select → run, try an equivalence proof against the old version, and check soundness against a full rerun.
   - *Scale mode:* generate about 100k definitions and 6k tests; measure cold build, warm build from cache, single-edit latency (target well under 1 ms), and the cost of re-reading the whole source file.
   - *Speed:* the same kernels (nested arithmetic loops, primes, call-heavy chains, Collatz) in Pure, C at -O0 and -O2, Ruby 3.3 (also with `--yjit`), Python 3.13 and Node 22. Also code size against gcc's `.text`.
2. **Proof-driven early cutoff.** When an edited function is proved equal to its old version, rerun nothing. Each affected test's trace must then add the static closure of the new body; otherwise later edits to newly called functions would be missed. The rule is described above and not yet implemented.
3. **A persistent code cache on disk.** The pack file needs the symbol table persisted so slot ids stay stable across processes.
4. **A minimal ELF writer**: done (`pure build`, `src/elf.c`). Still to do: a Mach-O writer with an ad-hoc code signature for macOS executables, and running the ELF on real Graviton.
5. **macOS JIT support**: written (`MAP_JIT`, write-protect toggling, `sys_icache_invalidate`, high table addresses); needs a real build and test run on the M2.
6. **Data types beyond i64:**
   - records, arrays and strings, with per-request arena allocation (a request is a pure function, so it needs no GC);
   - the database as a persistent value (`Db -> Db` transactions), with per-test read sets as in the Python prototype and the Postgres experiments.
7. **An own solver** to drop the Z3 dependency: bit-blasting plus CDCL, with cheap normalisation and e-graph rewrites tried first.
8. **The web layer:** handlers as `(db, request, clock) -> (db', response)`. Integration and browser tests then become sequences of pure requests, selected by the same trace rule.

## Known limits and caveats

- **Content hashes are BLAKE3 truncated to 128 bits** (`hbytes`, in-tree in `src/blake3.c`): definition hashes, code-cache keys and proof keys. The old multiply-mix survives as `hfast`, only for the in-process symbol hash table, where a collision costs a probe and nothing is persisted.
- **No memory is reclaimed.** Code from replaced definitions leaks in the code region, and replaced AST nodes leak.
- **Fixed limits:** at most 6 parameters per function; ARM64 frames are capped at 4,095 bytes; symbol and trace tables are fixed at 1M entries.
- **Trace cost scales with symbols, not work.** `run_test` clears and scans the whole trace table per test, so a 100k-symbol program costs about 100 KB per test.
- **Z3 is an external dependency,** and its first query is slow (~290 ms).
- **ARM64 has only been tested under qemu,** not on real Graviton or M2 hardware.
