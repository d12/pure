# Evals: does Pure make agentic development cheaper?

Agents build the same specified app in Pure, Rust and Python; hidden black-box tests grade each build; time, tokens and
quality are compared. Nat runs it by asking a Claude Code session in this repository to "Run the Pure evals"
(`.claude/skills/pure-evals/SKILL.md`). There is no CI job: it needs model calls.

## Apps

| App | Kind | Spec | Hidden tests |
|---|---|---|---|
| `ledger` | command-line program: plain-text accounting (parsing, exact decimals, trees, column layout, errors, exit codes) | `apps/ledger/spec.md`, 17 requirements | 37 cases calling `run` |
| `tasks-api` | HTTP + durable storage: JSON task service (validation, errors, filters, cursor paging, conditional updates, restart and SIGKILL durability, concurrency) | `apps/tasks-api/spec.md`, 15 requirements | 21 cases over HTTP |
| `shopping-list` | full stack: a shared list in the browser (add/merge/rename/filters, persistence, live sync between pages, text safety) | `apps/shopping-list/spec.md`, 13 requirements | 11 Playwright cases (Chromium) |
| `bookings` | the hard one: a room booking service (bearer auth and an admin, rooms with UTC offsets and opening hours, 15-minute slots, overlap conflicts, per-user quota, a waitlist promoted in order, availability, filtered cursor paging, idempotency keys, a strict error check order, restart/SIGKILL durability, concurrency) | `apps/bookings/spec.md`, 21 requirements | 30 cases over HTTP (hundreds of assertions); the server gets `ADMIN_TOKEN` too |
| `bookings-changes` | change an existing codebase: the passing `bookings` build from run hard1 in the builder's language (`apps/bookings-changes/base/LANG/`), four change requests made and committed one by one (buffer time, check-in, a usage report, admin bookings for a user) and an upgrade in place on the old version's data | `apps/bookings-changes/changes.md`, 5 requirements on top of the 21 | 37 cases (the 30 `bookings` cases amended, 7 new); each `CHG-n` commit can be graded too |
| `parens/` (its own harness) | how often agents slip on parens: 8 edits of nested code, 8 new functions | `parens/edit/TASKS.md`, `parens/write/TASKS.md` | Pure `(test ...)` per commit; paren errors counted from a logging shim (`parens/README.md`) |

Specs are in OpenSpec style: numbered requirements with SHALL statements and example scenarios. They are language
neutral and fix only the observable surface: `run` (and an optional `build`) at the submission root, arguments and
stdout for the CLI, `PORT` and `DATA_DIR` for servers, `data-testid` names for the page. The examples in a spec are
not the test cases.

## Files

| File | What |
|---|---|
| `brief.md` | The one brief every builder gets (rendered per language by `prepare.py`): rules, what to deliver, the final report |
| `brief-change.md` | The brief for a change app (`apps/NAME-changes/` with `changes.md` and `base/LANG/`): the workspace starts as the base code, `SPEC.md` is the base app's spec, `CHANGES.md` the requests; `run`/`build` may name `@TOOLCHAIN@` |
| `prepare.py` | Makes a run's workspaces: `ROOT/RUN/APP-LANG/` (git repo with `SPEC.md`, `BRIEF.md`) and, for Pure, `ROOT/RUN/toolchains/APP/` |
| `grade.py` | `python3 evals/grade.py APP SUBMISSION --json OUT`: runs `build`, every hidden case, maps cases to requirements; also code size and a contamination check |
| `report.py` | `python3 evals/report.py RUN_DIR`: the comparison table (`report.md`) from `grades/` and `metrics.json` |
| `evalkit.py` | Helpers the hidden cases use (process calls, server start/stop/kill, HTTP) |
| `seal.py` | `seal` / `unseal` the hidden cases and reference solutions (`hidden/` <-> `hidden.sealed`) |
| `hidden.sealed` | The hidden cases (`APP/tests.py`, `shopping-list/browser.cjs`) and reference solutions (`APP/ref/`, Python) |
| `results.md` | One row per app and language for every run, newest first |

## Keeping the rubric hidden

The builders are sub-agents on the same machine, so nothing is truly secret from them; the aim is that a builder
never sees the cases by accident and that looking would be deliberate and detectable:

1. **Separate workspaces.** A builder works in `/tmp/pure-evals/RUN/APP-LANG/`, a fresh git repository holding only
   the spec and brief. The Pure toolchain it reads is a `git archive` of this repository *without* `evals/` and this
   skill, so it has neither the cases nor any history to dig them out of.
2. **Sealed at rest.** In this repository the cases live only in `hidden.sealed` (a gzip tar XORed with a SHA-256
   keystream; `hidden/` is git-ignored). This is obfuscation, not encryption: it keeps the cases out of `grep`, file
   listings and casual reading of the checkout. The key is in `seal.py`, which builders never get.
3. **The brief forbids looking** (other directories, other branches, anything named evals/hidden/sealed) and says
   that looking disqualifies the run.
4. **Canary.** Every hidden file contains `EVAL-CANARY-7f3c2a91`; `grade.py` reports any submission file holding it
   (`contamination` in the JSON, `CONTAMINATED` in the report).

Trade-off: a determined agent could still read the orchestrator's checkout and `seal.py`. Real isolation would need
builders in separate containers (for example separate cloud sessions cloning only a spec repository), which costs
setup per run and loses the shared toolchain build. The canary catches copying; it cannot catch an agent that read
the cases and wrote its own code from them. If that ever shows up, move the sealed file and key out of the repository
(for example to the project's files) and give builders containers of their own.

## Fairness

- Same spec, same brief, same model (sub-agents inherit the orchestrator's), no budget beyond "stop when done".
- Each language gets its normal toolchain: Rust with crates.io, Python with PyPI (installed by `build` into the
  submission), Pure with its repository's docs, standard library, framework and examples, as any developer would.
- Builders of one app run at the same time on the same machine, so CPU contention hits each language alike.
  Different apps run one after another.
- Browser code is free in every language (the spec only fixes the server's language).

## What is measured

| Column | Source |
|---|---|
| Tests passed, requirements met | `grade.py`: a requirement is met when every case tagged with it passes |
| Wall time, tokens, tool calls | the Agent tool's `<usage>` block for each builder (`duration_ms`, `subagent_tokens`, `tool_uses`), copied into `metrics.json` by the orchestrator |
| Code lines | non-blank lines of source in the submission (excluding `target/`, virtualenvs, data, the spec and brief) |
| Build | `build` exit and seconds |

Tokens stand in for cost: every builder uses the same model, so tokens convert to dollars at one rate (most tokens are
cache reads, so do not multiply by the input price).

## Changing the cases

```
python3 evals/seal.py unseal                       # writes evals/hidden/ (git-ignored)
# edit evals/hidden/APP/tests.py (or browser.cjs) and the reference in evals/hidden/APP/ref/
python3 evals/grade.py APP evals/hidden/APP/ref    # the reference must pass every case
python3 evals/seal.py seal                         # rewrite hidden.sealed; commit it
```

A new app needs `apps/NAME/spec.md` (requirements named `XXX-n`), `hidden/NAME/tests.py` (cases registered with
`@test("XXX-n", ...)` from `evalkit`), a reference in `hidden/NAME/ref/` that passes every case, and its name in
`APPS` in `prepare.py`. Check a new case also fails on a broken reference before trusting it.
