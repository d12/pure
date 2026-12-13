# Industry affected-test selection and test result caching (build systems, CI products) — as of December 2026

Research date: 2026-12-13. Provenance note for the writer: items marked **[fetched]** were read from the primary page; items marked **[search summary]** come from a search-result digest of the page and were not read in full, so exact wording and numbers deserve a second look before being quoted. Vendor claims are marked **[vendor]**.

## 1. Bazel, Buck2, Pants, Please: build-graph selection plus hermetic caching

### Takeaway
These systems skip a test only when the hash of everything the test *target* declares as input is unchanged; the guarantee is as good as the declarations and the sandbox, and the unit is a target (often a file or package of tests), never a test case. Database-backed tests are the standard hermeticity hole: the documented answer is to tag them `external` (never cached) or to make the database a declared, per-test-started input. Ruby support exists (bazel-contrib/rules_ruby, 0.x) with only a Rails *example*, not a production claim; I found no evidence that any of this is a sensible buy for a single Rails app.

### Cited Findings
- Bazel defines a hermetic test as one whose outcome depends only on declared source files, declared build products and resources the runner keeps constant; non-hermetic tests "do not give historically reproducible results". **[fetched]** — [Bazel test encyclopedia](https://bazel.build/reference/test-encyclopedia)
- The unit is the test target: "The whole test target (not individual methods or tests) is given a limited amount of time to run to completion"; pass/fail is the process exit code. **[fetched]** — [Bazel test encyclopedia](https://bazel.build/reference/test-encyclopedia)
- Tests may write only to `$TEST_TMPDIR`/`$TEST_UNDECLARED_OUTPUTS_DIR`, must not read stdin or undeclared env vars; current time, date and timezone are "unspecified" (TZ is set to UTC). Network is not forbidden outright (localhost must resolve). **[fetched]** — [Bazel test encyclopedia](https://bazel.build/reference/test-encyclopedia)
- The `external` tag means "the test has an external dependency, so test caching is disabled"; `exclusive` runs the test alone. **[fetched]** — [Bazel test encyclopedia](https://bazel.build/reference/test-encyclopedia)
- A test that talks to a running database risks a stale cached pass because Bazel cannot see changes in that outside state; `--nocache_test_results` forces a rerun; `local`-tagged or Docker-reliant tests run unsandboxed and need extra care. **[search summary]** — [VirtusLab Bazel Knowledge Hub, Test Caching](https://bazel.virtuslab.com/book/1~2~1/)
- Under the default `--cache_test_results=auto`, passes are cached and prior failures trigger a rerun (third-party write-up, Oct 2026; the VirtusLab page is ambiguous on this). **[search summary]** — [Hermetiq blog](https://www.hermetiq.com/blog/bazel-change-validation); ambiguous in [VirtusLab](https://bazel.virtuslab.com/book/1~2~1/)
- Real 2026 pattern A: a Go project tags its acceptance/integration suites `external` so they are never cached, and adds a static check that fails on unrecorded hermeticity findings. **[search summary]** — [gastownhall/gascity PR #6996](https://github.com/gastownhall/gascity/pull/6996)
- Real 2026 pattern B: the opposite, forcing every test onto an offline harness with declared inputs and no host PATH. **[search summary]** — [devhusdk/rules_dx issue #10908](https://github.com/devhusdk/rules_dx/issues/10908)
- Uber computes affected targets by diffing per-target hashes of the build graph before and after a commit ("Changed Targets Calculation"); the calculation cost about five minutes per change at the time, and above roughly 10,000 affected targets a change is treated as a "big change". **[search summary]** — [Uber: How We Halved Go Monorepo CI Build Time](https://www.uber.com/us/en/blog/how-we-halved-go-monorepo-ci-build-time/); [Uber: Building Uber's Go Monorepo with Bazel](https://www.uber.com/us/en/blog/go-monorepo-bazel/)
- Dropbox uses `bazel query` on the dependency graph to find tests a commit could touch; unaffected tests inherit their status from the previous commit; runs are rolled up per time window and failures bisected by Athena (posts from 2019). **[search summary]** — [Dropbox: CI and deployment with Bazel](https://dropbox.tech/infrastructure/continuous-integration-and-deployment-with-bazel); [Dropbox: Athena](https://dropbox.tech/infrastructure/athena-our-automated-build-health-management-system)
- Airbnb's JVM migration to Bazel took 4.5 years (build CSAT 38% to 68%; 3-5x faster local builds/tests; pre-migration p90 pre-merge CI was 35 min in 2021). Post dated Sep 17, 2025. **[search summary]** — [Airbnb: Migrating Airbnb's JVM Monorepo to Bazel](https://airbnb.tech/infrastructure/migrating-airbnbs-jvm-monorepo-to-bazel/)
- Airbnb web monorepo (11M+ lines, started 2021): Jest 42% faster incrementally, 29% overall; TypeScript checking 34% faster (aggregator summary of the Airbnb post). **[search summary]** — [mirror: Adopting Bazel for Web at Scale](https://www.engineering.fyi/article/adopting-bazel-for-web-at-scale)
- rules_ruby (bazel-contrib): latest BCR version 0.26.0, tested on Bazel 7.x/8.x; `rb_test(name, deps, srcs, data, ...)` wraps `rb_binary` and can run rspec via a Bundler binstub; release notes include "add Rails example with Bazel integration" (PR #258). Nothing found claiming Rails production readiness. **[search summary]** — [BCR rules_ruby](https://registry.bazel.build/modules/rules_ruby); [rules_ruby docs/rules.md](https://github.com/bazel-contrib/rules_ruby/blob/main/docs/rules.md); [rules_ruby releases](https://github.com/bazel-contrib/rules_ruby/releases)
- The older bazelruby/rules_ruby calls itself 2-3 years behind Bazel and points to bazel-contrib; its (old) readiness table rated medium Rails apps "Wait" and complex Rails monoliths "Not Ready". coinbase/rules_ruby is still "Work in progress". **[search summary]** — [bazelruby/rules_ruby](https://github.com/bazelruby/rules_ruby); [coinbase/rules_ruby](https://github.com/coinbase/rules_ruby)
- A RubyKaigi 2025 talk "Bazel for Ruby" (Alex Rodionov, rules_ruby maintainer) covers Rails, RSpec and RuboCop integration. **[search summary]** — [rubyevents.org](https://www.rubyevents.org/talks/bazel-for-ruby)
- rules_js: `rules_js@4.0.0-alpha.0` was published to BCR on 2026-11-07, dropping the `aspect_` prefix ahead of a planned move into bazel-contrib; identical to aspect_rules_js 3.6.0 apart from the name; built around pnpm; the older rules_nodejs is unmaintained. **[search summary]** — [BCR PR #11630](https://github.com/bazelbuild/bazel-central-registry/pull/11630); [aspect-build/rules_js](https://github.com/aspect-build/rules_js)
- Pants documents two CI strategies: (1) `--changed-since=origin/main` for lint, plus `--changed-dependents=transitive` for `check test`, because a test's result can change with anything it depends on; (2) no change detection, run everything and let caching skip unchanged work. It suggests falling back to (2) when `pants.toml` changes. **[search summary]** — [Pants: Using Pants in CI](https://www.pantsbuild.org/stable/docs/using-pants/using-pants-in-ci)
- Pants caveat: editing one lockfile/requirements entry marks every consumer of any third-party dependency as changed, transitively. **[search summary]** — [Pants: Advanced target selection](https://www.pantsbuild.org/stable/docs/using-pants/advanced-target-selection)
- Pants infers per-file dependencies from imports (per-file targets), so invalidation is file-level without hand-written BUILD deps; a cached test result stays valid until the package or anything in its transitive deps changes. **[search summary]** — [Pants issue #10423](https://github.com/pantsbuild/pants/issues/10423); [Pants 2.8 blog](https://www.pantsbuild.org/blog/2021/11/10/golang-support-pants-28)
- Independent small-team report (Python, 2025): inference alone cut triggered tests about 30% per changed file; after debugging unexpected dependency chains, 70%. **[search summary]** — [tkbadamdorj blog](https://tkbadamdorj.github.io/blog/2025/pants/)

### Inferences
- "Provably correct" is conditional: correctness is proved relative to declared inputs. Anything undeclared (a shared Postgres, the clock, the network, env vars) is outside the proof, which is why the docs define hermeticity so strictly and offer `external` as the escape.
- For a Rails request/model spec suite, almost every spec needs the database and boots the whole app (`rails_helper`, eager/auto-loading). In build-graph terms each spec's declared inputs would be "the whole app plus schema", so nearly every change invalidates nearly every target. Build-graph selection gives little here unless the app is split into packages with explicit boundaries; the fine-grained wins in Rails come from runtime tracing (section 2), not static graphs.
- Pants has no Ruby backend that I could find evidence for in these results, and its file-level inference relies on static imports, which Ruby/Rails autoloading does not have.
- Adoption cost signal: the public migrations are multi-year efforts by dedicated teams (Airbnb 4.5 years for JVM). Nothing found suggests a one-person team should adopt Bazel for a single Rails app.

### Gaps
- Buck2 and Please: no sources retrieved in this pass; nothing here should be cited for them. (Uber's posts mention Buck's `buck targets --show-target-hash` for the same hash-diff technique: [Uber Go monorepo post](https://www.uber.com/us/en/blog/go-monorepo-bazel/).)
- No primary source found describing a Rails app running database-backed RSpec under Bazel with caching, nor a ruleset that starts Postgres hermetically per test (e.g. rules_itest was suggested by search but not verified).
- No source quantifying rules_ruby/rules_js migration effort or Aspect Workflows pricing.
- Bazel's remote-caching docs and `bazel query rdeps` docs were not fetched directly; the mechanics above are supported by the Uber/Dropbox posts rather than bazel.build pages.

## 2. What large companies publicly report (Google, Meta, Uber, Stripe, Shopify, GitLab, Dropbox, Airbnb)

### Takeaway
Two families exist: build-graph selection (Google, Uber, Dropbox; coarse, safe, target-level) and runtime-trace or ML selection (Stripe, Shopify, GitLab, Meta; finer, with a measured miss rate). Every one that publishes safety numbers also keeps a full-suite run somewhere after the selection (on deploy, on approval, or periodically post-submit). The Ruby cases are the directly relevant ones: Stripe runs about 5% of tests per build (median 0.5%); Shopify selected about 60% on average and missed 0.06%.

### Cited Findings
**Stripe (Ruby, published 2026-04-09) [fetched]** — [Stripe: Selective Test Execution](https://stripe.dev/blog/selective-test-execution-at-stripe-fast-ci-for-a-50m-line-ruby-monorepo)
- About 50M lines of Ruby, ~100,000 test files, ~1.2M test units, ~50,000 builds/week; a sequential full run would take about four months.
- Average ~5% of the Ruby suite runs per build, median 0.5%; compute under 10% of "run everything".
- Mechanism is runtime tracing, not static analysis: a C++ `file_access_interceptor` loaded with `LD_PRELOAD` intercepts `open` calls (including in child processes) and attributes each opened file to the current test scope. The index is a roaring bitmap from file to dependent tests; change detection hashes a file inventory with hashdeep (covers generated files git does not).
- Granularity: test *file*, not test case.
- Because it tracks file opens, non-Ruby inputs (config, fixtures, templates, generated artifacts) are captured.
- Files opened in the root scope (preloaded shared code) are global dependencies: changing them triggers many or all tests.
- "Mandatory tests" always run: tests that glob directories or discover files (a new file has no access record), mostly codebase-health/lint tests. Previously failing tests always rerun.
- The post gives no miss rate, does not say whether a full suite still runs post-merge, and does not discuss DB schema.

**Shopify (Rails monolith, published 2020-06-11) [fetched]** — [Shopify: Spark Joy by Running Fewer Tests](https://shopify.engineering/spark-joy-by-running-fewer-tests)
- 150,000+ tests, growing 20-30%/year, 30-40 minutes across hundreds of containers.
- Dynamic analysis (Rotoscope / TracePoint call graphs) builds a file-to-tests map; granularity is file-level.
- Overall selection rate about 60% of tests; about 40% of builds ran under 20% of tests; compute saved about 25%, partly offset by the cost of generating the mapping on every deployed commit.
- Failure recall 99.94%: over two months and 8,360 merged commits, five consistently failing tests reached main; about 0.06% of PRs with failing tests were merged.
- Defeaters named: non-Ruby files (YAML/JSON are not in call graphs; they patched the I18n backend to trace translation YAML), metaprogramming (handled with path glob rules, discouraged via Sorbet/linters), and mapping staleness (generated asynchronously on deployed commits, so it lags main).
- Fallbacks: changes to untraced files trigger every test; the full suite runs asynchronously on every deploy and failing tests are auto-disabled with owners notified; developers request the full suite on under 2% of PRs.
- I found no source on whether Shopify still runs this system in 2026.

**GitLab (Rails monolith, RSpec + Jest; current docs) [search summary]** — [GitLab: Pipelines for the GitLab project](https://docs.gitlab.com/development/pipelines/); [GitLab testing strategy](https://docs.gitlab.com/development/testing_guide/testing_strategy/)
- Before approval, merge request pipelines run only a predicted subset of RSpec and Jest ("predictive tests"); the full suites run once the MR is approved (Tier 2+).
- RSpec selection uses the `test_file_finder` gem plus Crystalball (coverage-trace mapping) and a static `tests.yml` mapping for cases dynamic mapping misses.
- Full RSpec is forced by the `pipeline:run-all-rspec` label, automation-authored MRs, and CI config changes (list from an older mirror of the docs).
- Selection and splitting are separate concerns in their pipeline: the predicted list is computed first, then Knapsack data sizes the jobs. — [GitLab MR 112324](https://gitlab.com/gitlab-org/gitlab/-/merge_requests/112324)

**Another large Rails monolith (Rails World 2026 talk, Ryan Sherlock; company not named in the snippet) [search summary]** — [Superails write-up](https://blog.superails.com/rails-world-2026-shipping-is-your-heartbeat-rails-in-the-agentic-era)
- 15-year-old, ~5M-line Rails monolith using Shopify's Rotoscope gem for selection: roughly 7.5 min down to under 3 min at about 5% of the compute; guardrails are always-run specs, directories that trigger the whole suite, and a full run before production. Secondary write-up of a talk; treat numbers as unverified.

**Meta (ML, published 2018-11-21) [search summary]** — [Meta: Predictive test selection](https://engineering.fb.com/2018/11/21/developer-tools/predictive-test-selection/); paper [arXiv:1810.05286](https://arxiv.org/abs/1810.05286)
- A gradient-boosted decision tree trained on historical test outcomes ranks the tests that the build dependency graph already selects as dependent on the change.
- Reported: catches 99.9%+ of faulty changes and 95%+ of individual test failures while running about one-third of the dependent tests; testing infrastructure cost halved.

**Google TAP [search summary]** — [Memon et al., Taming Google-Scale Continuous Testing, ICSE-SEIP 2017 (PDF)](https://huang.isis.vanderbilt.edu/cs8395/paper/google-testing-icse-seip-17.pdf); [Assessing Transition-based Test Selection Algorithms at Google, ICSE-SEIP 2019 (PDF)](https://mpapad.github.io/publications/pdfs/ICSE-SEIP2019.pdf); [Speculative Testing at Google with Transition Prediction, ICST 2025](https://hackthology.com/speculative-testing-at-google-with-transition-prediction.html)
- A test target is "affected" if a changed file is in the transitive closure of its dependencies in the build graph; one target can hold several test classes/methods and is the unit of selection.
- The 2017 study covers ~5.5M affected tests and 4B+ outcomes.
- The 2025 paper calls build-graph dependence coarse (package-level), says per-change Postsubmit runs are gone, and describes a periodic "Comprehensive Testing Cycle" that runs everything affected since the previous cycle as compute allows.

**Uber [search summary]** — [Slashing CI Costs at Uber](https://www.uber.com/gh/en/blog/slashing-ci-costs-at-uber/); [Bypassing Large Diffs in SubmitQueue](https://www.uber.com/es/en/blog/bypassing-large-diffs-in-submitqueue/)
- Changed targets are defined by target-hash change; a TargetAnalyzer service computes them for both Buck and Bazel monorepos. Reported 53% less CI resource use and 37% shorter waits from SubmitQueue work (this is merge-queue scheduling built on changed targets, not test selection alone).

**Dropbox, Airbnb** — see section 1 (build-graph selection via `bazel query`; Airbnb publishes build-speed, not selection, numbers).

### Inferences
- The two Ruby giants both rejected static analysis for Ruby and went to runtime tracing at test-*file* granularity; Shopify says explicitly that dynamic typing rules out a static graph.
- Selection share varies enormously with codebase shape: Stripe 5% average vs Shopify 60% average. Stripe's much better figure plausibly reflects a strongly modular 50M-line codebase where most tests touch a tiny fraction of files; a small monolith where most specs load the same models will look more like Shopify (or worse).
- Open-file tracing (Stripe) closes the "non-Ruby files" hole that call-graph and coverage tracing (Shopify, Datadog, Crystalball) leave open, at the cost of a native interceptor.
- Stripe-inspired open-source tools already exist for small users: [qltysh/stet](https://github.com/qltysh/stet) (Ruby/Minitest, pytest, Bun; traced file opens) and [virtual360-io/selective_tests](https://github.com/virtual360-io/selective_tests) (Minitest, stdlib Coverage). Neither was verified for RSpec support. **[search summary]**

### Gaps
- No published miss rate from Stripe, Google (for build-graph selection, which is safe by construction modulo undeclared deps), Uber or Dropbox.
- No current (post-2020) statement from Shopify about its selection system.
- No first-party Airbnb numbers on affected-test selection specifically.

## 3. JS monorepo tools: Nx, Turborepo, Rush, moon

### Takeaway
These select at project/package level from a workspace graph, so in a single-package app they are all-or-nothing; the one exception found is Nx 24's task-level `affected`, which checks changed files against each task's declared inputs. None provides test-file-level selection inside one package.

### Cited Findings
- Nx classic `affected`: diff base/head, map files to projects, walk the project graph for dependents, run the target on that set. Through Nx 23, one changed project meant all its tasks and all dependents' tasks ran. **[search summary]** — [Nx docs: Run Only Tasks Affected by a PR](https://nx.dev/docs/features/ci-features/affected)
- Nx 24 makes that the legacy mode and selects per *task*: a task is affected when a changed file is among its inputs (example: a spec-file change runs `ui:test` but skips `ui:build`). Migrated workspaces keep old behaviour via `affected.legacy: true`. **[search summary]** — [Nx docs](https://nx.dev/docs/features/ci-features/affected)
- Turborepo `--affected` is package-level (shorthand for `--filter=...[main...HEAD]` per a third-party comparison); with shallow clones it falls back to treating every package as changed. **[search summary, third-party]** — [sevydevy](https://www.sevydevy.com/learn/monorepo-build-systems); [oneuptime](https://oneuptime.com/blog/post/2026-07-28-monorepo-only-affected-builds/view)
- Third-party guidance: in a monolith or over-connected graph nearly everything is "affected" on each change; an affected set that regularly covers 80%+ of packages signals an over-connected graph. **[search summary, third-party]** — [oneuptime](https://oneuptime.com/blog/post/2026-07-28-monorepo-only-affected-builds/view)
- Third-party sources disagree on whether the Nx graph comes from import analysis or only from declared config; several 2026 posts still describe Nx affected as purely project-level, contradicting current Nx docs. **[search summary]** — [Nx docs](https://nx.dev/docs/features/ci-features/affected) vs [geekworkbench](https://geekworkbench.com/blog/technical/monorepo-tools-nx-turborepo/)

### Inferences
- For one Rails app with one `app/javascript` package and no JS test runner, these tools have nothing to select between. Their caching could at most skip `tsc` or a bundle build when no input file changed, which a file-glob check already does.
- Task-level inputs (Nx 24, Turborepo task hashing) are the same idea as "skip the check when none of its declared input globs changed"; that idea is cheap to replicate without adopting the tool.

### Gaps
- Rush and moon: no sources retrieved; do not cite. Official Turborepo docs page for `--affected` was not retrieved (third-party descriptions only).

## 4. Commercial / SaaS test impact analysis

### Takeaway
For Ruby/RSpec the real options are Datadog Test Impact Analysis (per-test coverage, about $20/committer/month, selection at test level by changed *files*) and CircleCI Smarter Testing (coverage-based, RSpec plugin, beta/preview, CircleCI only); CloudBees Smart Tests (Launchable) does ML-based subsetting with RSpec support and unpublished pricing. Develocity PTS is Gradle/Maven only, Azure TIA is .NET Framework only, and Knapsack Pro and Buildkite Test Engine split tests rather than select them.

### Cited Findings
**Datadog Test Impact Analysis (formerly Intelligent Test Runner)**
- Supported languages: .NET, Java, JavaScript, Python, Swift, Ruby, Go. Ruby needs datadog-ci 1.0+, Ruby 2.7+, RSpec 3+/Minitest 5+/Cucumber 3+. **[search summary]** — [Datadog docs: TIA setup](https://docs.datadoghq.com/tests/test_impact_analysis/setup/); [Ruby setup](https://docs.datadoghq.com/tests/test_impact_analysis/setup/ruby/)
- How: per-test code coverage maps each test to the source files it executed; a test is skipped when none of those files changed. Tests/describe blocks can be marked `datadog_itr_unskippable: true`; "tracked files" force a full run when changed; branches (e.g. default) can be excluded from skipping. **[search summary]** — [Datadog TIA docs](https://docs.datadoghq.com/tests/test_impact_analysis/); [Ruby setup](https://docs.datadoghq.com/tests/test_impact_analysis/setup/ruby/)
- Ruby limits (docs): fixtures, YAML config, i18n and other non-Ruby data files are not covered, so an affected test may be wrongly skipped; workaround "custom impacted files" since datadog-ci 1.36.0. Ruby lacks coverage backfilling. **[search summary]** — [Ruby setup](https://docs.datadoghq.com/tests/test_impact_analysis/setup/ruby/)
- Engineering detail (2024-11-01) **[fetched, vendor]**: a native C extension hooks Ruby VM `line` events; overhead 25% median (up to 70%) on rubocop's 20,000+ test suite, vs ~300% for stdlib `Coverage` and ~200% (up to 400%) for TracePoint prototypes. Allocation tracing records instantiated classes so "code-less" Active Record models count. Tracking is within one Ruby process (no spawned processes or external services). The "saves 50%" headline is not backed by a benchmark in the post. — [Datadog: How we built a Ruby library that saves 50% in testing time](https://www.datadoghq.com/blog/engineering/ruby-test-impact-analysis/)
- Pricing: Test Optimization is $20/committer/month annual, $24 monthly, $29 on-demand; Test Impact Analysis is listed in the tier's features; a committer is someone with 3+ commits in the month; 1M test spans per committer included, $3 per extra million. **[search summary]** — [Datadog pricing](https://www.datadoghq.com/pricing/); [Datadog price list](https://www.datadoghq.com/pricing/list/). Third-party pages conflict ($8/$12 and $39 figures appear in [Obsium](https://obsium.io/blog/datadog-pricing-explained/) and [TestDino](https://testdino.com/reviews/datadog-test-optimization-review/), likely errors).

**CircleCI Smarter Testing**
- Two phases: a coverage-instrumented analysis run maps "test atoms" to source files; later runs execute only atoms touched by the change. Change detection uses stored file-content hashes. First-party RSpec coverage plugin (also Vitest, Mocha, Cypress, pytest). Billed per test atom discovered, with a free monthly allowance; exact rates not found. Beta for all Cloud customers; setup docs still say "preview". **[search summary, vendor]** — [CircleCI docs overview](https://circleci.com/docs/guides/test/smarter-testing-overview/); [TIA setup](https://circleci.com/docs/guides/test/set-up-test-impact-analysis); [blog](https://circleci.com/blog/run-fewer-tests-speed-up-ci-smarter-testing/)
- Rails caveat stated in sources: with eager loading every file maps to every test, wiping out the benefit; lint and type checks must still run on every commit because code not executed in a test is invisible to coverage. **[search summary]** — [CircleCI blog](https://circleci.com/blog/run-fewer-tests-speed-up-ci-smarter-testing/); [demo repo](https://github.com/CIRCLECI-GWP/smarter-testing-demo); real Rails use: [avitus/Memverse PR #425](https://github.com/avitus/Memverse/pull/425)

**CloudBees Smart Tests (formerly Launchable; acquired Aug 2024, renamed by Mar 2025)**
- Predictive Test Selection from historical execution data (ML), delivered as a CLI that returns a subset; RSpec is among supported runners. Needs accumulated run history. Free $0 plan on GitHub Marketplace; no official public price list found; one unverified third-party figure of $99/month entry tier; one reviewer sees little payoff for suites under 10 minutes. **[search summary; pricing unverified]** — [CloudBees docs](https://docs.cloudbees.com/docs/cloudbees-smart-tests/latest/send-data-to-smart-tests/subset/smart-tests-extension-for-VS-code); [GitHub Marketplace](https://github.com/marketplace/launchable-app); [CloudBees blog](https://www.cloudbees.com/blog/ai-augmented-QA-customers); [StackPick review](https://stackpick.net/tools/launchable/)

**Gradle Develocity Predictive Test Selection**
- ML model trained on Build Scan data; Gradle and Maven only; three selection profiles; a Simulator replays history to estimate savings and missed failures before enabling. **[search summary, vendor]** — [Develocity docs 2026.4](https://docs.develocity.ai/2026.4/using-develocity/predictive-test-selection/)
- Independent customer report: Jamf saved 66% of unit-test and 54% of integration-test serial time over 28 days (273 of 469 days). Vendor claims 99%+ of breaking changes caught; release 2023.4 claimed 49% fewer missed failures on the standard profile. — [Jamf Engineering](https://medium.com/jamf-engineering/build-and-test-acceleration-with-gradle-enterprise-37ac7a4599d9); [Develocity product page (vendor)](https://develocity.ai/product/predictive-test-selection/); [Develocity 2023.4 blog (vendor)](https://develocity.ai/blog/develocity-2023.4-boosts-toolchain-reliability-and-test-performance-scalability/)

**Azure Pipelines Test Impact Analysis**
- Option of the VSTest v2 task (`runOnlyImpactedTests`); managed code on a single machine only. Not supported: .NET Core, UWP, data-driven tests, multi-machine topologies, adapter-level parallelism. A change to HTML/CSS triggers a full run; a setting forces the full suite every N builds. **[search summary]** — [Microsoft Learn: Use Test Impact Analysis](https://learn.microsoft.com/en-us/azure/devops/pipelines/test/test-impact-analysis?view=azure-devops); [VSTest@2 reference](https://learn.microsoft.com/en-us/azure/devops/pipelines/tasks/reference/vstest-v2?view=azure-pipelines)

**Buildkite Test Engine, Knapsack Pro**
- Buildkite Test Engine: the retrieved sources describe timing-based test splitting (bktec) and flaky-test management, not change-based selection; RSpec collector is first-party. Third-party pricing: $30/user/month plus $0.10 per managed test/month beyond 250 free. All from competitor/third-party pages. **[search summary, third-party]** — [Trunk comparison](https://trunk.io/compare/trunk-vs-buildkite); [TestDino comparison](https://testdino.com/compare/buildkite-test-engine-vs-testdino)
- Knapsack Pro describes itself purely as timing-based parallel splitting (queue mode, fallback mode, example-level splitting); no selection. **[search summary]** — [RubyGems knapsack_pro](https://rubygems.org/gems/knapsack_pro/versions/9.2.2)

### Inferences
- For a one-person team, Datadog would cost roughly $20-29/month (one committer; AI agents committing under the same author email count as one) and is the only turnkey RSpec option with per-test coverage that is CI-agnostic. But it selects by changed files against a git diff in CI; this project gates on a local pre-push hook with no GitHub CI, so the fit is uncertain.
- Coverage-based products share the Shopify defeaters: non-Ruby inputs, spawned processes, and anything loaded at boot. All of them answer with the same two knobs: "tracked files force a full run" and "unskippable tests".
- ML-based products (Launchable, Develocity, Meta-style) need failure history at volume; a tiny team with few failures has little signal to learn from.

### Gaps
- Trunk: no evidence found of a test-selection product (only flaky tests / merge queue comparison pages surfaced). Not verified either way.
- Buildkite's own docs/pricing pages were not retrieved; whether Test Engine has any selection feature in late 2026 is unconfirmed.
- No independent (non-vendor) savings or miss-rate numbers for Datadog TIA, CircleCI Smarter Testing or CloudBees Smart Tests.
- CircleCI per-atom rate and free allowance size not found. Azure TIA deprecation status not checked.

## 5. General lessons: typical savings, what defeats selection, where the full suite still runs

### Takeaway
Reported cuts range from about 25% of compute (Shopify) to 90%+ (Stripe), with 50-66% the common vendor/customer range; the spread is driven by how modular the code is, not by the tool. Every published system has an explicit list of "run everything" triggers and keeps a full-suite backstop after merge, on approval, on deploy or on a schedule.

### Cited Findings
- Savings spread: Stripe <10% of full compute, ~5% of tests on average — [Stripe](https://stripe.dev/blog/selective-test-execution-at-stripe-fast-ci-for-a-50m-line-ruby-monorepo); Shopify ~60% of tests selected, ~25% compute saved — [Shopify](https://shopify.engineering/spark-joy-by-running-fewer-tests); Meta one-third of dependent tests, infra cost halved — [Meta](https://engineering.fb.com/2018/11/21/developer-tools/predictive-test-selection/); Jamf 54-66% of test time — [Jamf](https://medium.com/jamf-engineering/build-and-test-acceleration-with-gradle-enterprise-37ac7a4599d9); Pants small-team report 70% fewer triggered tests — [blog](https://tkbadamdorj.github.io/blog/2025/pants/).
- Published miss rates: Shopify 0.06% of PRs with failing tests merged (99.94% recall) — [Shopify](https://shopify.engineering/spark-joy-by-running-fewer-tests); Meta <0.1% of faulty changes missed, <5% of individual failures missed — [Meta](https://engineering.fb.com/2018/11/21/developer-tools/predictive-test-selection/).
- Classes of change that defeat or widen selection, with who reports them:
  - Non-code data files (YAML, JSON, i18n, fixtures): Shopify, Datadog — [Shopify](https://shopify.engineering/spark-joy-by-running-fewer-tests); [Datadog Ruby setup](https://docs.datadoghq.com/tests/test_impact_analysis/setup/ruby/)
  - Preloaded/global code (boot-time files, shared primitives): Stripe treats root-scope files as global deps — [Stripe](https://stripe.dev/blog/selective-test-execution-at-stripe-fast-ci-for-a-50m-line-ruby-monorepo); eager loading in Rails maps everything to everything — [CircleCI](https://circleci.com/blog/run-fewer-tests-speed-up-ci-smarter-testing/)
  - Newly added files and directory globs (no prior trace): Stripe "mandatory tests" — [Stripe](https://stripe.dev/blog/selective-test-execution-at-stripe-fast-ci-for-a-50m-line-ruby-monorepo)
  - Metaprogramming / dynamic dispatch: Shopify — [Shopify](https://shopify.engineering/spark-joy-by-running-fewer-tests)
  - DB migrations and fixtures: Datadog recommends listing them as tracked files that force a full run — [Datadog blog](https://www.datadoghq.com/blog/engineering/ruby-test-impact-analysis/)
  - Lockfile / third-party dependency changes: Pants marks every third-party consumer changed — [Pants](https://www.pantsbuild.org/stable/docs/using-pants/advanced-target-selection)
  - Build/CI config changes: GitLab forces full RSpec; Pants suggests full run on `pants.toml` — [GitLab](https://docs.gitlab.com/development/pipelines/); [Pants](https://www.pantsbuild.org/stable/docs/using-pants/using-pants-in-ci)
  - External state (databases, services, time): invisible to Bazel caching; `external` tag — [Bazel](https://bazel.build/reference/test-encyclopedia)
  - Stale mapping (map lags main): Shopify adds tests touched since the last mapping — [Shopify](https://shopify.engineering/spark-joy-by-running-fewer-tests)
  - Out-of-process work: Datadog tracks one Ruby process only; Stripe follows child processes — [Datadog blog](https://www.datadoghq.com/blog/engineering/ruby-test-impact-analysis/); [Stripe](https://stripe.dev/blog/selective-test-execution-at-stripe-fast-ci-for-a-50m-line-ruby-monorepo)
- Where the full suite still runs: Shopify asynchronously on every deploy, auto-disabling failures — [Shopify](https://shopify.engineering/spark-joy-by-running-fewer-tests); GitLab once the MR is approved — [GitLab](https://docs.gitlab.com/development/pipelines/); Google a periodic comprehensive post-submit cycle — [ICST 2025](https://hackthology.com/speculative-testing-at-google-with-transition-prediction.html); Azure TIA a full run every N builds — [Microsoft Learn](https://learn.microsoft.com/en-us/azure/devops/pipelines/test/test-impact-analysis?view=azure-devops); Datadog lets the default branch be excluded from skipping — [Datadog TIA docs](https://docs.datadoghq.com/tests/test_impact_analysis/).
- Always-run sets are standard alongside selection: Stripe mandatory tests and previously failing tests; the Rails World 2026 monolith's always-run specs and full-suite directories — [Stripe](https://stripe.dev/blog/selective-test-execution-at-stripe-fast-ci-for-a-50m-line-ruby-monorepo); [Superails write-up](https://blog.superails.com/rails-world-2026-shipping-is-your-heartbeat-rails-in-the-agentic-era)

### Inferences
- The industry-standard shape is: selected tests before merge + an always-run critical set + explicit "full run" path triggers + a full suite after merge. This project's existing two-tier design (quick check with critical specs and related specs pre-push; hourly full suite on `main` with an auto-fixer) already matches that shape; what the big Ruby shops add is a *traced* file-to-spec map instead of a hand-told one.
- For a single Rails + React monolith run by one person, build systems (Bazel/Buck2/Pants) and JS monorepo tools are poor fits: they need package boundaries the app does not have, and their Ruby support is immature. The realistic options are (a) a per-spec-file runtime trace map in the Stripe/Shopify/GitLab-Crystalball style, home-grown or via a small gem, or (b) Datadog TIA at about $20-29/month.
- Expect savings nearer Shopify's (tens of percent) than Stripe's (95%) in a small monolith where most request specs exercise the same core models; the larger practical win is precision of the "related specs" set, not raw compute.
- Tracing overhead matters for how often the map can be refreshed: 25% (Datadog native) to 200-300% (TracePoint/Coverage) per Datadog's measurements; a small suite can afford to regenerate the map in the post-merge full run, which also bounds staleness.

### Gaps
- No independent study comparing miss rates across coverage-based tools on Rails apps.
- No published data on selection effectiveness for small (single-team) Rails monoliths; all hard numbers come from very large codebases.
- Stripe does not publish its safety net (post-merge full runs) or miss rate.
