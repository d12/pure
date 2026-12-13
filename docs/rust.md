# Should Pure's implementation move from C to Rust?

Nat asked (2026-12-13) whether there is a real case for Rust over C, given the reading of Rust as "memory-safe C with the same performance". This note is the answer. Nothing was migrated.

**Recommendation: stay on C.** Rust would not move any of the three priorities (performance, correctness/provability, hermeticity) forward enough to pay for a rewrite of ~372 KB of dense C, and it costs measurably on speed in hot loops (unless the code opts out of safety) and on build time. The memory-safety benefit is real but lands on a small, nameable surface, which cheaper tools cover. Revisit if the evidence below changes (see "What would change this").

## What was measured

Sandbox: 4-core Intel Xeon (KVM), x86-64 Linux; gcc 13.3, clang 18, rustc 1.97. Scripts were throwaway and are not in the repository.

**1. A faithful port of the hottest code we own: the CDCL core of `src/solver.c`** (two watched literals, 1UIP learning with minimisation, VSIDS heap, Luby restarts, LBD reduction; lines 466-598). The C side is the real code extracted verbatim with a DIMACS reader; the Rust side is a line-for-line port using `Vec`s and indices, `panic=abort`, `codegen-units=1`. Every instance gives **identical conflict counts** in all three builds, so they do the same search. Eight random 3-SAT instances, 250 variables, clause ratio 4.26 (5 SAT, 3 UNSAT):

| build | total time (8 instances) | vs gcc C |
|---|---|---|
| C, gcc -O2 (what `make` builds) | 20.2 s | 1.00 |
| Rust, safe (bounds-checked indexing) | 21.1 s | 1.04 |
| Rust, `get_unchecked` everywhere (unsafe) | 18.9 s | 0.94 |

Same back end, 7 instances (r250_4 left out): **clang -O2 C 11.56 s, safe Rust 12.73 s (+10%), unchecked Rust 11.63 s (+0.6%)**. So "same performance as C" holds only once bounds checks are removed with `unsafe`; idiomatic safe Rust pays about 10% in a pointer-chasing inner loop. The gap between gcc and clang C (~6%) is larger than anything Rust gives back.

**2. Build time** (what agents feel when iterating on the compiler, not the <1 ms per-edit target, which is about compiling Pure programs and is unaffected by the host language):

| | C (gcc) | Rust (cargo) |
|---|---|---|
| the ~11 KB SAT core, optimised | 0.19 s | 0.56 s (2.9x) |
| same, unoptimised | 0.056 s | 0.35 s clean, 0.14 s incremental |
| whole `src/` unity build today, -O2 / -O0 | 4.6 s / 0.83 s | not measured; ~3x the C figure if the ratio holds |

**3. Binary size.** The SAT core stripped: 18.6 KB in C, 406 KB in Rust (std's formatting, panics and allocator). The whole `build/pure` is 335 KB today. `no_std` would close most of that gap but gives up `Vec` and friends, which is most of what safe Rust offers. Executables written by `pure build` are unaffected: they hold only Pure-generated code.

**4. Memory bugs that actually happened.** Every bug fix recorded in the 29 commits so far is a logic or semantic error that Rust would not have caught:

- x86-64 `+ - band bor bxor` with a constant outside int32 wrote to the wrong register (#14);
- the SMT emitter dropped a space in `(ite (=` / `(if c ...)` (#14, #17);
- the heap allocator gave 4 KB and 8 KB blocks the same size class 256 (#24), inside allocator code that would be `unsafe` in Rust anyway;
- the inliner left stale production keys when a callee's inlinability changed (#28);
- the SMT encoding of zero-argument calls (#21).

A one-off ASan + UBSan build (`gcc -O1 -fsanitize=address,undefined`) ran the tests of 11 examples (basics, records, sums, csv, data, db, web, effects, inline, fixture, objstore) and `prove` on basics: **no memory errors**. UBSan's only reports are `memcpy(dst, NULL, 0)` at `ast.c:212`, `base.c:12`, `codegen.c:714`, `blake3.c:36` (undefined by the letter of C, harmless in practice, trivially fixable). Caveat: ASan does not see inside our own mmapped arenas, B+tree pages and code region, and neither would Rust's borrow checker.

## Where Rust would help

- **Hostile input.** Three places parse bytes we do not control: the HTTP request parser (then `process` in `src/http.c`, ~25 lines; since the framework split it is Pure, `framework/http.pure`, `docs/architecture.md`), log and record recovery after a crash (`src/dbfile.c`, `src/dbstore.c`), and backup restore (`src/backup.c`). A bounds-checked slice parser makes an out-of-bounds read impossible rather than tested-against. This is the strongest argument for Rust and it covers well under 10% of the code.
- **Exhaustive `match` over AST/term kinds.** Adding a node kind and forgetting a case in one of the many switches (types, codegen, SMT, solver rewrites) becomes a compile error. `gcc -Wswitch-enum` on the enum switches gets part of this in C.
- **Refactors by agents at scale.** Ownership makes certain lifetime mistakes (a pointer into a `realloc`ed buffer, like the solver's `sv_wl` watch lists or the clause arena) impossible. These have not occurred yet, but they are the classic C failure for a growing codebase.

## Where Rust costs or does not help

- **Correctness of Pure programs comes from the SMT encoding matching the generated machine code.** That is a semantic property of our compiler. Rust's type system says nothing about it: the bugs that would break provability are exactly the ones in the list above.
- **The core of the runtime is inherently `unsafe`.** About 36% of `src/` by size (runtime, code pack, B+tree with self-relative pointers mmapped in place, node log, dbstore's shared heap across forked workers, backup, the HTTP server's arena writes) is raw memory at fixed or file-backed addresses. Writing machine code into a `MAP_JIT` region, slot tables at fixed addresses, and `siglongjmp` out of a trapped JIT'd handler (`src/http.c:169`) are all `unsafe` in Rust; `longjmp` across Rust frames is undefined behaviour unless every frame skipped is destructor-free, which is easy to break silently. In those files Rust would add ceremony without adding guarantees.
- **Performance.** Safe Rust is ~10% slower in the solver's hottest loop on the same back end; matching C needs `unsafe` indexing, which gives back the safety.
- **Build time and size.** ~3x slower compiles and a ~400 KB std floor, against priorities 3 and 5.
- **Dependencies and hermeticity.** C here needs only gcc and libc. Rust needs rustup/cargo, and idiomatic Rust pulls crates (`libc` for `mmap`, `epoll`, `MAP_JIT`); avoiding them means hand-writing the same `extern "C"` declarations C gets from its headers. Both toolchains support all three targets (aarch64 Linux, aarch64 macOS, x86-64 Linux are Rust tier 1), so this is a wash on reach, a small loss on simplicity.
- **Unity build and `PURE_BUILD_ID`.** The code cache is keyed by a checksum of `src/*.c`; a mixed build needs a second toolchain in the Makefile and the key extended to `.rs` files. Not hard, but a partial port carries the full toolchain cost for a fraction of the benefit.

## The partial options

- **Solver only:** no. Its input comes from our own SMT emitter, not from users, it is the most performance-sensitive code we own, and it has had no memory bugs; the measured cost is ~10% safe or no safety gain unsafe.
- **HTTP parsing only:** the one place the trade looks reasonable in isolation, but it is ~25 lines. A fuzzer under ASan gives most of the assurance without a second toolchain in the build.

## What to do instead (cheap, in C)

Done in PR #31; see `docs/fuzz.md` (the HTTP fuzzer found an out-of-bounds read in `Content-Length` parsing within 20 s).

1. A `make asan` target (the one-line gcc command above) for agents to run on the tests they touch when changing parsers, recovery, the allocator or the arenas.
2. Fuzz the three hostile-input parsers under ASan: HTTP requests, torn/corrupt node logs and dbstore files (`dbfile-check` and `dbstore-check` already generate thousands of damaged files; running them under ASan is a small step), backup streams.
3. Fix the four `memcpy(dst, NULL, 0)` sites so UBSan runs clean, and build with `-Wswitch-enum` to get the exhaustiveness check where enums are switched on.

## What would change this

- A memory-safety bug (use after free, out-of-bounds) found in the solver, SMT, types or codegen code, i.e. the safe-Rust-friendly 64% of `src/`, or recurring ones anywhere.
- The server growing into a general web framework parsing much more untrusted input (cookies, multipart, JSON, TLS). That surface could then go in a safe-Rust (or Pure) module behind a C ABI.
- The long-term option worth more than either: once Pure can express it, writing parsers in Pure itself, where totality and the proof machinery apply directly.
