---
name: pure-evals
description: Run the Pure evals. Sub-agents build the eval apps (CLI, HTTP+DB, full stack) from one spec in Pure, Rust and Python; hidden tests grade them; report time, tokens and quality. Use when asked to "run the Pure evals" or to compare Pure with other languages on agent builds.
---

# Run the Pure evals

You are the orchestrator. You prepare workspaces, start one builder sub-agent per app and language, grade what they
built with the hidden tests, and report a comparison. Read `evals/README.md` once for the design. Never show a
builder anything from `evals/` beyond what `prepare.py` puts in its workspace, and never unseal the hidden tests
into a builder's workspace or toolchain.

## 1. Scope

Default: every app (`ledger`, `tasks-api`, `shopping-list`, `bookings`, `bookings-changes`) in every language (`pure`, `rust`, `python`): 15 builders. `bookings-changes` is the change task (an existing codebase, four change requests); to see whether each change was right on its own, grade each `CHG-n` commit too (`git -C WORK worktree add DIR COMMIT`, then `grade.py` on DIR). `bookings` is the hard one (a builder takes tens of minutes); the others are small.
If the person named apps or languages ("just the CLI", "Pure and Python"), use those. A full run takes roughly an hour
or more and several million tokens; for a quick check, `ledger` alone is the smallest.

## 2. Prepare

```
cd <repo root>; git checkout main && git pull --ff-only     # the run uses the committed tree
make                                                         # build/pure, for the Pure toolchain copies
python3 evals/prepare.py --apps A,B --langs pure,rust,python # prints the manifest; note RUN_DIR (= root/run)
```

The manifest (`RUN_DIR/manifest.json`) lists each job's `work` directory and rendered `brief`.

## 3. Build: one batch per app

For each app in turn, start its builders **in one message** (parallel), one `Agent` call per language:
- `subagent_type`: `general-purpose`; no `model` (all inherit yours, so every language gets the same model);
  description `Build APP in LANG`.
- `prompt`: exactly the job's `brief` from the manifest, followed by: `Start by reading BRIEF.md and SPEC.md in
  WORK.` Add nothing else: no hints, no language-specific advice beyond the brief, the same words for every language.

Do not run apps in parallel with each other: builders of one app share the machine fairly; more at once distorts time.

When each builder returns, copy from its result's `<usage>` block the `duration_ms`, `subagent_tokens` (store it as `total_tokens`) and `tool_uses` into
`RUN_DIR/metrics.json` as `{"APP-LANG": {"duration_ms": .., "total_tokens": .., "tool_uses": .., "status": "finished"}}`
(`"failed"` if it errored, `"stopped"` if you stopped it). Keep its final report text for step 5. Then kill anything
it left running: `pkill -f RUN_DIR` (and check `ss -ltnp` for stray servers).

## 4. Grade

After all batches, for each job, one at a time (servers and Chromium must not compete):

```
mkdir -p RUN_DIR/grades
python3 evals/grade.py APP RUN_DIR/APP-LANG --json RUN_DIR/grades/APP-LANG.json > /dev/null
python3 evals/report.py RUN_DIR          # writes RUN_DIR/report.md and RUN_DIR/results-rows.md
```

`grade.py` unseals the hidden tests into a temporary directory and deletes it after. A non-empty `contamination`
list means a submission holds the canary: report it as contaminated and do not count it.

## 5. Keep and report

1. Copy the evidence to the project files: `mkdir -p /mnt/project-files/evals/RUN/` and copy `report.md`,
   `metrics.json`, `grades/` and one `git bundle` per submission (`git -C RUN_DIR/APP-LANG bundle create
   /mnt/project-files/evals/RUN/APP-LANG.bundle --all`) after `git -C ... add -A && commit` of anything uncommitted.
2. Add the run's rows (`RUN_DIR/results-rows.md`) to the top of the table in `evals/results.md`, on a branch, open a
   PR and merge it (the repository's rules: PR and merge, no asking).
3. Reply with the table from `report.md`, attached as a file, then two or three sentences: which language was
   cheapest and most correct per app, and the failures that matter (the report lists failed cases). Quote each
   builder's own list of what it left unfinished only where it explains a gap. Name anything that makes the run
   unfair (a builder that errored, a toolchain or network failure, contamination).

## Rules

- Same spec, brief and model for every language. Do not help a builder that is stuck; a failure is a result.
- Do not edit the specs, brief or hidden tests during a run. If a test looks wrong, say so in the report and fix it
  afterwards in its own PR (`evals/README.md`, Changing the cases), re-grading the run's submissions.
- The builders' workspaces in `/tmp` disappear with the container; the project files and `results.md` are the record.
