# The agent's loop: one command after every edit

An agent's loop is plan, edit, verify. The verify step used to be several commands whose costs differed a lot: `pure test` and `pure prove` on the file it touched, then whichever browser scripts (`tests/*.cjs`) it guessed were relevant, by hand, at 1 to 12 s each. Guessing too few misses a regression; running all 19 costs 36 s (two at a time on the sandbox's 4 cores).

```
python3 tools/verify.py            # everything an edit since the last run can have changed
python3 tools/verify.py --only apps/excalidraw     # targets whose path contains the text
python3 tools/verify.py --dry      # what would run, and why, without running it
```

It prints one JSON object on stdout and exits 0 only when every check it covers was checked and holds:

```json
{
 "ok": false, "seconds": 0.09,
 "tests":   {"files": 1, "ran": 1, "reused": 0, "tests": 8},
 "claims":  {"files": 1, "ran": 1, "reused": 0, "claims": 5},
 "browser": {"scripts": 0, "ran": 0, "reused": 0},
 "failures": [
  {"kind": "test", "name": "sum", "file": "examples/basics.pure", "line": 17,
   "detail": "=> 0\nfalse: (== (sum-to 100) 4951) = 0\n(sum-to 100) = 4950"},
  {"kind": "claim", "name": "clamp-id", "file": "examples/basics.pure", "line": 29,
   "detail": "REFUTED by random sample 2 on the compiled code: x=-9223372036854775808"}
 ],
 "pending": [], "skipped": []
}
```

A failing test carries the value it returned and the explanation `pure test` prints (the first false operand and its parts' values); a claim carries its verdict and counterexample; a browser script carries its `FAIL` lines. `pending` lists files whose proofs ran past `--prove-s` (default 300 s; verdicts found so far are cached, so the next run continues), `skipped` scripts that could not start (no playwright). `pure test` and `pure prove` also print the file and line of a failing test or an unproved claim now, so their own output gives the place without a search.

## What runs

| Kind | Targets | Skipped when | A changed target costs |
|---|---|---|---|
| tests | `pure test` on every example (Makefile's `EXAMPLES`, plus `apps/excalidraw/test.pure`) | the binary and every file the target loads are byte for byte as at the last run | a load: only tests whose trace holds a changed definition run, the rest are restored from `$PURE_CACHE/tests` |
| claims | `pure prove` on the same files, with `make prove`'s rules (`wrong-*` refuted, `bounded-*` bounded or proved) | as tests | a load: only claims whose proof key changed are solved, the rest come from `$PURE_CACHE/proofs` |
| browser | `tests/*.cjs` in Chromium | no repository file the script read and no definition its `pure` runs used has changed since one of its last 4 passing runs | the script |

Records are in `build/verify/state.json`. A failure is never reused: a failing script or target runs again next time.

## How a browser script's dependencies are known

A script is a node program that builds Wasm modules, starts `pure serve`, copies shim files and drives Chromium; what it depends on is whatever its processes read. Two records together give that exactly:

- `build/deptrace.so` (`tools/deptrace.c`, built by `make` on Linux) is loaded with `LD_PRELOAD` into the script and every process it starts. Each `open`, `fopen`, `opendir`/`scandir` and `exec` appends a line to `$PURE_TRACE`. A repository file whose first event is a read, a listing or an exec is a dependency, keyed by its content hash (a listing by its sorted names); a file the run wrote first is its own output. `build/pure` itself is among them (its exec), so a rebuilt compiler reruns every script.
- Each `pure` the script runs writes, under `PURE_TRACE`, the files it loaded and the Merkle hash of every definition it used (`src/drivers.c`, `trace_note`): for `pure wasm`, the definitions compiled into the module (including `lib/fm.pure`, `lib/zl.pure` when loaded for primitives); for `serve`, `run` and `build`, every definition except tests and claims; for anything else, every definition. A Merkle hash covers a definition and everything it calls, so the block still matches after an edit to a test, a claim, a comment, or a function that the page and its server never use. The tracer does not log `.pure` reads inside `pure` itself, and a `.pure` file that a traced `pure` loaded counts, for other readers, only by its first line (the `; load:` line that build scripts read with `head -1`).

To decide, `tools/verify.py` compares the hashes of the recorded files, and for each `pure` run whose files changed loads them again (`pure merkle FILES`, tens of ms, in parallel) and compares the definitions' hashes.

Two cases fall back to running the script. A `pure` run that loaded a file outside the repository the run did not itself write (nothing to compare against later) makes the script untraceable; a copy the script wrote and loaded (`tests/ui-hot.cjs` edits a copy of `examples/ui.pure`) is checked through the repository files it came from, whole. Without the tracer (macOS: system binaries ignore `DYLD_INSERT_LIBRARIES`) every script runs.

What selection assumes: a script's outcome is a function of the files it reads and the binaries it executes from the repository (node, Chromium and system files are taken as fixed), and other readers of a `.pure` file that `pure` loads read only its first line. Every script in `tests/` meets both; a new script that greps a `.pure` file for content would need its own rule.

## Measurements

Sandbox (4-core Xeon), warm caches, 2026-12-14.

| Edit | Before (what the agent ran) | After (`tools/verify.py`) |
|---|---|---|
| Pure Draw, a test added to `scene.pure` | test 0.04 s + prove 0.25 s + 3 browser scripts 19.6 s | 0.4 s (no script runs) |
| Pure Draw, `xv.lkey` (server only) changed | same, 19.9 s | 4.4 s (only `excalidraw-browser.cjs`; the editor and static scripts never load the server) |
| Pure Draw, `xs.clamp` (in the page's module) changed | same | all 3 scripts (they all run it) |
| Pure Draw, that edit taken back | same | 0.3 s (an earlier passing run matches) |
| feed app, nothing changed, `pure prove` | 3.65 s | 0.31 s: a claim whose verdict is recorded no longer runs its random samples first (2 slow handlers took 1 s each) |
| all 19 browser scripts, nothing changed | 36 s | 0.27 s |
| all 19, a test added to `lib/bytes.pure` | 36 s | 0.6 s to decide + `ui-hot.cjs` (3.7 s), the one script that loads a copy |
| all 19, `bytes.ends-with` changed | 36 s | every script (all of them use it) |
| 28 framework targets' tests, a test added to `lib/bytes.pure` | 1.7 s | 0.86 s |

| a src/ edit, `make` (build/pure, both runtimes) | 29.5 s (`-j4`; 3 single-core -O2 compiles of one unity unit) | 9.7 s: `-flto=auto` spreads the same -O2 back end over the cores, and the Makefile is parallel by itself. Tests (feed 5.0 vs 5.1 s) and proofs (Draw 18.4 vs 18.2 s, cold) run at the same speed |

When a browser script does run, its time is mostly input pacing: headless Chromium answers each `mouse.move` at the next frame (16.6 ms; measured on a blank page too, and `--deterministic-mode`, which lifts it, stalls `requestAnimationFrame`), so a script should wait for a frame rather than sleep a fixed time after input. Pure Draw's editor script went from 12.1 s to 9.1 s that way. Dropping the extra sleep from Draw's drags exposed a real bug: a move that sent the pointer dropped the flush timer it had just started, so after a quick drag the other page kept the element where it was halfway (`xt-room-move-keeps-flush-timer`). In CI, Chromium is restored from the cache when a browser check has to run.

The first run with no records costs what the whole suite costs (proofs included: minutes cold); after that a run costs what the edit touched.
