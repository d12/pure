# AGENTS.md

Instructions for AI agents developing Pure. Agents write essentially all of the code here, so this file, `docs/PROMPTS.md` and `docs/design.md` are the onboarding.

## Start here (planning a change)

1. Read `docs/language.md` (19 KB): syntax, semantics that bite, tests/claims/summaries, the library card, commands; for servers and tables also `docs/lang-server.md` (8 KB). Every snippet is checked in `examples/language.pure`.
2. Plan with `build/pure map` instead of reading whole files (apps are 90-130 KB):
   ```
   build/pure map APP.pure                  # one line per definition: file:line, signature, users, header comment
   build/pure map APP.pure NAME...          # source, every use (file:line), tests and claims reaching it, commands to run exactly those
   build/pure map APP.pure REC.FIELD        # every read and with-write of one record field; a record lists its (new R ...) sites
   build/pure map APP.pure '"WORD'          # every string literal holding WORD: key tables, action words, labels
   ```
   Each app has a `NOTES.md` beside it (`examples/app/NOTES.md`, `apps/excalidraw/NOTES.md`): how it is wired and the recipe for each common change (an endpoint, a table, a live channel, a shortcut, a menu item, a setting). Read it before planning a change to that app; `pure map` prints its path.
3. Verify narrowly: a file's `; load:` line loads automatically, so `build/pure test APP.pure` is a whole command; `PURE_TEST_ONLY=a-,b` / `PURE_PROVE_ONLY=...` (comma-separated name prefixes) narrow tests and claims.

## Current phase: rapid development

These rules come from Nat and override anything below that conflicts with them, until Nat says the phase is over.

- **CI: one workflow (Nat, 2026-12-14).** d12/pure is public, so Actions minutes are free. `.github/workflows/ci.yml` runs Pure's tests and the example apps' suites (`make app-feed`; Pure Draw's tests, claims and browser checks; the core and Draw jobs through `tools/verify.py`, so only what a change reaches runs) on every pull request and push to main, with the compiler and AWS-LC cached (`.github/actions/compiler`) and the warm result cache (`ci/github`, `docs/ci-cache.md`). Keep the app jobs at a few seconds of work warm. Do not add other automatic workflows unless Nat asks.
- **Minimal testing.** Do not write or run tests during development, except to validate behaviour relevant to what you just wrote. Never run the full suite (`make check`, `make test` or `make prove` across all examples); run only the specific test or proof that covers your change.
- **Open a PR for all work and merge it immediately.** Resolve merge conflicts if they arise. Never ask Nat for permission to merge.

## What we are building

A programming language, toolchain and eventually a web framework (the long-term target is replacing Rails), designed from the ground up for agents rather than humans. Read `docs/PROMPTS.md` before doing anything substantial; prompt 3 is the current brief. The current implementation is the native prototype in `src/` (the `pure` binary; source files use `.pure`). It is described in `docs/design.md`.

**Two layers (Nat):** the language (`src/`, `lib/`) provides the base functionality, and the web framework (`framework/`) is a separate layer built on it. The core never speaks HTTP for serving: no request line, header, status code or route in `src/host.c`. Web features go in `framework/` as Pure, or need a generic host hook named in `docs/architecture.md`. See that file for the line and its one exception (the outgoing transport for contracts).

Optimise, in this order of concern:

1. **Correctness.** Program behaviour should be provable, fast enough to run many proofs in CI and during development.
2. **Traceability.** For any change, compute the exact set of tests (proofs, unit, integration, later browser tests) whose result could have changed, and run only those. Selection must be sound: never miss an affected test.
3. **Compile/build time.** A one-line change should rebuild only what it touches. Over 1 s for a small edit is a failure; the target is well under 1 ms per edit.
4. **Execution speed.** Ruby is the hard upper bound; aim for close to C/Rust.
5. **Build and memory size.** Small on disk and in memory.

Two conventional concessions are deliberately dropped:

- **Human ergonomics (Nat, 2026-12-14: a standing rule).** Pure is written by agents, not humans. Never spend effort on human writability or readability: no sugar, alternative spellings, convenience syntax, or tutorials for people. One spelling per construct. PR 258 added sugar and a tutorial, slowed loading (8% CPU, 3.7 MB at 100k definitions) and was reverted. Error messages that name the likely fix (`src/hints.c`) stay: they cut an agent's retry loop. If a request reads as human ergonomics, say why and ask Nat.
- **Portability.** Target only these machines, and hyper-optimise for them:
  - Production: AWS Graviton4 (Neoverse V2, Armv9.0-A), AArch64 Linux.
  - Developer: Apple M2 Pro, arm64-apple-darwin.
  - Agent sandbox: x86-64 Linux (Intel Xeon, KVM). x86-64 exists for development and testing here; ARM64 is the real target.

Avoid dependencies. Code is cheap, so implement things in-tree (hashing, solver, binary writers, eventually the database). The one deliberate exception is cryptography and TLS (Nat, 2026-12-14): unreviewed home-made crypto is the larger risk, so they come from AWS-LC behind a contract-checked boundary (`docs/foreign.md`); keep other code off that boundary. Z3 is a temporary external dependency: every claim in the repository is answered by the own solver (`src/solver.c`, `src/theory.c`); Z3 remains the fallback for queries the own solver leaves `unknown` and the `PURE_SOLVER=check` oracle. Nothing in prior literature is assumed true: question it and test it with experiments.

## Repository map (short; the full map with every file and command is `docs/repo-map.md`)

| Path | Contents |
|---|---|
| `src/` | The compiler/runtime in C, one unity build (`src/pure.c` includes the rest). Load and names: `base.c`, `ast.c`, `store.c`, `generic.c`, `table.c`; types `types.c`; codegen `codegen.c` (x86-64, ARM64), `wasm.c`; tests and selection `tests.c`, `session.c`, `watch.c`; proofs `smt.c`, `solver.c`, `theory.c`; database `db.c`, `dbfile.c`, `dbstore.c`, `dbnet.c`, `backup.c`, `migrate.c`, `query.c`; host `host.c` (+ `hostops.c`, `hostlog.c`, `live.c`, `reload.c`, `limit.c`, `memo.c`, `blob.c`, `client.c`), programs `cli.c`; crypto `foreign.c` (AWS-LC), `crypto.c`, `tls.c`; tools `fmt.c`, `lsp.c`, `debug.c`, `dap.c`, `map.c`; CLI `drivers.c`. |
| `lib/` | Standard library in Pure (`bytes`, `text`, `json`, `list`, `sort`, `map`, `time`, `table`, `jobs`, ...). Prefixed names (`bytes.cat`). |
| `framework/` | The web framework in Pure, above the language: `http`, `html`, `session`, `live`, `route`, `view`, `form`, `ui` (+ `ui*.js`, front ends compiled to Wasm), `auth`, `storage`, ... (`docs/architecture.md`). |
| `examples/` | Programs with tests and claims; `examples/app/feed.pure` is the dogfood web app (`NOTES.md` beside it). |
| `apps/` | `excalidraw/` (Pure Draw, `NOTES.md`), `crux/` (Crux port). |
| `docs/` | One file per subsystem: `language.md` (start), `design.md` (reference, measurements), `architecture.md` (language/framework line), `tables.md`, `web.md`, `live.md`, `frontend-wasm.md`, `agent-loop.md`, `tooling.md`, `PROMPTS.md` (Nat's briefs), `repo-map.md` (everything else). |
| `evals/` | Agent evals: Pure vs Rust vs Python building the same specified apps. "Run the Pure evals" = follow `.claude/skills/pure-evals/SKILL.md`. |
| `tests/`, `tools/`, `bench/`, `ci/`, `deploy/` | Check harnesses and browser scripts, generators and `verify.py`, benchmarks, CI cache, deployment. |

## Commands

```bash
make warm                  # a fresh container (cloud sessions run it at start: .claude/settings.json): compiler, AWS-LC and main's results from CI, then make
make                       # build/pure (first build fetches AWS-LC: needs cmake); verify.py and replay.py rebuild a stale one
python3 tools/verify.py    # after an edit: only the tests, claims and browser checks it can affect; JSON summary
build/pure map FILE [NAME...] ; build/pure fmt --parens FILE
PURE_TEST_ONLY=a-,b build/pure test FILE ; PURE_PROVE_ONLY=... build/pure prove FILE   # name prefixes
make app-feed ; make app-draw   # one app's suite (what CI runs)
make proof-budget               # after prover or json/bytes/http changes (~20 s)
```

Claims named `wrong-*` must be refuted; every other claim must be proved. Never run `make check`/`make test`/`make prove` during rapid development. Every other check (db, crypto, Wasm, ARM64, macOS, fuzz, chaos, CBMC) and sandbox setup (`pip install z3-solver`, qemu, zig): `docs/repo-map.md`.

## Invariants that must hold

The guarantees depend on these. A change that weakens one must say so explicitly, in the PR and in `docs/design.md`.

- **Tests are pure functions of the code they execute.** No globals, I/O, load-time code or dynamic dispatch. Calls resolve statically by name. Anything that breaks this breaks exact test selection.
- **Every program terminates.** No recursion; loops have explicit bounds.
- **Total, hardware-defined semantics.** Arithmetic is ARM64's: wrapping 64-bit, `x/0 = 0`, `x%0 = x`, `MIN/-1 = MIN`, shift amounts mod 64. Every primitive is defined on every input, and the SMT encoding must match the generated machine code exactly.
- **Codegen of a definition depends only on its own body**, except that production code inlines small callees: then it depends on its body and the inlined bodies, all named in its `code_key`, and an edit marks the inlining callers for rebuild (`reinline`/`prod_sync`, see `docs/design.md`, Inlining). Traced code (what tests run) never inlines. Calls go through the slot table, so an edit recompiles one definition in the edit loop and relinking is one pointer store.
- **Content addressing.** Definitions are identified by Merkle hash; code and proofs are cached under it.
- **Edits are atomic.** A rejected edit leaves the definition store untouched and well-formed.
- **Selection is sound.** Any optimisation to test selection (e.g. proof-driven early cutoff) must be checked against a full rerun before it is trusted.

## Working rules

- **Measure, don't assert.** Claims about speed, size or compile time come with numbers, the command that produced them, and the machine (sandbox Xeon, qemu ARM64, M2, Graviton). Benchmarks compare against C (-O0/-O2), Ruby (with and without YJIT), Python and Node where relevant.
- **Test both back ends.** A codegen change should be checked on the tests it affects, on x86-64 and, when the toolchain is available, on ARM64 under qemu.
- **No temporary regressions in the README (Nat, 2026-12-14).** A regression is a bug to fix, not a limitation: never note one in `README.md` (or its Limits). Fix it, or track it in the thread and `docs/` working notes.
- **Keep docs current.** When a roadmap item lands or a measurement changes, update `docs/design.md` in the same change. When Nat gives a new brief, append it verbatim to `docs/PROMPTS.md`.
- **Add an example for each new feature,** with tests and, where the feature is in the provable fragment, proofs. Put deliberately false claims under a `wrong-` name.
- **Code style:** the C is dense and comment-light by design; match the existing style. Comments explain why something guarantees a property, not what the line does.
- **Git:** small, focused commits. Do not commit build output, `__pycache__`, or binaries.
