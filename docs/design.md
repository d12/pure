# Pure native prototype: design, status and roadmap

This was the handoff README written when development moved into this repository. It describes the native prototype in `src/`, what it measures today, and the plan from that point. Read `docs/PROMPTS.md` first for the goals in Nat's own words; prompt 3 is the current brief.

Where things now live:

| Path | What it is |
|---|---|
| `docs/PROMPTS.md` | The user's prompts, verbatim |
| `src/pure.c` | The native prototype in C: reader, content hashing, x86-64 and ARM64 code generators, code cache, test tracer, Z3 proof bridge |
| `src/drivers.c` | Command-line drivers (`run`, `test`, `prove`, `disasm`), included by `pure.c` |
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
```

On Linux the JIT maps code read-write-execute. Native macOS on the M2 Pro needs `MAP_JIT` plus `pthread_jit_write_protect_np` around writes; that is not done yet.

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

- **Exact test selection.** Calls are resolved statically by name, and there are no globals, I/O or load-time code. So a test's result is a function of the code of the definitions it executed. Traced builds add one byte store per function entry (`mov byte [TRACE+sym], 1`). A test is rerun iff a definition in its trace has a different shallow hash, or no longer exists. `stale()` and `run_test()` in `src/pure.c` implement this, with a reverse index from each definition to its tests (`rtest`).
- **One edit recompiles one function.** Every call goes through a slot table at a fixed address (`SLOTS_P`/`SLOTS_T`). Machine code therefore depends only on its own body, and the code cache key (`code_key`) is the shallow hash plus slot ids, target and mode. Relinking is one pointer store.
- **Proofs are cached by content.** Each definition is defined in a long-running Z3 process exactly once, under its Merkle hash (`smt_define`). Equivalence of two versions of a function is one query (`prove_equiv`). Loops with constant bounds of at most 64 iterations are unrolled; anything else reports "outside fragment".
- **Edits are atomic.** `put_def` checks callees exist, arity matches for the definition and its callers, and no recursion. A failing edit leaves the store untouched, so it is always well-formed.

## Code generation

`codegen()` in `src/pure.c` runs two passes:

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

## Next steps (the plan when this was handed off)

1. **Benchmarks and an edit-loop driver** (`src/drivers.c`):
   - *Session mode:* load a program, run all tests, then apply edits one at a time. For each edit, time parse → hash → codegen → slot patch → select → run, try an equivalence proof against the old version, and check soundness against a full rerun.
   - *Scale mode:* generate about 100k definitions and 6k tests; measure cold build, warm build from cache, single-edit latency (target well under 1 ms), and the cost of re-reading the whole source file.
   - *Speed:* the same kernels (nested arithmetic loops, primes, call-heavy chains, Collatz) in Pure, C at -O0 and -O2, Ruby 3.3 (also with `--yjit`), Python 3.13 and Node 22. Also code size against gcc's `.text`.
2. **Proof-driven early cutoff.** When an edited function is proved equal to its old version, rerun nothing. Each affected test's trace must then add the static closure of the new body; otherwise later edits to newly called functions would be missed. The rule is described above and not yet implemented.
3. **A persistent code cache on disk.** The pack file needs the symbol table persisted so slot ids stay stable across processes.
4. **A minimal ELF writer** (static, no libc) for Linux ARM64/Graviton, to measure binary size. A Mach-O writer with an ad-hoc signature is needed later for macOS.
5. **macOS JIT support** (`MAP_JIT`, write-protect toggling, `sys_icache_invalidate`).
6. **Data types beyond i64:**
   - records, arrays and strings, with per-request arena allocation (a request is a pure function, so it needs no GC);
   - the database as a persistent value (`Db -> Db` transactions), with per-test read sets as in the Python prototype and the Postgres experiments.
7. **An own solver** to drop the Z3 dependency: bit-blasting plus CDCL, with cheap normalisation and e-graph rewrites tried first.
8. **The web layer:** handlers as `(db, request, clock) -> (db', response)`. Integration and browser tests then become sequences of pure requests, selected by the same trace rule.

## Known limits and caveats

- **The hash is not cryptographic.** It is a 128-bit multiply-mix, so production should use BLAKE3 implemented in-tree.
- **No memory is reclaimed.** Code from replaced definitions leaks in the code region, and replaced AST nodes leak.
- **Fixed limits:** at most 6 parameters per function; ARM64 frames are capped at 4,095 bytes; symbol and trace tables are fixed at 1M entries.
- **Trace cost scales with symbols, not work.** `run_test` clears and scans the whole trace table per test, so a 100k-symbol program costs about 100 KB per test.
- **Z3 is an external dependency,** and its first query is slow (~290 ms).
- **ARM64 has only been tested under qemu,** not on real Graviton or M2 hardware.
