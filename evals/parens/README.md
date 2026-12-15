# Paren-slip eval

How often does an agent writing Pure miscount parens, and what reduces it? Nat asked for this on 2026-12-15
(`docs/PROMPTS.md`). Fresh sub-agents do eight small Pure tasks, commit each, and a shim in place of the toolchain's
`build/pure` logs every compiler call and its stderr, so the paren errors each agent met are counted without a transcript.
Hidden tests grade every commit.

## Probes

| Probe | What the agent does | Hidden tests |
|---|---|---|
| `edit/` | 8 changes (`TASKS.md`) to `shop.pure`, 100 lines of agent-style nested code: long `if` chains for routes and statuses, `bytes.join (arr N i (if (== i 0) ...))` JSON builders, validation chains | `h1`..`h8` per commit, all on the last |
| `write/` | 8 new functions from a spec into `kit.pure`: a date validator, a JSON builder, a router, a fare table, roman numerals, a CSV splitter, version compare, word wrap | `h1`..`h8` |

`shop-flat.pure` is `shop.pure` rewritten by `tools/flatten.py` (multi-arm `if`), for a toolchain that has it. Hidden
tests and reference solutions are in `evals/hidden.sealed` (`parens-edit/`, `parens-write/`, `parens-ref/`).

## Running

```
python3 evals/seal.py unseal                       # evals/hidden/parens-*; delete evals/hidden afterwards
python3 evals/parens/run.py toolchain --name cur [--patch DIR]        # ROOT/tc-cur: this commit (+ DIR's files), built, shimmed
python3 evals/parens/run.py prepare --name w --tc cur --probe write --runs 4   # ROOT/runs/w-1..4 + the briefs (JSON)
#   start one fresh general-purpose sub-agent per brief, all in one message
python3 evals/parens/run.py grade --name w --tc cur --probe write --hidden evals/hidden/parens-write
```

ROOT is `/tmp/parens-eval`. Keep the hidden directory outside ROOT. The grade gives per run: tasks passing at their commit,
the last commit, compiler calls, failed calls and `paren_errors` (failed calls whose message is a paren or arity slip),
with the first line of each.

## Results (2026-12-15, Opus 5.5 sub-agents, sandbox)

Baseline: `main` before the change (`if` takes 3 parts, `and`/`or` 2). Multi-arm: `(if c1 e1 c2 e2 ... else)` and
`(and a b c ...)`, docs/language.md saying a chain is one `if`, the probe's code flattened.

| Probe | Toolchain | Runs | Paren errors (runs with one) | Tasks correct | Tokens (mean) | Tool calls (mean) |
|---|---|---|---|---|---|---|
| edit | baseline | 4 | 1 (1) | 32/32 | 66.1k | 12.8 |
| edit | multi-arm | 4 | 0 (0) | 32/32 | 65.5k | 11.5 |
| write | baseline | 8 | 5 (5) | 64/64 | 65.0k | 14.0 |
| write | multi-arm | 8 | 1 (1) | 64/64 | 68.0k | 14.9 |

- Paren errors: **6 in 12 baseline runs, 1 in 12 multi-arm runs.** All five baseline write-probe slips were in the same
  function, `user-json`: every agent built the object with `(bytes.join (arr 6 i (if (== i 0) ... (if (== i 5) ...))))`
  and miscounted the 7 to 13 closing parens; with multi-arm `if` the same idiom closes with `)))`. The other two were in
  a fresh `receipt-line` (the same idiom) and a CSV helper (nested `let`/`for`, not a chain).
- Cost did not move. A slip cost one or two calls since the compiler names the line and the fix (PR 344), and the
  multi-arm write runs had more failed test runs of their own logic (13 against 6, none of them parens), which is
  noise at this sample size.
- Correctness: every task of every run passed its hidden tests.
- Loading is unchanged: `pure map apps/crux/test.pure` 48.2 ms old binary on old files, 48.4 ms new on migrated files
  (best of 9, CPU, `PURE_CACHE=off`).
- `pure fmt --fix-parens` locates a slip a little less often when chains are flat, because `if`, `and` and `or` no longer
  have fixed part counts: one ) added or dropped at a random line end, 250 trials on 5 large files each, exact repairs
  209 and 219 before, 199 and 200 after (the locator now also counts lines whose indentation contradicts the parens,
  and a value of a multi-arm `if` must not sit flush, which won back 9-19 of the losses).

Not tried, or tried and dropped:
- Repairing on load (applying `--fix-parens` silently in `pure test`): a line-end repair can be wrong yet load (a slip in
  the middle of a line is moved to a line end), so a silent repair could change a program. The hint already makes a
  slip cost one call.
- Guidance alone: since PR 335 docs/language.md already tells agents to run `--fix-parens`
  instead of counting; slips still happened at the same place, so the idiom, not the advice, was the cause.
- A literal array form: the JSON builders still count their parts (`(arr 12 i ...)`); no run miscounted one, so it was
  not added.
