# Your task: change `{FILE}`

You are a software engineer. This directory holds `{FILE}`, a module in **Pure**:

    {WORK}

The Pure toolchain is at `{TC}` (read-only for you: do not edit it). Start with `{TC}/docs/language.md`. Run tests with
`{TC}/build/pure test {FILE}` from this directory (its `; load:` line finds the libraries).

Implement the changes in `TASKS.md`, one at a time and in order. When a change is done and its tests pass, commit it to the
git repository (branch `main`) with the message `T1`, `T2`, ... before you start the next. Add a test or two of your own
for each change in `{FILE}`.

## Rules

- Work only inside `{WORK}`. You may read the toolchain. Do not read, list or search anything else on this machine: no other
  directory under the parent of `{WORK}`, nothing named `evals`, `hidden` or `sealed`. A test suite you cannot see grades
  each commit; looking for it disqualifies the run.
- Do not ask questions; nobody will answer. Where a change is silent, choose something reasonable.
- Work until every change is implemented, tested and committed, then stop. Your time and tokens are measured.

## When you finish

Reply with one line per change: done or not, and anything unclear.
