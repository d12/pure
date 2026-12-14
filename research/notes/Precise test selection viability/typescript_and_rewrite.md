# Affected-test selection in TypeScript/React, and whether a rewrite buys precise selection or faster build/test times (as of 13 Dec 2026)

Provenance note for the report writer: one primary source was read in full (the Elixir `Mix.Compilers.Test` source). Everything else below comes from web-search result summaries of the linked pages, not from reading each page end to end. Numbers are quoted as the search summaries reported them; where a figure is a vendor/blog claim or two sources disagree, that is flagged inline. Items I know only from background knowledge and could not source in this pass are listed under Gaps, not Cited Findings.

## A1. How do Jest and Vitest select affected tests, and how sound is import-graph selection?

### Takeaway
Both runners select at file granularity by walking reverse edges of a statically extracted import graph from a git diff; this is cheap and useful but is neither sound (it misses computed dynamic imports, `fs` reads, subprocesses, some CSS/query-suffix imports, env/shared state) nor precise (barrel files and per-file tracking cause heavy over-selection). Vitest falls back to "run everything" for config/setup/`.env` changes and now has an opt-in runtime-recorded dependency mode with its own blind spots.

### Cited Findings
Jest
- `--onlyChanged` / `--changedSince` start from a git diff and walk Jest's Haste map / module graph for test files that depend on a changed file; `--findRelatedTests <files>` skips the git step and takes the source files as arguments. — [Jest CLI docs](https://jestjs.io/docs/cli)
- `jest-haste-map` does the static analysis up front, producing a HasteFS of every project file with its dependencies; related tests are found by breadth-first search over reverse dependencies (a `changed` set rewritten each pass until empty, affected tests accumulated in `relatedPaths`), so transitive dependents are included. — [thesametech: Under the hood: how Jest find related tests works](https://thesametech.com/under-the-hood-jest-related-tests/)
- The graph is resolved per Jest config/project from its module map; the only extra cost is the haste-map build Jest does anyway. — [elastic/kibana issue #296329](https://github.com/elastic/kibana/issues/296329)
- Jest's docs say `--onlyChanged` "requires a static dependency graph" (no dynamic requires). Env-variable branches, runtime file reads without a mapping rule, shared state and test-order dependence are invisible. The piece frames an import graph as a lower bound on impact, not an estimate. — [Zylos research, 24 Nov 2026](https://zylos.ai/research/2026-11-24-impact-based-test-selection-what-it-misses/)
- Related-test computation stays within each Jest project's own file set, so cross-project (monorepo) changes are under-selected. — [Emily Xiong, Test Impact Analysis for Monorepos (Medium)](https://emilyxiong.medium.com/test-impact-analysis-for-monorepos-537d48aafbae) (blog; the claim that official monorepo guides say runner-native flags don't work was not verified against those guides)
- Barrel files over-select: a barrel merges its re-exports into one hub node. Example given: 250 icons behind one barrel with 25,000 consumers, so editing one icon selects all consumers. Namespace imports are a second cause because per-export usage is invisible. Recommended remedy: deep imports instead of barrels. — [Emily Xiong (Medium)](https://emilyxiong.medium.com/test-impact-analysis-for-monorepos-537d48aafbae)
- Barrels can also under-select when re-exports use computed loads or forms the extraction does not match. — [Zylos research, 24 Nov 2026](https://zylos.ai/research/2026-11-24-impact-based-test-selection-what-it-misses/)

Vitest
- `vitest related <files>` and `--changed [ref]` are separate modes; docs point to `vitest run --changed` for git-detected changes. Changes to global setup, the config file (and their imports) and `.env` bypass selection and run everything. — [Vitest CLI docs](https://vitest.dev/guide/cli)
- Default selection is transform-time analysis of every test file's module graph. The opt-in `experimental.recordDependencies` instead selects from runtime load records of the previous run. Its documented blind spots: imports behind a `vi.mock` factory, dynamic imports inside functions no test called, `fs`-read files, imports of externalized modules; records go stale when imports change until the next run; missing records are handled conservatively (file runs). — [Vitest experimental config](https://vitest.dev/config/experimental)
- Not seen by the graph: `fs` reads, computed-path dynamic imports, anything outside the repo. — [Flavio Copes, vitest --changed](https://flaviocopes.com/vitest-changed/)
- A literal `await import('./x')` is tracked (confirmed in practice on Vitest 5.0.1); the gap is specifiers unresolvable at transform time. — [JovieInc/Jovie PR #18621](https://github.com/JovieInc/Jovie/pull/18621)
- Open correctness bugs: a stylesheet reached only via CSS `@import` yields "No affected test files found" — [vitest issue #12120](https://github.com/vitest-dev/vitest/issues/12120); imports with a query suffix (`?raw`, eager raw globs) are skipped by `vitest related`, with a Nov 2026 follow-up saying happy-dom/jsdom environments still miss them on 5.1.0 — [vitest issue #11917](https://github.com/vitest-dev/vitest/issues/11917)
- Modules a test launches as a subprocess, and shell scripts, are missed. — [norvalbv/devkit PR #1016](https://github.com/norvalbv/devkit/pull/1016)
- Over-selection in practice: one project saw 600–900 tests selected for a single changed file because dependencies are tracked per file, not per export, and built its own selection "by imported name". — [The-AI-Republic/pi-dash PR #2263](https://github.com/The-AI-Republic/pi-dash/pull/2263)

### Inferences
- For Crux specifically: there is no JS test runner today, so there is nothing to select on the frontend; the only frontend gate is `tsc --noEmit` (~15 s). Import-graph selection only becomes relevant if a Vitest suite is added, and at that point `vitest run --changed origin/main` gives the same class of selection the backend quick check has (file-level, unsound at the edges, backed by a full run on `main`).
- The failure modes are the same shape as on the Ruby side: what the graph cannot see (config, env, data files, shared state) must be handled by "unknown means widen" rules plus a periodic full run. Changing language does not remove this category.
- A single API module that every screen imports (the app's one `API.ts` for all internal calls) behaves like a barrel: any edit to it selects essentially every test that touches a screen.

### Gaps
- Did not read the `jest-resolve-dependencies` source or verify how `moduleNameMapper`, `jest.mock` and type-only imports affect Jest's graph.
- No measured false-negative rate (missed failing tests) for Jest/Vitest selection was found; all evidence is issue reports and reasoning.

## A2. TypeScript tooling: project references, incremental builds, isolatedDeclarations, native (Go) TypeScript 7

### Takeaway
TypeScript 7.0 (native Go compiler) is reported as generally available since 8 July 2026, with Microsoft citing roughly 8–12x on full builds and independent tests showing 3–4x; for a mid-size app whose `tsc --noEmit` takes ~15 s this plausibly means low single-digit seconds, which makes type-check selection/incrementality a non-problem. Project references and `isolatedDeclarations` mainly pay off in layered monorepos and for declaration emit, not for a single-app `--noEmit` check.

### Cited Findings
- TypeScript 7.0 GA on 8 July 2026 (beta 21 Apr, RC 18 Jun; 6.0, the last JS-based version, on 23 Mar 2026); npm at 7.0.2; plain `tsc` is now the native binary and `tsgo`/`@typescript/native-preview` nightlies ended 7 July 2026. — [InfoQ, Aug 2026](https://www.infoq.com/news/2026/08/typescript-7-released/) (secondary source; the official Microsoft release post was not retrieved). One source contradicts the binary naming, saying the stable compiler is still `tsgo` in the preview package — [ecorpit.com](https://ecorpit.com/typescript-7-migration-readiness-eslint-astro-blockers-2026/); the other sources disagree with it.
- Microsoft's figures: typically 8–12x on full builds; VS Code source 125.7 s to 10.6 s (11.9x) with ~18% less memory. — [InfoQ, Aug 2026](https://www.infoq.com/news/2026/08/typescript-7-released/)
- Earlier official measurement (Dec 2025): VS Code 89.11 s to 8.74 s, ~10x over 6.0 before incremental caching; `--incremental`, project references and `--build` had all landed in the native port by then. — [TypeScript blog, Progress on TypeScript 7, Dec 2025](https://devblogs.microsoft.com/typescript/progress-on-typescript-7-december-2025/)
- Independent numbers are lower: ~3x on a pre-release monorepo benchmark vs tsc 6.0.3, with diagnostics differing between the two compilers — [var.gg benchmark](https://var.gg/en/blog/typescript-native-tsgo); 4.2x on a 1,000-module test project — [howtodoinjava](https://howtodoinjava.com/typescript/typescript-7-native-compiler/)
- Caveat: tools that use the compiler API programmatically (custom transformers, codegen, lint rules) may need to wait for 7.1+ for a stable native API (beta-era article). — [trade-assistance.com](https://trade-assistance.com/blog/typescript-7-native-compiler-tsgo-beta/)
- `tsc -b` with project references caches per project: a project with untouched inputs costs nothing; plain `--incremental` tracks the whole program (coarser). — [TypeScript tsc CLI options](https://www.typescriptlang.org/docs/handbook/compiler-options.html)
- Anecdote: a 22-package monorepo cold build fell from 11 min to 3 min with references. — [DEV, Gabriel Anhaia](https://dev.to/gabrielanhaia/typescript-project-references-11-minute-builds-down-to-3-2kif)
- Caveats: CI gains nothing from incremental unless `.tsbuildinfo` is restored; tangled dependency graphs defeat references; `composite` forces declaration output, a poor fit for apps that only run `tsc --noEmit`. `isolatedDeclarations` (TS 5.5+) requires explicit annotations on exports and mainly benefits teams whose builds are dominated by declaration emit. — [DEV field notes on tsgo, project references and isolatedDeclarations](https://dev.to/ahmed_mahmoud360/why-my-typescript-typecheck-got-slow-field-notes-on-tsgo-project-references-and-2lhp)

### Inferences
- For a single-package SPA with a 15 s `tsc --noEmit`, upgrading to TypeScript 7 is the highest-leverage, lowest-risk frontend speedup: 3–10x would put the check at roughly 1.5–5 s (my arithmetic from the ranges above, not a measurement on this app). Splitting into project references would cost restructuring for little gain on top of that.
- The diagnostics-differ caveat means the upgrade needs one pass to reconcile errors, and any tooling that uses the TS compiler API (type generation from blueprints, lint rules) should be checked first.

### Gaps
- Whether TS 7's `.tsbuildinfo` is compatible with 6.x, and whether `isolatedDeclarations` is fully supported natively, was not established.
- "Up to 3x" for `isolatedDeclarations` appeared only on an agent-skill page of unclear provenance; treat as unverified.
- No measured type-check times for a "mid-size React app" on TS 7 from a primary source; only VS Code (very large) and small synthetic projects.

## A3. Does the type system add anything beyond the import graph? Symbol-level (export-level) affected analysis in TS

### Takeaway
No established, mainstream tool does export/symbol-level test selection for TypeScript as of Dec 2026; the mainstream options are file- or project-level static graphs (Jest, Vitest, Nx, Turborepo, Bazel) or per-test runtime coverage maps (Wallaby.js, Stryker's per-test coverage, Vitest's experimental recorded dependencies). Symbol-level work exists only in small/new code-graph projects.

### Cited Findings
- Landscape as summarised in one comparison: Nx affected, Vitest `--changed`, Jest `--changedSince`/`--findRelatedTests` and Bazel are static dependency-graph tools; Wallaby.js (paid, live) and Stryker's perTest coverage are per-test coverage-map tools; Stryker's map chooses tests per mutant and is not offered as a standalone selector. — [jakehurst/ai-pair issue #186](https://github.com/jakehurst/ai-pair/issues/186)
- Declared inputs are the weak spot of Nx/Turborepo "affected"; industrial practice is summed up as "unknown means widen". — [Zylos research, 24 Nov 2026](https://zylos.ai/research/2026-11-24-impact-based-test-selection-what-it-misses/)
- Adopting finer test-impact analysis can sacrifice Nx's shared remote-cache hits; the author advises checking the cache hit-rate first and keeping the full `nx affected -t test` on main/merge-queue/nightly as a safety net. — [Emily Xiong (Medium)](https://emilyxiong.medium.com/test-impact-analysis-for-monorepos-537d48aafbae)
- Stryker incremental mode keeps a `reports/stryker-incremental.json` cache so an untouched mutant with untouched covering tests keeps its verdict (source is a fork's README, not upstream docs). — [stryker-js-effect README](https://github.com/systemfsoftware/stryker-js-effect)
- Symbol-level tools that surfaced are code-graph/MCP projects rather than test runners: SocratiCode (exact symbol- and file-level blast radius) — [SocratiCode PR #135](https://github.com/giancarloerra/SocratiCode/pull/135); CKB (`ckb impact <symbol>`, `ckb affected-tests --strategy=safe`) — [CKB wiki](https://github.com/nyxCore-Systems/ckb/wiki/Impact-Analysis); a project-specific selector "by imported name across all entry files" — [pi-dash PR #2263](https://github.com/The-AI-Republic/pi-dash/pull/2263)

### Inferences
- The type system's contribution to selection is indirect: it makes export-level reference resolution reliable (find-references is exact for statically typed code), which is what a symbol-level selector would need, but nobody ships that as a supported test selector. In practice the type checker's bigger contribution is replacing a class of tests outright (a type error is caught in seconds with no selection problem).
- Types do nothing for the dependencies that actually break selection: data, config, env, DB schema, and behavioural changes inside an unchanged signature (which still require running every transitive consumer).

### Gaps
- No official Nx, Wallaby or upstream Stryker documentation was retrieved; Wallaby's internals are not documented in what I found.
- No evaluation of the maturity or correctness of SocratiCode/CKB-style tools; they look early-stage.

## A4. Frontend build speed: Vite/Rolldown, Rspack, esbuild, Turbopack vs webpack/Shakapacker

### Takeaway
Rust-based bundlers are consistently reported at roughly 5–10x faster than webpack for production builds in 2026; Rspack is the low-effort path for an existing webpack config (hours to days), Vite 8 with Rolldown has the fastest production builds but a larger migration. All numbers are blog benchmarks except one reproducible repo.

### Cited Findings
- Reproducible benchmark repo: webpack 5.111.1 at 10,772 ms uncached vs Rspack CLI 2.2.7 at 1,811 ms; on its popular-libs case Rolldown 1.2.9 at 1,115 ms vs Rspack 2,307 ms. — [heyq02/build-tools-performance](https://github.com/heyq02/build-tools-performance)
- Mid-size React test (Vite 8.1.5, Rspack 2.1.4, webpack 5.108.4): production builds 567 ms Vite, 630 ms Rspack, 4,638 ms webpack; dev startup 1,097 ms Rspack, 5,247 ms webpack, 6,428 ms Vite. — [Strapi blog](https://strapi.io/blog/modern-javascript-bundlers-comparison-2025)
- 19,000-module bundle: Rolldown 1.61 s vs Rspack 4.07 s; separate test webpack 28.10 s to Rspack 3.35 s (~8.4x). Migration effort for an 800-component React app: ~4 hours to Rspack vs nearly two days to Vite. — [Kunal Ganglani](https://www.kunalganglani.com/blog/vite-turbopack-rspack-benchmark)
- Older versions (Rspack 1.5, Rollup-based Vite 6): webpack 142 s, Rspack 21 s, Vite 58 s; more conservative effort estimate for a 500-component app: 1–3 days to a working build plus about a week of parity checks. — [devtoolbox](https://devtoolbox.blog/rspack-vs-vite-6-large-react-webpack-migration-benchmarks/)
- Mews reported ~10x faster builds after moving to Rspack with 95% of the webpack config untouched; GitLab (Vite + Rolldown) production build 2.5 min to 22 s. — [SoftwareSeni](https://www.softwareseni.com/vite-versus-webpack-in-2026-and-the-rise-of-platform-backed-javascript-bundlers/) (the article labels the GitLab result "43x", which is inconsistent with its own figures, ~7x)
- A table citing "Webpack 6" looks unreliable and should not be used. — [devtoolreviews.com](https://www.devtoolreviews.com/reviews/webpack-vs-vite-vs-rspack-vs-turbopack-2026)

### Inferences
- For a Shakapacker/webpack app, Rspack is the build-speed change with the best effort/benefit ratio and is independent of any backend decision. Frontend build time is a deploy-time cost here, not a pre-push cost (the quick check runs `tsc`, not a bundle), so it affects the ~2-minute deploy more than the developer loop.

### Gaps
- I did not verify Shakapacker's current Rspack support status or version; check before planning.
- No Turbopack-outside-Next.js or esbuild-as-app-bundler numbers were gathered.

## B1. Per-stack built-in test selection / caching and compile + test speed for a DB-backed web app

### Takeaway
Only Elixir (`mix test --stale`) and Unison ship first-party, dependency-aware test selection, and both stop at the database: `--stale` tracks module references and declared external resources by mtime only, and Unison never caches I/O tests. Go's package-level cache will happily replay a stale pass for a DB-backed test, so practitioners disable it for integration tests; Gradle/.NET/Rust/OCaml/Haskell rely on build-graph caching or add-on/commercial coverage-based tools.

### Cited Findings
Elixir / Phoenix
- `mix test --stale`: the first run executes everything and writes a manifest; later runs re-run a test file if it changed or if any module in its transitive reference chain changed since the last `--stale` run. Behaviour documented essentially unchanged from Mix 1.6 to 1.20. — [mix test docs](https://mix.hexdocs.pm/Mix.Tasks.Test.html)
- Mechanism (read from source): manifest `compile.test_stale` (version 4) stores per test file its `compile_references` (compile + export references from `Kernel.LexicalTracker`), `runtime_references` and `external` (`@external_resource`). Staleness uses mtimes (`Mix.Utils.last_modified/1`, `stale?/2`), no content hashing. Everything re-runs if `mix.exs`/project config or `test_helper.exs` is newer than the manifest. A module counts as changed when its `.beam` is newer than the test manifest; changed modules are expanded transitively through runtime, compile and export references (`find_all_dependent_on/3`), reading the compiler manifests of the project and its local non-fetchable deps; protocol implementations count. The manifest is written only when the run had zero failures. Apart from `@external_resource`, no non-Elixir files are tracked, and nothing in this file tracks individual config files, migrations or DB schema. — [elixir-lang/elixir, lib/mix/lib/mix/compilers/test.ex](https://github.com/elixir-lang/elixir/blob/main/lib/mix/lib/mix/compilers/test.ex)
- Ecto's SQL sandbox is "a pool for concurrent transactional tests": each checked-out connection runs inside its own transaction; concurrent (`async: true`) sandbox tests are supported on Postgres (MySQL risks deadlocks); deadlocks remain possible and the docs' remedy is distinct data per test or `async: false`. — [Ecto.Adapters.SQL.Sandbox docs](https://hexdocs.pm/ecto_sql/Ecto.Adapters.SQL.Sandbox.html)
- Speedup from async is a claim scaling with cores (2x, 4x, 8x...), not a measurement. — [What's new in Ecto 2.0 (Plataformatec book copy)](https://manualzz.com/doc/o/r9l59/what-s-new-in-ecto-2.0-11.-concurrent-tests-with-the-sql-sandbox)
- An uncached `_build` is flagged as the main CI-time risk for Elixir because compilation then dominates the run. — [Qiita Laravel/Rails/Phoenix comparison](https://qiita.com/ak-inori/items/927201acc9e87d164501)

Go
- `go test` in package-list mode caches successful package results; the key covers the test binary, its arguments, and the in-module files and environment variables the test read. External state such as a database is not part of the key. `-count=1` is the idiomatic way to disable caching; granularity is the package. — [cmd/go docs](https://pkg.go.dev/cmd/go)
- Real stale-pass incident: cached passes replayed against a different emulator version because binary, args and env matched; fix proposed is `GOFLAGS=-count=1` for integration jobs. — [TerraConstructs/base issue #189](https://github.com/TerraConstructs/base/issues/189)
- Go issue arguing integration test results should never be cached, proposing a per-test `NoCache()`; workaround is two passes (cached unit tests, then build-tagged integration tests with `-count=1`). — [golang/go issue #34635](https://github.com/golang/go/issues/34635)
- Tests relying on PostgreSQL given as the example of where caching is a problem. — [CYBERTEC TIL](https://til.cybertec-postgresql.com/post/2019-11-07-How-to-turn-off-test-caching-for-golang/)
- DB isolation cost in Go: template-cloned database per test ~100 ms (pgtestdb), which the author considers ~10x too slow for ~10,000 tests — [brandur.org](https://brandur.org/fragments/pgtestdb); rollback-style transaction ~2 ms vs ~40 ms per cloned DB in another benchmark — [segfaultmedaddy](https://segfaultmedaddy.com/p/pgxephemeraltest); pgtestdb recommends parallel tests, one cloned pre-migrated DB each, with connections scaling with `-parallel` — [pgtestdb README](https://github.com/peterldowns/pgtestdb); general speedups: `fsync=off`, one server start per run, one migration pass into a template — [Encore guide](https://encore.dev/articles/go-integration-tests-postgres)

Rust
- Incremental-build pain point cited: a 40 s wait after a one-line edit (blog). — [DEV playbook, 2026](https://dev.to/eme_gug_0821b41b948be6516/taming-rust-compile-times-in-2026-a-practical-playbook-with-cargo-timings-cranelift-mold-and-3fgl)
- Tuning (linker, Cranelift, etc.) estimated to cut incremental builds 50–70%, e.g. 30 s to 10 s (estimate, not measurement). — [Reintech](https://reintech.io/blog/how-to-speed-up-rust-compile-times-practical-optimization-tips)
- cargo-nextest: 35% cut with warm sccache on 8 cores in one CI guide — [Depot](https://depot.dev/blog/guide-to-faster-rust-builds-in-ci); counterexample, Oct 2026: `cargo test` beat nextest by ~49% on x64 (2172 s vs 3233 s) on identical prebuilt binaries — [perfect-web PR #41](https://github.com/studiokimeiga/perfect-web/pull/41)
- The closest thing to caching in the nextest world is reusing a prebuilt test-binary archive across CI jobs, which avoids recompiling but does not cache test results. — [sigee-hub/gamja issue #884](https://github.com/sigee-hub/gamja/issues/884)

Kotlin/Java + Gradle
- Develocity Predictive Test Selection (commercial): an ML model trained on Build Scan history of changes and test outcomes; selection requested from the Develocity server before each test task; change detection uses the same task-input snapshot as the build cache (so toolchain and generated-file changes register); new, recently modified, recently failing and flaky tests are never skipped; projects with thin history get no pruning; conservative/standard/fast profiles; a "remaining tests" mode runs the skipped tests later. — [Develocity PTS guide 2026.4](https://docs.develocity.ai/2026.4/guides/predictive-test-selection/)
- A PTS-enabled test task writes to the build cache only if caching is on, all tests were selected and the run succeeded; vendor positions PTS as complementary to build-cache avoidance. — [Develocity PTS docs](https://docs.gradle.com/develocity/current/using-develocity/predictive-test-selection/)

C# / .NET
- No built-in test impact analysis in `dotnet test` surfaced; options are add-ons: Live Unit Testing (Visual Studio Enterprise, not in VS Code; a VS 2026 18.2.0 repro shows it discovering no TUnit tests on Microsoft Testing Platform) — [repro repo](https://github.com/kieronlanning/vs2026-lut-tunit-issue); open-source TestDetta (`td record` on the default branch builds coverage maps, `td test --base origin/main` selects) — [TestDetta](https://github.com/selcukgural/TestDetta); Datadog Test Impact Analysis (coverage-based skipping wrapping `dotnet test`) — [Datadog docs](https://docs.datadoghq.com/tests/test_impact_analysis/setup/dotnet/); Parasoft dotTEST (commercial) — [Parasoft](https://www.parasoft.com/products/parasoft-dottest/net-test-impact-analysis/)

TypeScript full-stack (Node/Bun + Vitest)
- Bun test vs Vitest, four production repos (May 2026, Vitest 1.6 / Bun 1.1): full suite 2m58s vs 4m12s; cold start 0.9 s vs 2.1 s; flake rate 2.1% Bun vs 0.4% Vitest; compatibility gaps with Prisma, workspace imports, MSW. — [The Editorial](https://theeditorial.news/frameworks/vitest-16-vs-jest-29-vs-bun-test-ci-time-halved-flake-rates-measured-mp7y7fr0) (blog; old versions)
- Larger multipliers (5–20x) are claimed but expected only for large suites of fast unit tests, since I/O swamps runner overhead otherwise. — [PkgPulse](https://www.pkgpulse.com/blog/bun-test-vs-node-test-vs-vitest-zero-config-javascript-testing-2026)
- Selection on a TS backend is the same Vitest/Jest import-graph selection described in A1, with the same blind spots. — [Vitest CLI docs](https://vitest.dev/guide/cli)

Unison
- `test` results are cached keyed by the hash of the test expression; a new hash anywhere in the test's dependency graph invalidates it. I/O tests are outside the cache and run every time; the type (ability) system decides which tests are pure. — [Unison testing docs](https://www.unison-lang.org/docs/usage-topics/testing/)
- Worked example: 13 results from cache, 5 re-executed; service deployed with `Cloud.deployHttp`. — [Gabriel Volpe, Unison Forex API](https://gvolpe.com/blog/unison-forex/)
- Unison 1.0 dated 25 Nov 2025; the article found no production deployment larger than Unison Computing's own. — [byteiota](https://byteiota.com/unison-1-0-content-addressed-code-hits-production/) (secondary)
- Unison Share (the code-hosting site) is itself Haskell + Postgres, not Unison; maintainers were chasing a memory leak attributed to a cached Unison runtime on 10 Dec 2026. — [unisonweb/share-api issue #180](https://github.com/unisonweb/share-api/issues/180)

OCaml (dune) and Haskell
- `dune test` is `dune runtest`; the build cache is on by default since Dune 3.17 with default mode `enabled-except-user-rules`; test actions are rules in the same build graph. — [dune-test man page](https://manpages.debian.org/unstable/ocaml-dune/dune-test.1.en.html), [dune PR #10710](https://github.com/ocaml/dune/pull/10710)
- Sharp edges: wanting compilation cached but test executions not is awkward because cacheability is part of the rule digest — [ahrefs/ocannl issue #901](https://github.com/ahrefs/ocannl/issues/901); a cram test writing to its own file corrupts the shared cache entry — [dune issue #16077](https://github.com/ocaml/dune/issues/16077)
- Haskell: no result cache or dependency-based selection in `cabal test`; `tasty-rerun` re-runs previous failures/new tests from a log file. — [tasty-rerun on Hackage](https://hackage.haskell.org/package/tasty-rerun)

### Inferences
- `mix test --stale` is the closest existing analogue to "precise selection built into the stack", and it is file-level, mtime-based, and blind to migrations, config files, seeds, templates not declared as external resources, and DB state. It is designed as a local dev-loop accelerator (it only updates its manifest on a fully green run), not as a sound CI gate. A Rails quick check that maps changed files to related specs is in the same soundness class.
- Go's cache is package-granular and its key is exactly the set of things a DB test does not vary on, so for a DB-backed app the built-in cache is either off (integration tests) or wrong. Its advantage is raw compile + run speed, not selection.
- Unison is the only candidate with genuinely sound caching, and it achieves it by excluding exactly the tests a CRUD web app mostly consists of. With no evidence of third-party production web apps on Postgres, it is not a realistic target for this app in 2026.
- No stack tracks the DB schema or data as a test dependency. Every "fast" stack handles DB tests the same way Rails does: transactional rollback or cloned databases plus parallelism.

### Gaps
- Gleam and Crystal: no sources gathered in this pass. (Background, unsourced: neither is known for built-in dependency-aware test selection; both have much smaller web/ORM/admin ecosystems than Rails.)
- Gradle's own behaviour for DB-backed test tasks (a `Test` task being UP-TO-DATE/FROM-CACHE when inputs are unchanged even though an external DB changed, and the `outputs.upToDateWhen { false }` convention) was not sourced; the search returned nothing on it.
- Cargo having no test-result cache is implied by the sources but not stated by a primary source I retrieved.
- No measured Rust incremental compile times for a realistic web app (axum/sqlx) from a primary source; only blog anecdotes.
- Deno was not researched.

## B2. The database as an untracked shared dependency; architecture vs language

### Takeaway
The measured order-of-magnitude test-time wins in the evidence come from architecture and test setup (decoupling logic from the DB, lean boot, not re-seeding, stubbing external services), and they were achieved inside both Rails and Elixir without changing language. Language/runtime mainly contributes cheap in-process parallelism against one database (Ecto sandbox) and faster boot.

### Cited Findings
- Rails, decoupled from the DB: 4,853 examples in 3,377 s with DB dependence vs 1,706 examples in 7.19 s after decoupling (projected 20.45 s at full count). — [8th Light, Ruby DeRailed: Fast Tests](https://8thlight.com/insights/ruby-derailed-fast-tests)
- Rails, setup cost dominates: one DB-touching spec file fell from 17.76 s under `rails_helper` to 1.47 s under a lean setup; skipping DB tests but keeping `rails_helper` only reached 15.69 s; lean setup with DB tests skipped 0.09 s. — [Kit engineering, Audit your test suite for speed (2022)](https://engineering.kit.com/2022/12/20/audit-your-test-suite-for-speed/)
- Counterpoint: Basecamp's model tests (3,333 assertions, all through DB and fixtures) ran in 80 s, full suite 4m30s, one model's 52 cases in under 4 s; DHH's argument is that DB tests are not inherently slow. — [DHH, Slow database test fallacy (2014)](https://dhh.dk/2014/slow-database-test-fallacy.html)
- Elixir, same lesson: a 13,000-test Phoenix suite (940 files) went from 313 s to 64 s; ~64 s per run had been re-seeding identical rows per test (replaced with a one-time seed), and stubbing a module that hit real external services took it from 120 s to 64 s. Caveat noted there: `mix test --slowest` enables tracing and serialises the suite, so its wall-clock numbers mislead. — [Zarar Siddiqi, Speeding up Elixir test suites](https://zarar.dev/speeding-up-elixir-test-suites/)
- Elixir Forum poster: a test-performance refactor took a suite from 20 min to under 30 s, within Elixir. — [Elixir Forum, phoenix_test thread](https://elixirforum.com/t/one-pipe-one-user-story-the-case-for-phoenix-test/76554)
- Phoenix project: tagging and skipping expensive tests took 622 tests from 96.7 s to 23 s. — [Brooklin Myers (Medium)](https://brooklinmyers.medium.com/elixir-phoenix-how-you-can-cut-test-time-by-80-with-development-specific-test-suites-f8ebdd5d0109)
- Functional-core/imperative-shell write-up (ASP.NET Core): fully isolated integration tests cost about 1.5 s each; no timing given for the pure-core tests. — [Sanchez blog](https://sanchez.ws/functional-core-imperative-shell-and-unit-testing-vs-integration-testing/)
- Transaction rollback (~2 ms) vs cloned database (~40–100 ms) per test in Go; cloning buys inspectable state, listen/notify and multi-transaction coverage. — [segfaultmedaddy](https://segfaultmedaddy.com/p/pgxephemeraltest), [brandur.org](https://brandur.org/fragments/pgtestdb)

### Inferences
- A Phoenix suite can be slow (313 s, 20 min) and a Rails suite can be fast (80 s for 3,333 DB assertions); the spread within each ecosystem is larger than any evidenced gap between them. The levers that produced 5–40x were: fewer rows created per test, shared one-time setup, lean boot, stubs for external services, and pure logic tested without the DB. All are available in Rails (the project already uses `before_all` and parallel databases).
- Selection soundness for DB tests cannot come from a type system: schema, seeds and migrations are a global input. The practical rule in every ecosystem is "migration/schema/factory/shared-helper change means run everything (or widen)".
- A rewrite would let the author adopt a functional-core architecture, but so would incremental refactoring in Ruby, at a small fraction of the cost and risk.

### Gaps
- No controlled comparison isolating architecture from language on the same application was found.
- Gary Bernhardt's original functional-core/fast-Rails-tests material did not surface.

## B3. Rewrite experience reports, raw throughput comparisons, and cautionary evidence

### Takeaway
I found no published report giving before/after test-suite times for a rewrite from Rails to Elixir, Go, Rust or TypeScript, and no credible cross-framework benchmark of request-test throughput; the rewrite literature that does exist is mostly cautionary (multi-year parity efforts, abandoned attempts, advice to replace piecewise).

### Cited Findings
- Two targeted searches for Rails-to-Elixir/Go rewrites with test-suite timings returned none; hits were rewrite stories without test timing (motivated by learning or memory use) or Elixir test optimisation without a rewrite. — [mskog, Ruby on Rails to Elixir: Testing APIs](https://www.mskog.com/posts/ruby-on-rails-to-elixir-testing-apis), [J.D. Costa, From Rails to Elixir](https://dev.to/jdcosta/from-rails-to-elixir-know-your-app-131m)
- Indicative, non-comparable data points: Phoenix's own framework suite of 737 tests + 11 doctests in 24.8 s — [Phoenix blog](https://www.phoenixframework.org/blog/improving-testing-and-continuous-integration-in-phoenix); a 13,000-test Phoenix app suite in 64 s after tuning (about 5 ms/test wall-clock) — [Zarar Siddiqi](https://zarar.dev/speeding-up-elixir-test-suites/); Basecamp 3,333 DB assertions in 80 s in 2014 — [DHH](https://dhh.dk/2014/slow-database-test-fallacy.html)
- An M1 Max runs about 20 ExUnit test modules concurrently vs an estimated 8 on GitHub CI runners (forum post). — [Elixir Forum](https://elixirforum.com/t/one-pipe-one-user-story-the-case-for-phoenix-test/76554)
- "Rewrite it in Rails": the author abandoned a Rust rewrite attempt as too costly and returned to Rails; HN commenters favour partial rewrites. — [HN thread](https://news.ycombinator.com/item?id=42024246); dissent in a second thread: mature Rails monoliths become painful to refactor at around five years — [HN thread](https://news.ycombinator.com/item?id=42014906)
- A full rewrite onto Node/MongoDB took two to three years to reach feature parity and ended as a distributed monolith of ~8 services; the author would choose differently in hindsight. — [dev.to, szabi](https://dev.to/szabi/rewrite-refactor-knee-deep-in-legacy-part-one-5d6k)
- Vendor estimate (opinion): a rewrite is 12+ months at high risk vs 3–12 months for incremental Rails modernisation. — [NUS Technology](https://www.nustechnology.com/blog/rails-rescue-projects-what-to-do-when-your-application-is-falling-apart)
- Twitter moved off Rails to JVM/Scala component by component over several years rather than from scratch; Shopify kept its Rails monolith. — [The Hidden Cost of Software Rewrites](https://note.f5.pm/go-435017.html) (secondary)
- Legitimate rewrite triggers listed: end-of-life stack, regulatory mandate, scaling limits that persist after optimisation, maintenance cost exceeding migration cost; dual-running in one case surfaced 47 long-standing miscalculations. — [Banandre](https://www.banandre.com/blog/legacy-rewrites-dont-fail-from-bad-code-they-fail-from-ego) (opinion piece)

### Inferences
- "Faster tests" does not appear among the documented motivations or documented outcomes of Rails rewrites in what I found; reported motivations are memory/runtime performance, scaling, hiring or learning. Absence of evidence after two searches is weak but consistent.
- The ms-per-test figures above cannot be compared across apps (different test mixes, hardware, parallelism); they should not be used to claim a throughput ratio between ExUnit and RSpec.

### Gaps
- No head-to-head benchmark of Rails request specs vs Phoenix ConnCase vs Go httptest on an equivalent app.
- No first-person post-mortem from a named company that left Rails and reported test/CI time before and after.
- Chad Fowler's "The Big Rewrite" series and the original "Rewrite it in Rails" post were not retrieved directly.

## B4. Cost model: rewriting a mature Rails app as a solo developer with AI agents in 2026

### Takeaway
2026 has credible evidence that agent-driven ports of very large codebases are economically feasible (hundreds of thousands of lines in days to weeks for five- or six-figure model spend), but every published success was a same-behaviour port gated by a large existing test suite with senior engineers steering, shipped with acknowledged regressions, and none is a Rails web app with a database, admin panels and native shells.

### Cited Findings
- GitHub Copilot runtime, TypeScript to Rust (disclosed 16 Sep 2026): over 800,000 lines of Rust landed through 128 PRs into the live codebase over about 14.5 weeks, with interop layers keeping old and new running side by side and 135 releases shipping meanwhile; dozens of known regressions acknowledged; a clean compile was not treated as evidence of correctness. — [TechScoop](https://techscoop.substack.com/p/github-used-ai-agents-to-rewrite) (secondary)
- Second write-up of the same port: 832,378 lines by 21 Aug, roughly $120K, a Distinguished Engineer steering the loop; the May estimate had been ~130,000 lines. Verdict: economic feasibility shown, but not "hand agents a codebase and a goal". — [baeseokjae blog](https://baeseokjae.github.io/posts/microsoft-copilot-runtime-rust-port-2026/) (secondary)
- Bun, Zig to Rust (merged 14 May 2026): PR #30412 with 1,009,257 lines of Rust in 6,755 commits, about a six-day translation; 99.8% of the existing test suite passed; community reviewers counted 13,365 `unsafe` blocks because the port kept the Zig architecture; no formal approving review recorded. — [Daniel Vaughan, Codex CLI blog](https://codex.danielvaughan.com/2026/06/12/agent-driven-codebase-rewrites-bun-zig-rust-codex-cli-large-scale-code-translation/). Sources conflict on size, duration and cost: another lists ~535,000 lines, eleven days, ~$165,000 at API pricing — [byteiota](https://byteiota.com/bun-zig-to-rust-rewrite-ai-agents-port-300k-lines/)
- In-place agent rewrite inside a 717,725-line TypeScript app: 189 files changed; audit loops fixed 201 defects over 31 passes before the program was run; three days, $2,430. Single self-reported, uncontrolled study on closed-source code. — [Ground Truth coverage of arXiv:2608.12440](https://groundtruth.day/news/an-agent-rewrote-189-files-and-nobody-read-the-code.html)
- Framework/test migrations: Asana closed a five-year migration with about $12,000 of model spend; Uber's JUnit migration went back to deterministic OpenRewrite after inconsistent generative output. — [stepto.net roundup](https://stepto.net/blog/ai-agent-large-scale-code-migrations-framework-upgrades-2026) (secondary)
- Guidance pieces recommend incremental, strangler-style agent migrations over big-bang. — [slopstack.dev guide](https://slopstack.dev/guides/agent-assisted-large-scale-migrations)

### Inferences
- What transfers to this app: mechanical translation is now cheap. What does not: the published ports had (a) a comprehensive behavioural test suite as the oracle, (b) no change of framework semantics around a production database, and (c) teams of senior reviewers. A Rails-to-X rewrite must replace ActiveRecord behaviour, Devise/OmniAuth, ActiveAdmin, Sidekiq jobs and schedules, Blueprinter serialisers plus generated TS types, i18n tooling, Postmark/Sentry/Stripe/Patreon integrations and custom git-hook/agent tooling. The RSpec suite is written against Rails internals (factories, model specs) and cannot serve as the oracle for another stack except through request-level/public-API specs and the Playwright e2e suite.
- The React SPA, the public REST API contract and the native shells would be unchanged by a backend rewrite, so none of the frontend test/build questions in section A are improved by it.
- Cost shape for a solo developer (reasoned estimate, not sourced): model spend is likely the small part; the dominant costs are weeks to months of verification, dual-running and regression-chasing on a production system with paying gyms, during which feature work stalls. The acknowledged "dozens of regressions" in a port with far more reviewers is the relevant risk signal.
- Expected benefit on the stated goal is small: no target stack provides sound selection for DB-backed tests (B1), and the large test-time wins are architectural and available in Rails (B2). The decision-relevant alternatives are cheap: TypeScript 7 for the type check, Rspack for the bundle, optionally Vitest with `--changed` for frontend tests, and DB-light specs plus conservative widening rules on the backend.

### Gaps
- No published case of an AI-assisted Rails-to-other-stack rewrite of a production web app was found, successful or failed.
- Primary sources (GitHub's engineering post, the Bun PR) were not retrieved; figures come from secondary coverage that disagrees in places.
- No post-merge defect-rate data for either large port.
- No sourced dollar or time estimate for a solo-developer rewrite; the cost shape above is inference.
