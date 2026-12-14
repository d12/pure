# Current test selection and test-time profile of crux-app

Scope: local repository at `/home/user/crux-app`, HEAD `e764ed3` (2026-12-12), read-only. "Source" links are repo-relative paths with line numbers. Figures marked *measured* come from commands run in this session over the checked-out tree (counts by `find`/`grep`, timings from the committed `spec/parallel_runtime_rspec.log`, selection simulated by loading `lib/spec_selection.rb` under host Ruby 3.3.6). Nothing was executed in Docker and no spec was run.

## How does `bin/check` work, how does it map changed files to specs, and what can it miss?

### Takeaway
Selection is a ~175-line plain-Ruby heuristic (`lib/spec_selection.rb`): critical-list specs always run, plus specs that are changed, named after a changed file, or textually mention its class/file name (capped at 25 mentions), plus seven folder rules; a short list of "every spec depends on this" files forces the full suite. There is no dependency graph, coverage map or import analysis, so anything reached indirectly (a controller exercised by a differently named request spec, a hub model like `Gym`/`User`, a view, a concern, a YAML/config file) is knowingly left to the hourly post-merge full run.

### Cited Findings

**Flow of `bin/check`**
- Three modes: no arg = quick, `--full`, `--plan` (print what the quick check would run, without running). — [bin/check:5-7, 30-37](bin/check)
- Quick mode computes `base = git merge-base HEAD origin/main`, then feeds `git diff --name-only --no-renames $base` (committed + uncommitted) plus untracked files (`git ls-files --others --exclude-standard`) on stdin to `bin/docker-dev ruby lib/spec_selection.rb`. — [bin/check:45-48](bin/check)
- The selector prints `mode=fast|full`, `reason=`, `tsc=0|1`, `i18n=0|1`, one `note=` per thing left to the full run and one `spec=` per file. — [lib/spec_selection.rb:17-20, 166-175](lib/spec_selection.rb)
- If there is no `origin/main` to compare with, it falls back to the full check. — [bin/check:60-63](bin/check)
- `--plan` prints either `full suite, tsc, locale JSON` or `<N> spec files, tsc: yes|no, locale JSON: yes|no` followed by the spec file list; the `note=` lines are printed to stderr as `left to the full run: ...`. — [bin/check:55, 66-74](bin/check)
- Run order: locale JSON check first if needed (`i18n export` under RAILS_ENV=test, fails if `app/javascript/locales` then differs from git); then `bin/docker-dev true` to start the container; then `tsc --noEmit --incremental` in the background (comment: "~3s once warm") concurrently with RSpec; quick mode runs `bin/docker-rspec --parallel <specs>`, full mode runs `bin/docker-rspec` with no args. — [bin/check:76-109](bin/check)
- The selector itself runs inside the dev container (`bin/docker-dev ruby ...`) even though it is "plain Ruby with no Rails, so bin/check can run it in a fraction of a second". — [bin/check:48](bin/check), [lib/spec_selection.rb:17-18](lib/spec_selection.rb)

**Mapping rules (`SpecSelection#related_to`)** — [lib/spec_selection.rb:98-104](lib/spec_selection.rb)
- A changed `*_spec.rb` selects itself. — [lib/spec_selection.rb:99](lib/spec_selection.rb)
- Naming convention: stem of the file (basename minus `.rb`/`.rake`, minus a migration timestamp) selects `<stem>_spec.rb` and `<stem>_*_spec.rb` in any spec folder; the prefixed set is dropped if it exceeds `PREFIX_LIMIT = 15`; stems shorter than 3 chars select nothing. For views, the "stem" is the view's folder name (`app/views/splash/x.erb` -> `splash`). — [lib/spec_selection.rb:26, 106-122](lib/spec_selection.rb)
- Text mention (effectively a grep over every spec file's text): for `app/**/*.rb` and `lib/**/*.rb` the token is the camelized basename (`gym_billing.rb` -> `GymBilling`; no namespace); for non-Ruby files and files under `spec/` it is the file's basename (e.g. `API.ts`), skipped if under 5 chars or one of `index.ts index.tsx en.yml context.yaml`. Match is a whole-identifier regex. — [lib/spec_selection.rb:124-143](lib/spec_selection.rb)
- Mention cap: if more than `MENTION_LIMIT = 25` specs mention the token, *none* of the mentioning specs are selected (only the named-after ones) and a note is emitted: "X is mentioned by N specs; only the specs named after <path> run before the push". Rationale in the header: "A name half the suite mentions (User, Climb) says little about which specs matter". — [lib/spec_selection.rb:12-13, 25, 128-131](lib/spec_selection.rb)
- Folder rules (7): `config/locales/**` -> specs with locale/translation/i18n in the name; `app/javascript/**` -> `spec/frontend_*_spec.rb` + `spec/javascript/*_spec.rb`; `app/blueprints/**` -> `spec/blueprints/*` + `spec/lib/blueprint_typescript_spec.rb`; `db/**` -> `spec/db/*` + `spec/migrations/*`; `config/routes.rb` -> `app_routes_spec` + `offline_app_routes_spec`; `config/aws_schedule.cron` and `lib/tasks/scheduler.rake` -> `aws_schedule_spec`. — [lib/spec_selection.rb:42-50](lib/spec_selection.rb)
- `tsc` runs only if a changed path matches `app/javascript/**`, `tsconfig.json`, `package.json`, `yarn.lock`; the locale JSON check only for `config/locales/**`, `app/javascript/locales/**`, `config/i18n*.yml`. — [lib/spec_selection.rb:52-53, 76-77](lib/spec_selection.rb)

**Fallbacks to the full suite**
- `FULL_SUITE` paths: `Gemfile`, `Gemfile.lock`, `.ruby-version`, `.rspec`, `config/application.rb`, `config/boot.rb`, `config/environment.rb`, `config/database.yml`, `config/environments/**`, `config/initializers/**`, `spec/spec_helper.rb`, `spec/rails_helper.rb`, `spec/support/**`, `bin/check`, `bin/docker-rspec`, `lib/spec_selection.rb`. — [lib/spec_selection.rb:29-36, 79-80](lib/spec_selection.rb)
- More than `RELATED_LIMIT = 200` related specs -> full suite ("the full suite is as quick"). — [lib/spec_selection.rb:27, 84-86](lib/spec_selection.rb)
- Ignored entirely: `spec/parallel_runtime_rspec.log`, `.claude/**`, `AGENTS.md`, `README.md`, `notes.md`, `playbooks/**`. — [lib/spec_selection.rb:39](lib/spec_selection.rb)

**Critical specs**
- Always run, whatever changed; criteria: stops a gym starting a trial/paying, opens a security/authorization hole, or corrupts/loses data; "the whole set should stay under ~15 s on 4 cores". — [spec/critical_specs.txt:1-10](spec/critical_specs.txt)
- *Measured:* 125 path/glob lines expanding to 139 spec files (15% of 906), containing ~1,676 `it`/`specify` lines.
- `spec/lib/spec_selection_spec.rb` (18 examples) fails when a critical line matches no file; `spec/lib/pre_push_hook_spec.rb` (7 examples) covers the hook. — [spec/critical_specs.txt:13](spec/critical_specs.txt)

**pre-push hook**
- Runs `bin/check` for any push carrying new commits; skipped when every pushed commit is already an ancestor of `origin/main`, or when the branch's diff since merge-base touches only `.claude/*`, `AGENTS.md`, `README.md`, `notes.md`, `playbooks/*`, `docs-site/*`. `SKIP_CHECKS=1` bypasses. Comment: "Keep this narrow: specs read some of docs/ and workers/." — [.githooks/pre-push:16-19, 23-30, 49-74](.githooks/pre-push)
- There is no CI on GitHub for tests: the pre-push hook is "the only gate before a merge". The 13 workflows in `.github/workflows/` are deploy/infra/backup/security-scan/stripe-sandbox; none runs `bin/check` or rspec. — [AGENTS.md "Hard rules"](AGENTS.md); *measured* `grep bin/check|rspec .github/workflows/*.yml` returns nothing.

**Post-merge safety net**
- A scheduled Claude session wakes hourly, runs `bin/main-watchdog` (= `bin/check --full` on `origin/main` if anything merged in the last 75 min), and on RED/FLAKY opens a `main-red` issue and spawns an Opus "fixer" session. "Being red for a short while is accepted; staying red is not." — [playbooks/main-watchdog.md:3, 17, 25-49, 126](playbooks/main-watchdog.md), [bin/main-watchdog:22-47](bin/main-watchdog)
- The watchdog re-runs failing examples alone; if they pass the verdict is FLAKY. — [bin/main-watchdog:63-71](bin/main-watchdog)
- Stated philosophy: "Speed from push to production matters more than catching everything first"; every merge auto-deploys in ~2 minutes. — [AGENTS.md "Tests" and "Git" step 6](AGENTS.md)
- Agents are told "The quick check only knows what it's told": if a change could break specs it wouldn't pick (shared helpers, a model half the suite uses), run those yourself. — [AGENTS.md "Tests"](AGENTS.md)

**Measured behaviour of the selector (simulation: each file changed alone, `related` = selected minus the 139 critical files)**

| Changed-file group | Files | Zero related specs | Hit mention cap | Median related | p90 | Max |
|---|---|---|---|---|---|---|
| app/models | 249 | 20 (8%) | 21 | 3 | 11 | 22 |
| app/services | 553 | 82 (15%) | 12 | 1 | 6 | 25 |
| app/controllers | 173 | 98 (57%) | 0 | 0 | 1 | 20 |
| app/sidekiq | 100 | 11 (11%) | 0 | 1 | 4 | 9 |
| app/blueprints | 200 | 0 | 0 | 8 | 9 | 15 |
| app/mailers | 10 | 0 | 3 | 2 | 7 | 7 |
| app/admin | 42 | 13 (31%) | 1 | 1 | 9 | 25 |
| lib/**/*.rb | 48 | 7 (15%) | 2 | 2 | 8 | 19 |
| app/views | 295 | 61 (21%) | 0 | 1 | 5 | 10 |
| app/javascript (300 sampled) | 300 | 0 | 0 | 31 | 31 | 32 |

- Models that hit the mention cap (so only name-matched specs run pre-push), with number of mentioning specs: `Gym` 320, `User` 177, `WebhookEvent` 171, `GymWallCreated` 157, `GymAdmin` 101, `FunnelEvent` 97, `Climb` 93, `TeamGuardianship` 79, `Notification` 74, `Team` 67, `Send` 59, `WallPhoto` 47, `ActiveUser` 44, `ClimbComment` 38, `GymSubscription` 38, `Ascent` 36, `SiteConfiguration` 31, `ActivityFeedItem` 30, `EmailSuppression` 30, `GymWall` 29, `ClimbAttempt` 26. (*measured*)
- Single-file examples (*measured*): `app/models/climb.rb` -> 1 related spec; `app/models/user.rb` -> 8; `app/controllers/api/climbs_controller.rb` -> 3; `app/controllers/application_controller.rb` -> 2; `app/models/application_record.rb` -> 3; `app/views/layouts/application.html.erb` -> 0; `db/schema.rb` -> 1; `config/routes.rb` -> 2; `config/sidekiq.yml`, `Dockerfile.ci`, `package.json` -> 0 related specs (package.json triggers tsc only); `config/locales/frontend/app/common/en.yml` -> 18 + locale JSON check; any `app/javascript` file -> the same ~31 `frontend_*`/`spec/javascript` specs + tsc.
- Any change to `spec/support/**` (24 files, 1,601 lines, including `model_factories.rb`) or `config/initializers/**` forces the full suite. (*measured*; rule at [lib/spec_selection.rb:33-34](lib/spec_selection.rb))

### Inferences
- Classes of change the quick check can miss (all follow from the rules above):
  1. **Hub models/services** past the 25-mention cap: a change to `Gym`, `User`, `Climb`, `Send`, `Notification`, `WebhookEvent` etc. runs only `<name>_spec.rb`/`<name>_*_spec.rb` plus critical specs; the 59-320 specs that mention them are skipped.
  2. **Transitive dependents**: a spec that exercises a class without naming it (request spec hitting a controller that calls a service that calls a model) is invisible. Mention matching only sees one hop, and only by literal constant name.
  3. **Controllers**: 57% of controller files select zero non-critical specs, because request specs describe URLs, not controller class names, and file naming often differs (e.g. `spec/requests/go_pay_spec.rb`).
  4. **Namespaced classes**: token is the bare basename (`Messages` for `app/services/teams/messages.rb`), so it can both over-match unrelated `Messages` mentions and under-match specs that are organised by folder.
  5. **Views/layouts/partials**: owner is the view's directory name only; shared layouts/partials select nothing.
  6. **Concerns, base classes, `lib/` helpers** used by many classes: only specs naming the concern.
  7. **Non-Ruby inputs** outside the folder rules: `config/*.yml` (except locales/i18n), `db/data/*.json`, `Dockerfile.ci`, `workers/`, `docs/` (the pre-push comment admits "specs read some of docs/ and workers/") select only specs that mention the file's basename.
  8. **Frontend behaviour**: no JS tests exist; a TS change runs tsc plus ~31 source-reading Ruby specs regardless of which TS file changed (coarse over-selection, low precision, but cheap: ~1.3s serial).
  9. **Spec-to-spec shared state / ordering** issues only surface in the full run (the watchdog has a FLAKY verdict for this).
- The selector is simultaneously **imprecise in the other direction**: 139 critical files (~47s serial of recorded time, 11% of the suite) run on every push even for an unrelated one-line change, and any TS change runs the same 31 specs.
- Because the base is the merge-base with `origin/main`, the selection is per-branch-diff, not per-commit; long branches accumulate selected specs.
- The header comment in `spec/critical_specs.txt:3` points to `docs/testing.md`, which does not exist in the tree (*measured*: `cat docs/testing.md` fails) — a stale reference.

### Gaps
- No historical data in the repo on how often the full run catches something the quick check missed (the `main-red` issues live on GitHub; not queried — read-only local investigation). This miss rate is the key number for judging whether more precise selection is worth it.
- Git history is shallow here (54 commits), so replaying the selector over historical PRs to get a real-world distribution of selected-spec counts was not attempted.

## Suite size and where the time goes

### Takeaway
906 spec files / ~8,300 examples / ~121k spec lines cover ~135k lines of app Ruby; the committed runtime log (687 files, stale) totals only **430 serial seconds**, i.e. under 2 minutes of pure example time across 4 cores, and it is extremely skewed: 6 files are 29% of the time, 25 files are half. The time problem is concentrated in a handful of seed/demo/outreach specs and fixed overheads, not in the breadth of the suite.

### Cited Findings

**Size (*measured* with `find`/`wc`/`grep`; example counts are `grep -cE '^\s*(it|specify|example|scenario)[ (]'`, so approximate — they miss generated/shared examples and one-liners written differently)**

| spec dir | spec files | ~examples | lines |
|---|---|---|---|
| spec/services | 353 | 2,953 | 42,367 |
| spec/requests | 265 | 3,446 | 52,490 |
| spec/models | 103 | 1,059 | 10,209 |
| spec/jobs | 55 | 281 | 4,714 |
| spec/lib | 45 | 236 | 3,616 |
| spec/mailers | 34 | 169 | 2,427 |
| spec/*.rb (top level; 27 are `frontend_*_spec.rb`) | 31 | 82 | 1,172 |
| spec/blueprints | 7 | 65 | 1,181 |
| spec/javascript | 5 | 5 | 97 |
| helpers 2, migrations 2, bin 1, config 1, db 1, stripe_sandbox 1 | 8 | 23 | 425 |
| **Total** | **906** | **~8,319** | 121,393 (all spec `.rb` incl. support) |

- Critical specs: 139 files (125 list lines), ~1,676 example lines. (*measured*)
- App Ruby: 1,337 files / 134,820 lines under `app/` — services 553 files / 76,189 lines; controllers 173 / 22,250; models 249 / 14,553; blueprints 200 / 9,738; sidekiq 100 / 4,657; admin 42 / 3,893; mailers 10 / 2,476; helpers 7 / 956. `lib/` 70 `.rb`/`.rake` files / 9,995 lines; `config/` 38 / 3,043; `db/migrate` 523 migrations. 295 view files. (*measured*)
- Frontend: 974 `.ts`/`.tsx` files / 210,462 lines in `app/javascript` (4 `.js`/`.jsx`). (*measured*)
- E2E: 63 Playwright `*.spec.ts` files with ~443 `test(` calls in `e2e/`. (*measured*)
- `spec/stripe_sandbox` is excluded unless `STRIPE_SANDBOX=1`. — [spec/rails_helper.rb:92-93](spec/rails_helper.rb)

**Recorded runtimes** — only one runtime log exists: the committed [spec/parallel_runtime_rspec.log](spec/parallel_runtime_rspec.log) (687 lines, `path:seconds`, written by `ParallelTests::RSpec::RuntimeLogger`; last commit touching it in this shallow history is 2026-12-09). `tmp/parallel_runtime_rspec.log` is absent in this checkout (`tmp/` holds only `.keep` and `pids/`). (*measured*)
- Staleness: 225 of 906 on-disk spec files (25%) have no entry; 6 entries point to files that no longer exist. Only 100 of the 139 critical files have a timing. (*measured*) The skill doc warns a stale log "splits the suite unevenly between the cores". — [.claude/skills/writing-specs/SKILL.md:10](.claude/skills/writing-specs/SKILL.md)
- Total recorded: **430.0 serial seconds** over 687 files; mean 0.63s, median 0.16s, p90 1.13s, p99 9.87s. (*measured*)
- Concentration: top 10 files = 37.0% of time, top 25 = 50.5%, top 50 = 61.8%, top 100 = 74.0%, top 200 = 86.7%. Files >10s: 6 (124.0s, 29%); >5s: 13 (174.9s, 41%); >1s: 79 (300.0s, 70%). 249 files take under 0.1s each (10.8s total). (*measured*)
- Slowest files (seconds): `spec/services/outreach/mail_loading_spec.rb` 49.3 (11.5% of all time alone); `spec/lib/outreach_demo_spec.rb` 19.1; `spec/lib/app_store_screenshot_seeds_spec.rb` 18.0; `spec/services/gym_media_spec.rb` 13.4; `spec/requests/api/teams/messages_spec.rb` 12.9; `spec/lib/production_boot_memory_spec.rb` 11.4; `spec/services/teams/dues_spec.rb` 9.9; `spec/requests/api/climbs_controller_spec.rb` 8.8; `spec/lib/dev_seeds_spec.rb` 8.7; `spec/requests/splash_controller_spec.rb` 7.6; then `requests/api/teams/{chat 5.5, dues 5.4, mock_comps 5.0, assignments 4.9, medical 4.5}`, `requests/omniauth_callbacks_spec.rb` 4.2. (*measured*)
- By directory (recorded files only): requests 158.6s (36.9%, 195 files); services 149.6s (34.8%, 253); lib 67.7s (15.7%, 33); models 21.5s (5.0%, 98); jobs 13.4s (3.1%); mailers 8.6s (2.0%); blueprints 7.5s (1.8%); everything else <1%. (*measured*)
- Critical specs: 46.9 serial seconds recorded for 100 of 139 files = 10.9% of recorded time; slowest are `requests/api/teams/medical_spec.rb` 4.5, `requests/omniauth_callbacks_spec.rb` 4.2, `requests/api/teams/teams_permissions_spec.rb` 2.5, `services/teams/deleted_account_purge_spec.rb` 2.2. (*measured*) Stated budget: "under ~15 s on 4 cores". — [spec/critical_specs.txt:9](spec/critical_specs.txt)
- Related-spec cost per single-file change is small: mean recorded serial seconds of the non-critical related set is 4.6s for a model, 2.3s for a service, 0.7s for a controller, 8.0s for a blueprint, 1.3s for a TS file. (*measured*, simulation; under-counts where files lack timings)

### Inferences
- 430 serial seconds / 4 processes is roughly 110s of example time if perfectly balanced; the documented full-check duration of 4-8 minutes (below) therefore implies that fixed overhead (image pull, container start, per-process Rails boot with eager load, schema check, tsc, i18n export) and imbalance from the stale log are a large share of the full run — but the log omits 25% of files, so true serial time is higher than 430s (unknown by how much; if the missing 225 files matched the mean it would be ~570s, which is an extrapolation, not a measurement).
- The critical set is 47s+ serial (39 files untimed), so ~12s+ on 4 cores of example time: it probably already meets or slightly exceeds its "~15 s on 4 cores" budget and is the floor for every quick check. Related specs typically add only a few seconds on top. So for a typical change, **the quick check's duration is dominated by the always-run critical set and fixed overhead, not by imprecise related-spec selection**; a more precise selector would mainly improve *recall* (catching what the heuristic misses), not speed, unless the critical set itself became selectable.
- Conversely, the full suite's cost is dominated by ~13 files (41%). Excluding or selecting those few seed/demo specs precisely would shorten a "run much more pre-push" strategy more than any general selection mechanism.
- Per-file granularity is the only timing data available; there is no per-example timing or profile (`--profile`) record.

### Gaps
- True current full-suite serial time and per-example timings: no fresh `tmp/parallel_runtime_rspec.log`, and the suite was not run (per constraints).
- Exact example count: would need `rspec --dry-run` in the dev image (Docker unavailable here); the ~8,319 figure is a grep approximation.

## How specs are run, fixed overhead, documented durations, and existing coverage/instrumentation

### Takeaway
Specs run inside a single long-lived dev container via `parallel_tests` (one process per core, 4 cores documented, YJIT on, runtime-balanced groups, one Postgres DB per process); documented durations are ~12s for one focused spec, ~30s for the quick check and 4-8 minutes for the full check. There is **no coverage tooling or per-test instrumentation of any kind** (no simplecov, no `Coverage`, no TracePoint, no test-prof), so a coverage-driven map would be built from scratch.

### Cited Findings
- `bin/docker-rspec` has three paths: no args -> `parallel_rspec spec --group-by runtime --runtime-log <log>` with `RuntimeLogger` writing `tmp/parallel_runtime_rspec.log.new` (kept only if >100 lines); `--parallel <files>` -> `parallel_rspec --group-by runtime` on those files (what the quick check uses); anything else -> plain single-process `bundle exec rspec "$@"`. — [bin/docker-rspec:39-56](bin/docker-rspec)
- "The full suite is CPU-bound, so it runs one process per core (more processes don't finish sooner), with YJIT on"; "YJIT makes the (CPU-bound) suite ~15% faster". Process count is `PARALLEL_TEST_PROCESSORS` or `nproc`. — [bin/docker-rspec:11-13, 31, 40](bin/docker-rspec)
- "4 CPU-bound cores". — [.claude/skills/writing-specs/SKILL.md:10](.claude/skills/writing-specs/SKILL.md)
- Each parallel process has its own DB (`postgres_test<TEST_ENV_NUMBER>`). — [config/database.yml:24-31](config/database.yml)
- Schema prep is skipped unless stale: each test DB stores the SHA1 of `db/schema.rb`; reload "takes ~5s". — [bin/docker-rspec:25-37](bin/docker-rspec)
- Runs are serialised machine-wide by a `flock` on `/tmp/crux-docker-rspec.lock` because all checkouts/worktrees share the container's test DBs: a second run waits for the first. — [bin/docker-rspec:58-71](bin/docker-rspec)
- `bin/docker-rspec` sets `CI=1`, and `config/environments/test.rb` sets `eager_load = ENV["CI"].present?`, so every spec process eager-loads the whole app (1,337 app files) at boot. — [bin/docker-rspec:74](bin/docker-rspec), [config/environments/test.rb:17](config/environments/test.rb)
- `rails_helper` requires every file in `spec/support/**` and calls `maintain_test_schema!`; uses transactional fixtures; no FactoryBot (hand-written `spec/support/model_factories.rb`); Sidekiq `fake!`. — [spec/rails_helper.rb:28, 33, 45](spec/rails_helper.rb), [.claude/skills/writing-specs/SKILL.md:8-9](.claude/skills/writing-specs/SKILL.md)
- `before_all` helper (pinned connection + transaction per example group) exists for expensive shared data; used in 15 spec files (*measured*). — [spec/support/before_all.rb:1-31](spec/support/before_all.rb)
- Container: image `ghcr.io/d12/climbing-app-ci:latest`; `bin/docker-dev` starts `dockerd` itself if needed and does `docker pull -q`. `bin/check` runs `bin/docker-dev true` first "so tsc and the suite don't both try to create it". — [bin/docker-dev:27, 48-51, 77](bin/docker-dev), [bin/check:94-95](bin/check)
- Documented durations: single spec via `bin/docker-rspec` "~12s"; `tsc --noEmit` "~15s" (incremental "~3s once warm" per bin/check:97); `bin/check` "~30s"; `bin/check --full` "several minutes". — [AGENTS.md "Tests"](AGENTS.md)
- Watchdog full run: "takes 4 to 8 minutes (it pulls the dev image and runs the full suite)"; fixer told `bin/check --full` is "about 5 to 8 minutes". — [playbooks/main-watchdog.md:17, 89](playbooks/main-watchdog.md)
- Test gems in the Gemfile: `rspec-rails`, `shoulda-matchers ~> 6.0`, `parallel_tests`; `bootsnap` present; Spring commented out. — [Gemfile:23, 28-31, 38-40](Gemfile)
- No coverage or instrumentation: `grep -rnE "simplecov|SimpleCov|Coverage\.|TracePoint|test-prof|TestProf|crystalball"` over `Gemfile`, `Gemfile.lock`, `spec/spec_helper.rb`, `spec/rails_helper.rb`, `spec/support`, `lib`, `bin`, `.github` returns nothing; no `knapsack`, `webmock`, `vcr`, `capybara`, `database_cleaner` in the Gemfile either. (*measured*) `.rspec` contains only `--require spec_helper`. — [.rspec:1](.rspec)

### Inferences
- With a documented ~12s for a single tiny spec whose own example time is typically 0.16s (median file), **roughly 12s of every invocation is fixed overhead** (docker exec, schema SHA check per DB, Rails boot + eager load + support files). For the quick check (~30s) that fixed cost — paid once per parallel process, concurrently — plus the ~12s critical set leaves only a few seconds attributable to "related" specs.
- Eager loading under `CI=1` matters for coverage-based selection: with `Coverage` in line/method mode, every app file is *loaded* by every test process, so a map must be built from executed lines/methods per example (or per spec file), not from "files loaded"; class-body-level code (associations, callbacks, scopes, constants) executes at boot and would not be attributed to any test.
- parallel_tests already distributes at file granularity and the committed log is file-level, so a per-spec-file coverage map (rather than per-example) is the granularity that fits the existing runner with least change.
- A natural place to generate a map is the hourly watchdog full run (it already runs the whole suite on `main` and persists a per-file artifact, the runtime log); nothing in the repo does this today.

### Gaps
- The fixed overhead of one tiny spec via `bin/docker-rspec` was **not measured**: Docker is not usable in this session (`docker ps` -> "failed to connect to the docker API at unix:///var/run/docker.sock ... no such file or directory"); starting dockerd and pulling the image is not a trivial sub-minute step, so it was skipped as instructed. The only figure is the documented "~12s".
- Breakdown of the 4-8 min full run between image pull, boot, examples, tsc and i18n export is not recorded anywhere in the repo.
- Number of cores in the cloud/watchdog environment is stated as 4 in the skill doc; not independently verified.

## Sorbet/RBS/Steep, JS test runner, and the Playwright e2e suite

### Takeaway
There is no Ruby type system (no Sorbet, RBS or Steep) and no JS unit-test runner; frontend safety is `tsc --noEmit` (with `strictNullChecks` off) plus Ruby specs that read the TS sources. A 63-file Playwright suite covers SPA navigation/state and a set of specific flows, takes ~2.5 minutes, runs on the host against a dev server, and is outside `bin/check` and the watchdog entirely.

### Cited Findings
- No `sorbet/`, `rbi/`, `sig/`, `Steepfile` or `.rubocop.yml` in the repo root; no sorbet/tapioca/steep/rbs gems in the Gemfile. (*measured* `ls` + `grep`) "No JS test runner, no RuboCop." — [AGENTS.md "Tests"](AGENTS.md)
- No `jest.config*`/`vitest.config*`; `package.json` has no test/lint scripts and no jest/vitest/mocha/eslint/testing-library deps; only `"typescript": "5.9.3"`. — [package.json:104](package.json)
- `tsconfig.json`: `strictNullChecks` is commented out, `skipLibCheck: true`, `moduleResolution: bundler`, excludes `e2e`, `workers`, `docs-site`. — [tsconfig.json:3-4, 10, 16, 21-29](tsconfig.json)
- "The bundlers transpile TypeScript without type-checking, so `tsc --noEmit` is what catches type errors; keep it at zero." — [AGENTS.md "Tests"](AGENTS.md)
- Frontend behaviour is guarded by Ruby specs that read sources (`spec/frontend_*_spec.rb`, 27 files measured), e.g. `frontend_translation_spec.rb` checks every `t("...")` key exists in every locale. — [.claude/skills/writing-specs/SKILL.md:14](.claude/skills/writing-specs/SKILL.md)
- `spec/javascript/` holds 5 Ruby specs that shell out to Node scripts (`*_test.mjs`, `gym_sync_lists_runner.cjs`) — the only place JS is executed under test in the RSpec suite. (*measured* directory listing: [spec/javascript/](spec/javascript))
- Playwright: `@playwright/test` 1.63.0, script `"test": "playwright test"`. — [e2e/package.json:7, 10](e2e/package.json)
- E2E coverage: SPA navigation in phone-sized Chromium — deep links, back/forward, tabs, page-state restore; plus flows such as offline support, image editor, climb lists/sort/filters, post climb, plans page/free-gym upgrade/trial banner, gym wizard/request/claim/settings permissions, competitions (climber and staff), team demo (only with `E2E_TEAM_DEMO=1`), pull-to-refresh, bottom clearance. `tests/urls.spec.ts` is plain unit tests with no browser. — [e2e/README.md:3, 23-63](e2e/README.md)
- How it runs: `bin/e2e` on the host (needs Node, installs its own `node_modules` and Chromium), builds packs unless `SKIP_WEBPACK=1` or unchanged, starts a server with `E2E_SERVER=1 RAILS_MAX_THREADS=5` on a dedicated `postgres_e2e` DB copied from a template each run; 1.5 workers per core, with `offline`, `server-switch` and `performance` projects at `--workers=1`. "~2½ min". Template rebuild "about a minute" when seeds/schema/`lib/`/`app/models`/`app/services`/initializers/`Gemfile.lock` change. — [.claude/skills/e2e-tests/SKILL.md:8, 17](.claude/skills/e2e-tests/SKILL.md), [bin/e2e:150-152, 186-198](bin/e2e), [e2e/README.md:5-13](e2e/README.md)
- "It isn't part of `bin/check` (it needs a browser and a server, ~2½ min), so run it yourself once your change to navigation ... is done"; "For a change to one area, run that area's files (the table in `e2e/README.md`)". — [.claude/skills/e2e-tests/SKILL.md:8](.claude/skills/e2e-tests/SKILL.md)

### Inferences
- E2E selection is fully manual (a human/agent reads a README table). Neither `bin/check --full` nor the watchdog runs `bin/e2e`, so e2e regressions have no automated gate at all — a bigger selection gap than anything in the RSpec heuristic.
- Without Sorbet/RBS there is no static call graph for Ruby; a static approach would rely on Zeitwerk constant-reference scanning (e.g. via a parser), which is name-based like the current grep but could follow transitive references.
- For TypeScript, a precise import graph is cheaply available from the compiler/bundler (974 files, ES modules, `moduleResolution: bundler`), but there are no JS tests to select; its use would be limited to choosing e2e files or the source-reading Ruby specs.

### Gaps
- Whether the Playwright suite is run on any schedule outside the repo (e.g. another scheduled Claude task) is not documented in the files read.
- Not checked: how many `spec/frontend_*_spec.rb` specs name specific TS files (which would let them be selected by path rather than all-or-nothing).

## How dynamic is the Ruby code (difficulty of static analysis)

### Takeaway
Explicit metaprogramming is rare for a 135k-line Rails app (single- or low-double-digit counts of `send`, `constantize`, `define_method`; zero `method_missing`/`class_eval`/`const_get`/`delegate`), and the code is organised as many small plain service objects. The indirection that would defeat static analysis is standard Rails: 541 associations, 310 scopes, 153 model callbacks, 176 controller filters, 91 Sidekiq enqueue sites, routing-to-controller dispatch, views and 200 blueprints.

### Cited Findings
(*measured*: `grep -rEc <pattern> app lib --include='*.rb'`, hits / files)
- `.send(` / bare `send(`: 13 hits in 11 files (some are likely the domain model `Send`, so an over-count); `public_send(`: 27 in 19 files.
- `constantize`: 8 in 8 files; `safe_constantize`: 0; `const_get`: 0.
- `define_method`: 9 in 8 files; `method_missing`: 0; `class_eval|instance_eval|module_eval`: 0; `instance_variable_get/set`: 7 in 4 files.
- `delegate `: 0; `.descendants|.subclasses`: 1.
- `respond_to?`: 109 in 61 files.
- Concerns: 14 files (4 in `app/models/concerns`, 149 lines; 10 in `app/controllers/concerns`, 643 lines); `included do` / `extend ActiveSupport::Concern`: 25 hits in 16 files.
- ActiveRecord callbacks (`before_/after_/around_` save/create/update/destroy/commit/validation/...): 153 in 63 files.
- Controller filters (`before_action` etc.): 176 in 86 files.
- Associations (`belongs_to/has_many/has_one/habtm`): 541 in 183 files; `scope`: 310 in 130 files.
- Sidekiq/ActiveJob enqueue (`perform_async|perform_in|perform_later`): 91 in 61 files; 100 job files in `app/sidekiq`.
- `Rails.cache`: 16 hits in 12 files.
- I18n lookups (`I18n.t(`/`t(`): 1,074 hits in 143 Ruby files — string-keyed dependency on YAML locale files.
- Structure: 553 service files (76k lines, 56% of app Ruby), 200 blueprints, 249 models. (*measured*)
- Zeitwerk autoloading with eager load in test under CI. — [config/environments/test.rb:12, 17](config/environments/test.rb)
- Side effects are stubbed in specs by constant name (`allow(WebhookEvent::Gym::ClimbActivated).to receive(:event_occured!)`; `GymWallCreated` mentioned by 157 specs), i.e. many specs name a class only to stub it. — [.claude/skills/writing-specs/SKILL.md:9](.claude/skills/writing-specs/SKILL.md)

### Inferences
- A constant-reference graph (parse each file, resolve referenced constants to files via Zeitwerk naming) would capture most service -> service/model edges in this codebase, because explicit dynamism is low and services are called by constant name. It would still miss: request spec -> route -> controller (needs the route table), controller -> view/partial rendering, model callbacks and association-driven loads, blueprint selection by view name, jobs enqueued by class name strings, locale YAML -> code, and data files.
- A static transitive graph would explode around hub models: `Gym` is named by 320 specs and `User` by 177 directly; transitively nearly every request/service spec would depend on them, so a static approach gives little reduction for changes to hub files — the same reason the current heuristic caps mentions at 25. Runtime (method/line-level) coverage is the only approach that could say *which* specs execute the changed lines of `gym.rb`.
- Mention-based matching over-counts specs that merely stub a class (e.g. `GymWallCreated`), which is part of why hub tokens exceed the cap.
- Non-Ruby inputs (locale YAML with 1,074 lookup sites, ERB views, JSON data under `db/data`, cron/schedule files, TS sources read by `frontend_*` specs) mean even a perfect Ruby coverage map needs file-read tracking or retained folder rules to be safe.

### Gaps
- Counts are regex-based and approximate (e.g. `send(` conflated with the `Send` model's usage; multi-line callbacks and lambdas not counted). No AST-level analysis was run.
- Number of route -> controller action mappings and how many controllers lack a same-named request spec was only inferred from the selector simulation (57% of controller files select zero non-critical specs), not from the route table.
