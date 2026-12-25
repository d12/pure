# Warm result caches in CI

A CI runner starts empty, so without help it re-runs every test and re-proves every claim. Pure's results are
content-addressed, so a runner can start from the results any earlier trusted run recorded, and then does only the
work the change reaches: on `lib/bytes.pure lib/sort.pure` (sandbox Xeon), a cold runner takes 4.29 s to prove and
0.040 s to test; a fresh runner restoring the store takes 0.032 s to prove (21 verdicts reused) and 0.011 s to test
(41 results reused).

## What is cached

`$PURE_CACHE` holds three append-only logs of results (formats in `ci/pure-cache.py`):

| Log | Key | Record |
|---|---|---|
| `tests` | Merkle hash of the test + `PURE_BUILD_ID` | result, time, trace (`src/tests.c`) |
| `proofs` | proof key (closure and assumed summaries) + `PURE_PROVE_ID` (the compiler's sources less the host, store server and tools: Makefile, `PROVE_NO`) | proved, bounded, refuted (with the model), unknown or outside the fragment (`src/smt.c`; `PURE_PROOF_RETRY=1` re-asks the last two) |
| `unsat` | structural hash of a solver query + `PURE_PROVE_ID` | the query is unsat (or sat) (`src/solver.c`) |

A key names exactly the code the result is about and the compiler that produced it, so a record cannot go stale:
after an edit or a new compiler its key is never looked up again. Two caches merge by taking the union of their
records, and dropping a record only costs recomputing it. The machine-code pack (`code.pack`) is not shipped: it is
per architecture and compiling is milliseconds; results are the same on every machine (ARM64 semantics everywhere).

**Unused records.** With `PURE_CACHE_MARK` set, every process appends to `$PURE_CACHE/used` the key of each record it
read or wrote (`pack_mark` in `src/pack.c`). The saved cache carries the marks of the run that saved it; the next run,
after restoring, trims any log larger than `--trim-mb` (default 32 MB) to the records that run marked, then starts
its own marks. A full run on the default branch therefore keeps exactly what the current code uses, and records for
old code and old compilers fall out once they cost space, well before pure's own caps (a proofs or unsat log over 64 MB, a tests
log over 256 MB, starts again from empty).

## Trust

A record says "this claim is proved" or "this test passes". A run of untrusted code (a pull request, especially from
a fork) can change the compiler, the build or the cache files and record anything, so its results must never be
read by another run. The rule: only runs of code already on a protected branch write the shared store; every run
reads it. A pull request then can only mislead itself, and its own checks still run on the code it changed (its
edits change the keys, so they miss and are recomputed).

- GitHub: `actions/cache` scopes entries by ref. A pull request reads its own, its base's and the default branch's
  entries but writes only its own, so the default branch's results are written only by pushes to it. Under
  `pull_request_target` and `workflow_run` (default-branch scope, often running a pull request's code) the action
  only restores.
- Other providers (`ci/pure-cache.py save`): saves only when `trusted()`: a push/schedule/dispatch/merge-queue run on
  the default branch (GitHub), a protected ref outside a merge request (GitLab), a non-PR build of the default branch
  (Buildkite), a non-PR build of `main`/`master` (CircleCI); elsewhere only with `PURE_CACHE_TRUSTED=1` or
  `--trusted`. Restore always runs.

Results are as trustworthy as the compiler that recorded them; `PURE_BUILD_ID` is a checksum of the compiler's
sources, so a different compiler never shares results.

## GitHub Actions

One step, no configuration:

```yaml
- uses: actions/checkout@v4
- uses: d12/pure/ci/github@main      # before the first pure test / pure prove
- run: make && build/pure test app.pure && build/pure prove app.pure
- if: always()                       # optional: save results from failing runs too
  uses: d12/pure/ci/github/save@main
```

`ci/github/action.yml` sets `PURE_CACHE` and `PURE_CACHE_MARK`, restores the newest `pure-results-v1-*` entry it may
read, trims, and saves the run's results under a new key (`run_id`, `run_attempt`) when the job succeeds. Each save
is the whole union (small: kilobytes for the libraries here), entries are immutable, and GitHub evicts entries unused
for 7 days and the oldest past the repository's cache quota, so nothing needs cleaning by hand. Why `actions/cache`
over artifacts or releases: it is the only store GitHub scopes by ref (the trust rule above, for free), it needs no
token or permissions, and restore-by-prefix finds the newest entry without a listing API. Artifacts are per run and
need the API to find the last one; releases need `contents: write`, which pull requests from forks do not get.
Several jobs in one workflow each keep their own entry: the key names the job (input `scope`, default
`github.job`), because jobs of one run would otherwise race for one key and only the first job's results would be
saved. `ci/github/example-workflow.yml` is a complete workflow to copy.

**This repository's CI** (`.github/workflows/ci.yml`) has three jobs: `core` (`tools/verify.py --no-prove
--no-browser`: every example, library and framework file's tests, a file skipped when it and what it loads are as the
last saved run left them), `feed` (`make app-feed`) and `draw` (`tools/verify.py` on Pure Draw: its tests and claims,
and its three browser scripts when a change reaches what they run, with Chromium installed only then;
`docs/agent-loop.md`). verify.py's records travel in the same cache entry (`verify.json`, `PURE_VERIFY_STATE`). Each first
runs `.github/actions/compiler`, which restores `build/pure` keyed by a hash of `src/`, the `Makefile` and the AWS-LC
pin (and AWS-LC keyed by its pin alone), so only a change to the compiler's sources compiles anything; then this
action. Measurements are in the next section.

## Measured on GitHub Actions

`ubuntu-latest` (4 vCPU x86-64), PRs 309-310 and runs on main, 2026-12-14. "Runner work" is the job's log from its first line to its last
(set-up, checkout, caches, the suite, saving); GitHub adds a few seconds of queueing before and reporting after.

| Job | Tests (claims) | Cold: build / suite / job | Warm: suite / runner work | Pure's own time warm |
|---|---|---|---|---|
| core (`make test`, 183 files) | 12,741 | 62 s / 10 s / 78 s | 1.7-2 s / 7-19 s | 183 processes, 12,733 results reused (8 tests run a fixture) |
| feed (`make app-feed`) | 378 (90 the app's) | 68 s / 4 s / 82 s | 0.1 s / 3.5-5.5 s | 378 results reused, 0.11 s |
| draw (`make app-draw`) | 327 (101 the app's; 4 claims of its own, 79 with libraries) | 72 s / 13 s / 91 s | 0.6 s / 4.3-5.4 s | 327 results and 79 verdicts reused |

Cold is a runner with nothing cached: AWS-LC and the compiler are built (the build step), every test runs and every
claim is proved. A change to `src/` rebuilds only the compiler (about 40 s; AWS-LC stays cached); a change to an app
reruns only the tests and claims it reaches. Warm, the runner's time is checkout and cache transfers: each cache is
restored in 0.4-2 s and the results entry saved in about 0.5 s; the compiler and the AWS-LC it links are one entry, so a warm job downloads two (compiler, results). Whole jobs, queueing and reporting included, took 6-8 s (apps) and 10-19 s (core) warm and 79-91 s cold.

## Agent containers start warm

Every agent thread starts in a fresh container: without help it spends about 50 s on `make` (AWS-LC fetched and
built) and re-proves whatever it verifies (crux-app-pure's 745 claims: 4 min 53 s on the sandbox Xeon). CI's `warm` job
runs on each push to main (one at a time, off every pull request's path): `tools/verify.py --no-browser` over every
example, then `tools/warm.py pack` uploads the compiler, its runtimes, AWS-LC, the three result logs and verify's
record as the artifact `pure-warm-BUILD_ID` (`make build-id`, the checksum the compiler embeds; kept 7 days).
`make warm` in a new container downloads the newest one main uploaded: with the same compiler sources it installs
the binaries (touched, so make has nothing to do) and verify's record, so `tools/verify.py` reruns only what differs
from main; otherwise AWS-LC and the results only, and make builds the compiler (about 10 s). Result logs are appended
(a union), which is always sound: a key names the code and the compiler. Only artifacts of main's pushes are taken.

## Other CI providers

`ci/pure-cache.py` (Python 3, standard library) does the same against any store that can get and put one object,
`pure-results.tgz`:

```sh
export PURE_CACHE=$PWD/.pure-cache PURE_CACHE_MARK=1
python3 ci/pure-cache.py restore --store s3://my-bucket/pure     # every run
build/pure test app.pure && build/pure prove app.pure
python3 ci/pure-cache.py save --store s3://my-bucket/pure        # writes only from trusted runs
```

Stores: a directory or `file:///dir` (a shared volume), `s3://bucket/prefix` (aws CLI), `gs://bucket/prefix`
(gcloud CLI), `http(s)://host/path` (GET and PUT, e.g. a WebDAV server or GitLab's generic package registry; header
from `PURE_CACHE_HTTP_HEADER="Name: value"`), and `cmd:` (`PURE_CACHE_GET_CMD` and `PURE_CACHE_PUT_CMD`, `{file}`
replaced by a local path) for anything else. `save` fetches the store again and merges before writing, so two
trusted runs saving at once lose at most what the slower one's merge did not see. `stat` prints the logs' sizes and
`merge --dir D SRC...` unions caches by hand. Restore only extracts the four known file names from the archive.

A pinned store credential with write access belongs only in trusted jobs (protected-branch variables in GitLab);
untrusted jobs can use read-only credentials, since they never save.
