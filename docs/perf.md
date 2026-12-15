# Performance regression guard

`python3 tools/perf.py` (or `make perf`) measures 36 metrics and compares each with `bench/perf-baseline.json`. CI runs
it as the `perf` job in `.github/workflows/ci.yml` on every pull request and push to main. It fails when a metric moves
more than 3% either way. A speedup fails too, so the baseline always holds the best numbers so far and a later
regression cannot hide behind an earlier gain.

## Why instruction counts

A time measured on a shared runner varies by up to 1.7× between runs (`docs/design.md`, Benchmarks), so a time
threshold either flakes or is too loose to catch anything. Instead the guard counts instructions retired under
valgrind (`cachegrind --cache-sim=no`). The same binary on the same input retires the same instructions on a busy
laptop or an idle server: two runs agree to about 1e-7, so one run per metric is enough and a 3% band never flakes.
Exact counts (tests rerun, results reused) use no band at all.

Instruction counts are not time. A cache miss or a mispredicted branch costs one instruction, so a pure memory-layout
regression goes unseen. `bench/run.sh` and `bench/bytes.sh` still measure time, against C, Ruby, Python and Node. What
the counts do catch is the common regressions: worse code from codegen, a slower algorithm in the compiler, prover or
library, a lost inlining or bounds-check elimination, and broken caching.

The counts do depend on the C compiler that built `pure` (for load, compile and prove metrics). The sandbox and
GitHub's `ubuntu-latest` both use Ubuntu 24.04 with gcc 13.3, and their counts agree. If the runner image moves to
another gcc, rerun `--update` in one PR that says so.

## Metrics

| Metric | What it counts | Guards |
|---|---|---|
| `run.K` | `bench/kernels.pure` kernels (loops, primes, call chains, collatz, strings) | codegen of plain loops and calls |
| `bytes.K` | `bench/bytes.pure`: JSON quoting, HTML escaping, joins, slices, format-int, HTTP parse and render | library and codegen on byte work |
| `req.K` | `bench/perf.pure`: 50 requests through the feed app's `handle` (JSON feed, HTML home page, a POST, a JSON list), rendered as `pure serve` sends them | request throughput, end to end in-process |
| `load.F` | load, check and compile a file, then run its entry at n = 0 | compile and load time; `load.perf` is the feed app with 22 libraries |
| `code.F` | bytes of machine code compiled for a file | code size, inlining blow-up |
| `edit.load`, `edit.each` | `pure session` on `gen_scale`'s 10,000 definitions and 600 tests: load and run them, then instructions per edit (50 edits) | the edit loop: parse, hash, codegen, patch, select |
| `edit.reran` | tests rerun over those 50 edits (exact) | test selection staying narrow |
| `prove.C` | prove feed claims `app-home-status` and `app-session-roundtrip` with the own solver; the verdict must stay `proved` | prover and solver cost |
| `warm.test` | `pure test` on the feed app when nothing changed | the no-change rerun an agent does after every edit |
| `warm.reuse`, `warm.verify` | results reused on that warm run, and files `tools/verify.py` reruns on a second run (exact; 0) | the result caches that make the dev loop fast |
| `size.F` | bytes of `build/pure-rt` and `build/pure-rt-lite` (the runtime in every executable `pure build` writes) | build size |

Kernel metrics subtract the same file's run at n = 0, so they count only the kernel's own work.

## Using it

```bash
python3 tools/perf.py                     # all metrics, about 15 s on 4 cores (valgrind runs in parallel)
python3 tools/perf.py --only req. --only load.perf   # name prefixes
python3 tools/perf.py --update [--only ...]          # write the baseline
```

When a metric moves:

- **It got worse and you did not mean it to:** that is the regression the guard exists for. Fix it. Use
  `PURE_PERFMAP=1` and `perf` for where the time goes (`bench/README.md`).
- **It moved because of the change, on purpose** (a feature that costs instructions, a faster algorithm, a new library
  loaded by the feed app): run `--update` for the metrics that moved and commit `bench/perf-baseline.json` in the same
  PR, with the old and new numbers and why in the PR description.

Needs valgrind (`apt-get install valgrind`; macOS has none, so run it in the Linux sandbox). CI installs it only when
the job has something to measure: `--needed` prints `needed=false` when the binaries, the baseline and every file the
metrics load are byte-identical to the last passing run (`PURE_PERF_STAMP`, cached by the job), so a docs-only or
app-only pull request skips it in a few seconds.

## Adding a metric

Add a kernel to `bench/kernels.pure`, `bench/bytes.pure` or `bench/perf.pure` and to `RUNS` in `tools/perf.py`, with n
sized for 1 to 200 M instructions (about a second under valgrind). A claim goes in `PROOFS`. Then run
`python3 tools/perf.py --update --only NAME`.
