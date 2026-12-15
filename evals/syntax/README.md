# Syntax experiments: does the surface syntax move agent wall time?

Nat asked (2026-12-15) for syntax changes aimed at wall time: denser syntax (fewer output tokens), less error-prone
syntax (fewer iterations), more familiar syntax (innate model ability), and a syntax as close to C or Rust as possible.
This directory holds the variants and results. It reuses the paren-slip harness (`evals/parens/run.py`, the `write/` probe:
8 new functions from a spec, graded per commit by sealed hidden tests).

## Variants

| Name | Compiler | Page the agent reads first |
|---|---|---|
| base | `main` (`c4564bf`..`261b2b6`) | `docs/language.md` as on main (21.6 KB) |
| dense | `dense.diff`: `(+ a b c)` and n-ary `* min max band bor bxor`; `(cat a b ...)`; `(. field e)` with the record taken from `e`'s type | main's page with those forms (`dense/docs/language.md`) |
| short | dense | a 10.7 KB page in S-expressions with the same sections and examples as rust's (`short/docs/language.md`) |
| rust | dense + `rust/tools/prs.py` | a Rust-like surface (`.pr` files, `rust/docs/language.md`, 11.8 KB) |

The Rust-like surface: `fn f(a: int, s: bytes) -> bytes { let x = ...; expr }`, `struct`, `enum`, `match e { S::v(a) => .. }`,
`if c { a } else if .. { } else { }`, infix operators with Rust precedence, `p.x` field reads, `pt { x: 1, ..p }`,
`for i in lo..hi fold acc = init [while cond] { body }`, `arr(n, |i| body)`, `[a, b, c]`, `T::default()`, `f::<T>(x)`, `//`
comments, `_` in names for Pure's `-`. `prs.py` translates a `.pr` file to Pure line for line (so `file:line` in every
message is right); the toolchain's `build/pure` is `evals/parens/shim-pr.sh`, which translates every `.pr` argument
and maps file names in messages back. Library sources and some messages stay in S-expressions (the page explains the
mapping); none of the 8 Rust-surface runs looked at a library source.

## Results (2026-12-15, Opus 5.5 sub-agents, write probe, run in parallel)

| Variant | Runs | Wall time (mean, range) | Tokens (mean) | Tool calls (mean) | Failed `pure` calls (paren) | Tasks correct |
|---|---|---|---|---|---|---|
| base | 4 | 71.6 s (64-81) | 67.6k | 12.8 | 4 (1) | 32/32 |
| dense | 4 | 69.2 s (64-78) | 67.1k | 13.2 | 3 (0) | 32/32 |
| short | 4 | 59.8 s (58-61) | 59.8k | 10.8 | 1 (0) | 32/32 |
| rust | 8 | 58.9 s (55-69) | 59.8k | 10.5 | 2 (0) | 64/64 |

Written code: base 34.5 KB over 4 runs, dense 32.3 KB, short 33.9 KB, rust 33.3 KB (rust's second batch 33.4 KB).

- **The Rust-like surface did not beat S-expressions.** With the same page in both notations (short against rust), wall
  time, tokens, calls and correctness are the same within noise. The first batch looked like a 16% win for rust; the
  short control shows that win was the shorter page, not the syntax.
- **Dense forms did not move anything.** n-ary `+`, `cat` and record-free field reads cut the written code by about 6%,
  which is a few hundred output tokens per run and no measurable time. Record-free `(. field e)` would also break the
  invariant that a definition's code depends only on its own body (the field offset would come from a callee's result
  type), so it is not worth shipping for this.
- **Errors are already rare.** Failed compiler or test calls were 0 to 2 per run in every variant; the paren hints (PRs 335, 344) and
  multi-arm `if` (PR 365) already removed the error-iteration cost that a syntax change could have saved.
- **What moved the numbers is reading less:** the 11 KB page against the 22 KB one is -16% wall time, -12% tokens and
  -2 calls on this probe, in either notation. The cut sections (map, load paths, CLI programs, summaries, commands)
  are ones a small write task does not need but an app build does, so that lever needs checking on the app evals
  before it changes `docs/language.md`. Checked the same day on ledger (`evals/results.md`, lean page): a 17.7 KB page against 21.6 KB gave no gain (267 s/101k against 249 s/98k, three builds each), because the 11 KB page had dropped sections an app build reads. Not shipped.

## Reproducing

```
python3 evals/seal.py unseal && mv evals/hidden /tmp/hidden        # keep hidden tests outside the eval root
P=/tmp/var-dense; git worktree add $P-src HEAD && git -C $P-src apply $PWD/evals/syntax/dense.diff
mkdir -p $P/src && cp $P-src/src/{ast,types,store}.c $P/src/ && cp -r evals/syntax/dense/docs $P/
python3 evals/parens/run.py toolchain --name dense --patch $P       # rust: also cp -r evals/syntax/rust/{tools,docs} into the patch dir
python3 evals/parens/run.py prepare --name wrust --tc rust --probe write --runs 4   # the rust toolchain gets kit.pr and TASKS.pr.md
python3 evals/parens/run.py grade --name wrust --tc rust --probe write --hidden /tmp/hidden/parens-write
```

`grades/` holds each variant's grade (per run: tasks passing at their commit, compiler calls, failed calls, paren errors).
