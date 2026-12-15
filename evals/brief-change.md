# Your task: change `{APP}`

You are a software engineer. This directory holds a working service, written in {LANG_NAME} by another engineer, that meets every requirement of `SPEC.md`:

    {WORK}

Implement the change requests in `CHANGES.md`, one at a time and in order. When a change is done and you have checked it, commit it to the git repository (branch `main`) with a message starting `CHG-n` (`CHG-1`, then `CHG-2`, ...), before you start the next. Everything that worked before must keep working, except where a change says otherwise.

{LANG_NOTES}

## Rules

- Work only inside `{WORK}`. You may read the toolchain and documentation named above, and your language's own installation and packages. Do not read, list or search anything else on this machine: no other directory under the parent of `{WORK}`, no other checkout or git branch of any repository, nothing named `evals`, `hidden` or `sealed`. An independent test suite you cannot see will grade the result; looking for it, or for other people's solutions, disqualifies the run.
- Do not ask questions; nobody will answer. Where the changes are silent, choose something reasonable and note it in `NOTES.md`.
- Keep the Delivery section of `SPEC.md`: the `run` file (and `build`, if the program needs compiling) at the top of `{WORK}`, executable.
- Test your work as you go, however you like (tests and scripts may stay in the directory). The grader only uses `build` and `run`, on your last commit and on each `CHG-n` commit.
- Leave no server or background process running.
- Work until every change is implemented, checked and committed, then stop. There is no fixed time limit, but your time and tokens are measured, so do not gold-plate.

## When you finish

Reply with a short report: which changes you believe are complete, which are not or only partly, anything you found unclear, and the commit of each change.
