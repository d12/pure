# Pure

A language built for agents, not humans: designed from the ground up so that program behaviour can be proved, the exact set of tests affected by any change is known, and a one-line edit recompiles in well under a millisecond. It drops human ergonomics and portability to optimise for correctness, traceability, build time, speed and size on the machines it actually runs on (AArch64: Graviton4 in production, Apple M2 for development).

The current implementation is **kx**, a native prototype in C with x86-64 and ARM64 code generators, per-definition incremental compilation, exact test tracing and a Z3 proof bridge.

```bash
make check                                    # build, run tests and proofs (proofs need z3: pip install z3-solver)
build/kxc run examples/basics.kx count-primes 200000
```

- [`AGENTS.md`](AGENTS.md): how to work in this repository (goals, invariants, commands).
- [`docs/PROMPTS.md`](docs/PROMPTS.md): the project brief, verbatim.
- [`docs/design.md`](docs/design.md): the language, its guarantees, measurements and roadmap.
- [`research/`](research/): the reports, notes and Python prototype that led here.
