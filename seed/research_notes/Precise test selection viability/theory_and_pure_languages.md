# Theory and academic state of regression test selection (RTS), and how purity / static typing affect it (as of December 2026)

Verification note for the report writer: items marked **[read]** were checked against the primary text (PDF, doc page or source file) during this research; items marked **[snippet]** come from search-result summaries of the linked page and were not read in full.

## 1. What is the formal definition of safe / precise RTS, why is exact selection undecidable, and why is a safe over-approximation achievable?

### Takeaway
"Safe" RTS means the selected subset contains every test whose behaviour could differ on the new version; the exactly-right set (tests that actually reveal a fault, or whose output actually changes) is not computable in general, so every real technique selects a computable superset: tests that *traverse* (execute, or statically reach) changed code. Safety is always conditional on an assumption that the only thing that changed is the code ("controlled regression testing"), i.e. tests are deterministic and their environment is fixed.

### Cited Findings
- Setup (Rothermel & Harrold, TOSEM 1997): program P, modified version P', test suite T; a test is a tuple of identifier, input and specified output. **[read]** — [Rothermel & Harrold 1997, "A Safe, Efficient Regression Test Selection Technique"](https://www.cs.purdue.edu/homes/xyzhang/fall07/Papers/p173-rothermel.pdf)
- Definition of safe: "An algorithm that selects every fault-revealing test in T is safe." **[read]** — [Rothermel & Harrold 1997](https://www.cs.purdue.edu/homes/xyzhang/fall07/Papers/p173-rothermel.pdf)
- Undecidability, stated by the authors: "There is no effective procedure that, in general, precisely identifies the fault-revealing tests in T [Rothermel 1996]." **[read]** — [Rothermel & Harrold 1997](https://www.cs.purdue.edu/homes/xyzhang/fall07/Papers/p173-rothermel.pdf)
- Why a safe superset exists: "under controlled regression testing, the modification-traversing tests are a superset of the fault-revealing tests ... Thus, for controlled regression testing, a regression test selection algorithm that selects all modification-traversing tests is safe." **[read]** — [Rothermel & Harrold 1997](https://www.cs.purdue.edu/homes/xyzhang/fall07/Papers/p173-rothermel.pdf)
- Modification-traversing is defined on execution traces: test t is modification-traversing iff the execution traces of P(t) and P'(t) are non-equivalent (textually, statement by statement). **[read]** — [Rothermel & Harrold 1997](https://www.cs.purdue.edu/homes/xyzhang/fall07/Papers/p173-rothermel.pdf)
- Even the weaker set is not cheap to get exactly: "unless P = NP, no efficient algorithm will always identify precisely the tests that are modification-traversing for P and P'" (their algorithm over-selects on a "pathological" example). So the hierarchy is: fault-revealing (undecidable) ⊆ modification-traversing (intractable to compute exactly ahead of time) ⊆ what a practical tool selects. **[read]** — [Rothermel & Harrold 1997](https://www.cs.purdue.edu/homes/xyzhang/fall07/Papers/p173-rothermel.pdf)
- Controlled regression testing means holding everything except the code constant (the paper frames it as applying the scientific method: all factors that might affect output other than the code are kept fixed). **[read]** — [Rothermel & Harrold 1997](https://www.cs.purdue.edu/homes/xyzhang/fall07/Papers/p173-rothermel.pdf)
- The four evaluation criteria (inclusiveness, precision, efficiency, generality) and the term "modification-revealing" (test whose output differs between P and P') come from Rothermel & Harrold, "Analyzing regression test selection techniques", IEEE TSE 22(8):529-551, 1996; safe = 100% inclusive of modification-revealing tests. **[snippet]** — [Binkley, "Semantics Guided Regression Test Cost Reduction" (quotes R&H)](http://www.cs.loyola.edu/~binkley/482/src/testing/tse97.pdf); [Yoo & Harman survey, "Regression Testing Minimisation, Selection and Prioritisation"](http://www0.cs.ucl.ac.uk/staff/mharman/stvr-shin-survey.pdf)
- Yoo & Harman's survey restates that whether a test is fault-revealing against P' is undecidable and that selecting modification-traversing tests is the weaker, usable criterion. **[snippet]** — [Yoo & Harman survey](http://www0.cs.ucl.ac.uk/staff/mharman/stvr-shin-survey.pdf)
- Modern restatement (Ekstazi, ISSTA 2015): "RTS is safe if it guarantees that the subset of selected tests includes all tests whose behavior may be affected by the changes." **[read]** — [Gligoric, Eloussi, Marinov 2015](https://users.ece.utexas.edu/~gligoric/papers/GligoricETAL15Ekstazi.pdf)
- The Ekstazi paper notes its dependency reasoning assumes "code behaves deterministically (e.g., there is no network access)" and separately discusses flaky / non-deterministic tests as a threat. **[read]** — [Gligoric et al. 2015](https://users.ece.utexas.edu/~gligoric/papers/GligoricETAL15Ekstazi.pdf)

### Inferences
- The undecidability is the usual Rice's-theorem shape: "does changing this code change this test's output?" is a non-trivial semantic property of programs (it embeds program equivalence), so no language feature, including purity or types, makes *exact* selection decidable for a Turing-complete language. What language properties change is how *tight* and how *trustworthy* the cheap over-approximation is.
- The over-approximation is cheap because it replaces a semantic question ("does behaviour change?") with a syntactic/structural one ("does the test's dependency closure contain something whose text/hash changed?"). That question is trivially decidable given a complete dependency relation. All the difficulty is in the word *complete*.
- "Controlled regression testing" is exactly the hermeticity assumption. A pure language enforces it by construction for pure code; an impure language has to assume it or sandbox to get it.
- The solo developer's hypothesis is therefore right in one form and wrong in another: you can formally define a *safe superset* of implicated tests (dependency closure) and, in a pure language, prove it safe; you cannot define the *exact* set.

### Gaps
- I did not obtain the full text of the 1996 TSE paper ("Analyzing regression test selection techniques"); the definitions of inclusiveness/precision/modification-revealing above are from secondary quotation, and the undecidability proof itself is cited by the 1997 paper as "[Rothermel 1996]" (his dissertation), not reproduced.
- I found no paper that states the Rice's-theorem argument for RTS explicitly; that link is my inference.

## 2. Static vs dynamic RTS: what do the main research tools do, what savings do they report, and how often are they unsafe?

### Takeaway
Class/file-level RTS is the sweet spot in the Java literature: it selects roughly 20-30% of tests and cuts end-to-end time by about a third (half for long suites), and static class-level selection missed tests in only 0.2% of revisions. Finer (method-level) granularity selects fewer tests on paper but is slower end to end and far more often unsafe, unless it is combined with file-level analysis (HyRTS). Known holes are reflection, excluded third-party libraries, and anything outside the tracked dependency kind (network, DB, non-determinism).

### Cited Findings
**Ekstazi (dynamic, class/file-level; Gligoric, Eloussi, Marinov, ISSTA 2015)**
- Tracks, per test class, the *files* it depended on at run time (class files and external resources such as config files), with checksums; a test is re-run when a dependency's checksum changes. Instrumentation covers reflection and class loading. **[read]** — [Ekstazi paper](https://users.ece.utexas.edu/~gligoric/papers/GligoricETAL15Ekstazi.pdf)
- Results on 32 projects / 615 revisions: end-to-end time reduced 32% on average, 54% for longer-running suites; 47% / 66% when dependency collection runs in a separate offline phase. Selection ratio varied between 5% and 38% of tests; average end-to-end time 68% of RetestAll (46% for long-running suites). **[read]** (project/revision counts are **[snippet]**) — [Ekstazi paper](https://users.ece.utexas.edu/~gligoric/papers/GligoricETAL15Ekstazi.pdf); [ACM DL](https://dl.acm.org/doi/10.1145/2771783.2771784)
- For short-running suites Ekstazi was *slower* than RetestAll (worst case 138% of RetestAll time); authors conclude it is useful "for projects whose test suites take over a minute". **[read]** — [Ekstazi paper](https://users.ece.utexas.edu/~gligoric/papers/GligoricETAL15Ekstazi.pdf)
- Safety claim is argued, not mechanised: "its safety follows directly from the proven safety for RTS based on class dependencies and partial builds based on file dependencies"; "safe for any code change and any change on the file system". The paper explains that naive method-level dependency intersection "is unsafe" (e.g. a newly added overriding method changes dispatch without touching any previously executed method). **[read]** — [Ekstazi paper](https://users.ece.utexas.edu/~gligoric/papers/GligoricETAL15Ekstazi.pdf)
- vs FaultTracer (method/edge-level, dynamic): FaultTracer selects fewer tests but "is, on average, even slower than RetestAll" end to end. **[read]** — [Ekstazi paper](https://users.ece.utexas.edu/~gligoric/papers/GligoricETAL15Ekstazi.pdf)

**Static RTS / STARTS (Legunsen et al., FSE 2016, "An Extensive Study of Static Regression Test Selection in Modern Software Evolution"; 985 revisions of 22 projects)**
- ClassSRTS builds a class-level dependency graph from compiled code without running tests; MethSRTS uses a method-level call graph (CHA, RTA, 0-CFA, 0-1-CFA variants). **[read]** — [FSE 2016 paper](https://mir.cs.illinois.edu/farah/publications/fse16_static.pdf)
- Tests selected on average: Ekstazi 20.6%, ClassSRTS 29.4%, MethSRTS 43.8%. **[read]** — [FSE 2016 paper](https://mir.cs.illinois.edu/farah/publications/fse16_static.pdf)
- End-to-end time for ClassSRTS and Ekstazi: 62.5% to 68.2% of RetestAll on average; "static and dynamic RTS at the class-level have comparable performance, while MethSRTS is effectively useless" (slower than RetestAll). **[read]** — [FSE 2016 paper](https://mir.cs.illinois.edu/farah/publications/fse16_static.pdf)
- Safety, measured *relative to Ekstazi* (not to ground truth): ClassSRTS had safety violations in 0.2% of revisions (2 of 22 projects) and precision violations in 33.0%; MethSRTS 10.6% (14 projects) and 55.7%. **[read]** — [FSE 2016 paper](https://mir.cs.illinois.edu/farah/publications/fse16_static.pdf)
- Causes of unsafety: "the safety issues are usually due to reflection and library exclusion" (a class instantiated via a string-built name through reflection; a change reaching tests only through a third-party library the analysis skipped). Imprecision cause: dynamic dispatch (static analysis must assume any subtype could be the receiver). More precise call-graph algorithms did not improve safety, and 0-1-CFA was both the most expensive and the most unsafe. **[read]** — [FSE 2016 paper](https://mir.cs.illinois.edu/farah/publications/fse16_static.pdf)
- Follow-up "reflection-aware static RTS" work attributes the 2016 unsafety to reflection and shows that making static RTS reflection-aware restores safety at the cost of more precision violations. **[snippet]** — [Reflection-aware static RTS (NSF PAR copy)](https://par.nsf.gov/servlets/purl/10175514)

**HyRTS (hybrid file + method level, dynamic; Zhang, ICSE 2018; 2707 revisions of 32 projects)**
- Analyses changes at method level where that is safe, and falls back to file-level for change kinds that are dangerous at method level (e.g. added/deleted instance methods, which alter dispatch). Theorem 3.1: hybrid RTS via change transformation "cannot introduce new safety issues for dynamic RTS". **[read]** — [HyRTS paper](https://lingming.cs.illinois.edu/publications/icse2018.pdf)
- Results: HyRTS selects 18.35% of tests vs 27.18% for file-level RTS (8.83pp fewer); offline testing time 42.87% vs 54.35% of the original (21.1% faster). **[read]** — [HyRTS paper](https://lingming.cs.illinois.edu/publications/icse2018.pdf)
- Going finer still (basic-block level) did not pay: it cost more analysis time and sometimes had to fall back to running everything. **[read]** — [HyRTS paper](https://lingming.cs.illinois.edu/publications/icse2018.pdf)

**Dynamic language data point (2026)**
- NameRTS for Python (Wang, Pradel, Liu; arXiv 25 May 2026): "Python's dynamic typing makes precise call-graph construction difficult, which can cause call-graph-based RTS to miss affected tests"; a static call-graph tool they cite recovered only 49% of call edges observed at run time. Their name-reachability approach (no call graph, no type inference) skips 69.90% of test files, cuts end-to-end time 45.59%, and selects all affected tests on 99.6% of 500 commits; file-level BabelRTS is safe on only 76.6% of commits. **[read]** (abstract and intro) — [NameRTS, arXiv 2605.25356](https://arxiv.org/pdf/2605.25356)
- The same paper cites prior findings that only about 7.8% to 17.4% of tests are relevant to a typical change. **[read]** — [NameRTS, arXiv 2605.25356](https://arxiv.org/pdf/2605.25356)

### Inferences
- The consistent result across a decade: coarse-but-cheap dependency granularity (file/class/package) wins end to end, because selection cost matters as much as selection size, and finer granularity multiplies the ways to be unsafe. A solo developer should expect a ceiling of roughly "run 20-30% of tests, save 30-50% of time" from safe selection on a typical codebase, with the benefit vanishing for suites under about a minute.
- Safety percentages in this literature are mostly "agreement with a dynamic tool" or "agreement with a constructed ground truth", not proofs. No mainstream research tool surveyed here ships a mechanised safety proof; "safe" in practice means "safe modulo reflection, native code, external state and non-determinism".
- Static tools fail on what cannot be resolved from the program text (reflection, string-built names); dynamic tools fail on what they do not instrument (network, DB, time, randomness, files in formats they do not hash) and on tests that take a different path next time for non-code reasons.

### Gaps
- I did not find quantified unsafety rates for DB- or external-service-dependent tests in the Java RTS papers; the papers name the hole but evaluate on unit-test-heavy open-source projects.
- FaultTracer's own paper was not read; its numbers here come only via the Ekstazi and HyRTS comparisons. A figure of 83.30% test-level reduction for FaultTracer appeared in a search snippet from a different (mutation-testing) study and should not be relied on.
- No RTS study for Ruby/Rails was found in this research pass (not searched specifically; another researcher may cover it).

## 3. Is it really *types* that give you this, or the dependency / call graph?

### Takeaway
It is the dependency graph that does the selecting; types are not used to decide which tests are affected. What a static type system (plus language restrictions) contributes is making that graph *complete and statically resolvable* (every reference resolves at compile time, no string-based dispatch), and an effect system additionally certifies that the graph is the *only* input to a test. So the accurate form of the hypothesis is "from resolvable references plus tracked effects", not "from types".

### Cited Findings
- In statically typed Java, static class-level RTS is almost as safe as dynamic (0.2% of revisions with a miss), and the misses come precisely from the features that escape the type system's static resolution: reflection and excluded libraries. **[read]** — [Legunsen et al. FSE 2016](https://mir.cs.illinois.edu/farah/publications/fse16_static.pdf)
- Static types do not fix *imprecision*: dynamic dispatch forces static RTS to over-select (ClassSRTS precision violations in 33.0% of revisions; better call-graph algorithms only moved MethSRTS from 48.8% to 43.4% selected). **[read]** — [Legunsen et al. FSE 2016](https://mir.cs.illinois.edu/farah/publications/fse16_static.pdf)
- Without static types, call-graph construction is the bottleneck (49% of runtime call edges recovered statically in Python), but a safe selection is still obtainable by abandoning the call graph and over-approximating on *names* (99.6% of commits safe). So types are not strictly necessary for safety, only for a tight graph. **[read]** — [NameRTS, arXiv 2605.25356](https://arxiv.org/pdf/2605.25356)
- Unison gets "100% accurate" per-definition dependency tracking not from type inference but from content addressing: "Our definitions are identified by their implementation, not their name", and tests are cached "according to their Unison hash". The type system's role is separate: it "won't let you do I/O" in the cached expressions. **[read]** — [Unison tour](https://www.unison-lang.org/docs/tour/)
- Go's test cache is sound-ish with no help from types or purity at all: it combines a content hash of the test binary (the dependency closure, as compiled) with a runtime log of env vars and files touched. **[read]** — [cmd/go/internal/test/test.go](https://github.com/golang/go/blob/master/src/cmd/go/internal/test/test.go)
- Method-level selection is unsafe even with full type information unless dispatch-changing edits (added/removed overriding methods) are handled specially. **[read]** — [Ekstazi paper](https://users.ece.utexas.edu/~gligoric/papers/GligoricETAL15Ekstazi.pdf); [HyRTS paper](https://lingming.cs.illinois.edu/publications/icse2018.pdf)

### Inferences
- Decomposing "safe selection" into three required properties, and which language feature supplies each:
  1. *Complete static reference graph* (every use of a definition is visible without running the code): supplied by static name resolution and the absence of reflection, `eval`, string-keyed dispatch, monkey-patching and implicit global registration. Static typing usually comes bundled with this but is not the same thing (Java has types and reflection; Elm/Unison have types and none of the escapes).
  2. *Stable identity for "changed"*: supplied by content hashing of definitions (Unison) or of build artefacts (Go, Bazel, dune, Nix). Types help here only indirectly (interface/ABI hashes let a build system cut off recompilation when an implementation changes but its interface does not, which matters for compilation, not for test results: a body change must still re-run tests).
  3. *No inputs outside the graph* (hermeticity/determinism): supplied by purity or an effect system; in impure languages it is approximated by sandboxing or by runtime tracing of files and env vars.
- Dynamic dispatch, type classes/traits and higher-order functions all make the static graph over-approximate (any implementation that could be called counts as a dependency). In a content-addressed language the instance actually used is resolved at the definition site, so this imprecision largely disappears; in a class-based OO language it does not.
- For a dynamically typed, reflective, DB-backed codebase (e.g. Rails), properties 1 and 3 both fail statically, which is why practical tools there are dynamic (per-test coverage maps) or heuristic rather than formal.

### Gaps
- I found no paper that isolates the contribution of static typing to RTS safety in a controlled comparison (same technique, typed vs untyped language); the claim rests on comparing Java-literature results with the 2026 Python paper.

## 4. Pure / content-addressed languages and build systems: how does automatic test caching actually work, and where does it stop?

### Takeaway
Unison is the one language where the hypothesis is implemented as stated: pure tests are cached by the hash of their code, and only tests whose dependency hashes change re-run; IO tests are explicitly outside the scheme. Everything else mainstream (Go, Bazel, dune, Nix) does the same thing one level up, at package/target granularity, by hashing declared or observed inputs, and is sound only as far as tests are hermetic. Cargo and Elm have no built-in result caching.

### Cited Findings
**Unison**
- "Unison caches test results unless the functions in a particular test's dependency graph receive a new hash"; running `test` again "will simply report the cached results". **[read]** — [Unison docs: Testing](https://www.unison-lang.org/docs/usage-topics/testing/)
- A test is a watch expression of type `[Result]` (values `Ok`/`Fail`). **[read]** — [Unison docs: Testing](https://www.unison-lang.org/docs/usage-topics/testing/)
- Limit: "regular unit tests can't access any abilities that would cause the test to give different results each time it's run" (IO is the example); code that uses IO is tested through `io.test` / `io.test.all` instead. The page does not say those are cached. **[read]** — [Unison docs: Testing](https://www.unison-lang.org/docs/usage-topics/testing/)
- Tour: tests "had been run previously and cached according to their Unison hash"; they "are deterministic and won't actually rerun until the code they depend on changes"; section "Only affected tests are rerun on `update`" claims "The dependency tracking for determining whether a test needs rerunning is 100% accurate" and is per individual definition. UCM prints "Cached test results (`help testcache` to learn more)". **[read]** — [Unison tour](https://www.unison-lang.org/docs/tour/)
- Watch expressions are cached the same way, "keyed by the hash of each expression", justified by "When an expression has no side effects, its result is deterministic"; "Unison's type system won't let you do I/O inside one of these watch expressions." **[read]** — [Unison tour](https://www.unison-lang.org/docs/tour/)
- A commenter in the Unison 1.0 Hacker News thread (Nov 2025) describes the cache as keyed by the expression hash with the pass/fail result as value, and says IO tests run every time. **[snippet]** (community source, not official) — [HN: Unison 1.0](https://news.ycombinator.com/item?id=46049722)

**Go (`go test`), the mainstream example; described from the docs and the current source**
- Scope: "In package list mode only, go test caches successful package test results". Granularity is the whole *package* test binary, not individual tests, and failures are never cached. **[read]** — [cmd/go docs](https://pkg.go.dev/cmd/go)
- Match rule: same test binary and flags drawn only from a "cacheable" set (-benchtime, -coverprofile, -cpu, -failfast, -fullpath, -list, -outputdir, -parallel, -run, -short, -skip, -timeout, -v); any other flag disables caching; `-count=1` is the idiomatic bypass. **[read]** — [cmd/go docs](https://pkg.go.dev/cmd/go); [test.go](https://github.com/golang/go/blob/master/src/cmd/go/internal/test/test.go)
- "Tests that open files within the package's module or that consult environment variables only match future runs in which the files and environment variables are unchanged." **[read]** — [cmd/go docs](https://pkg.go.dev/cmd/go)
- Mechanism (source): a two-level lookup. Level 1 key `testID` = hash of the test binary's content ID (or of the linker inputs, as a proxy that avoids relinking) + cacheable args. That finds the *log* of env vars and files the test consulted last time, written by the test process via `-test.testlogfile` (the `testing` package's testdeps hooks record `getenv`, `stat`, `open`, `chdir`). Level 2 key = `testID` + `testInputsID`, a hash over the current values of those logged inputs. `GODEBUG` is always included. **[read]** — [test.go (`tryCacheWithID`, `computeTestInputsID`)](https://github.com/golang/go/blob/master/src/cmd/go/internal/test/test.go)
- Soundness gaps visible in the source: (a) regular files are *not* content-hashed: "Because files might be very large, do not attempt to hash the entirety of their content. Instead assume the mtime and size ... are good enough"; (b) a file modified less than 2 seconds ago makes the result uncacheable (mtime-precision guard); (c) files outside the module/GOPATH/GOROOT root are skipped ("Do not recheck files outside the module ... root"); (d) only the four logged operations are inputs, so network, databases, clocks, randomness and files read by subprocesses are invisible. **[read]** — [test.go (`hashOpen`, `computeTestInputsID`)](https://github.com/golang/go/blob/master/src/cmd/go/internal/test/test.go)
- "the build cache does not detect changes to C libraries imported with cgo." Debug aids: `GODEBUG=gocachetest=1` prints reuse decisions; `gocacheverify=1` rebuilds and compares; `go clean -testcache` expires results. **[read]** — [cmd/go docs](https://pkg.go.dev/cmd/go)

**Bazel (and Haskell/any language under it)**
- `--cache_test_results` defaults to `auto`: a test is re-run only if Bazel detects a change in the test or its dependencies, it is marked `external`, multiple runs were requested, or it previously failed. **[snippet]** — [Bazel user manual](https://bazel.build/docs/user-manual)
- Rationale is hermeticity: an action's cached output is reusable while its declared inputs are unchanged. **[snippet]** — [Bazel: Hermeticity](https://bazel.build/versions/7.7.3/basics/hermeticity)
- Bazel does not *detect* non-hermeticity; tests touching undeclared external systems must be tagged (`external`) by the author or they will be served as cached passes. **[snippet]** — [Aspect Build: Hermeticity trade-offs](https://aspect.build/learning/bazel-201/hermeticity)
- In the Rust internals thread, a Bazel user summarises: "Only successful runs are cached"; key = test binary, env vars, flags, declared runtime files; "Files which don't appear in the dependency graph are ignored." **[read]** — [Rust internals thread, Jan 2025](https://internals.rust-lang.org/t/cargo-idea-cli-option-to-only-rerun-tests-in-crates-with-changes/22108)

**Haskell**
- GHC's recompilation avoidance is fingerprint-based: MD5 fingerprints of each interface file and of each declaration; if the fingerprints a module depended on are unchanged, "Compilation IS NOT required". This is compile-time only; it does not cache test results. **[snippet]** — [GHC User's Guide: separate compilation](https://ghc.gitlab.haskell.org/ghc/doc/users_guide/separate_compilation.html)
- rules_haskell (Bazel) extracts the ABI hash from `.hi` files into separate `.abi` files so Bazel can skip recompiling dependents when the interface is unchanged (Tweag, Nov 2022); its docs credit Bazel test-result caching for only re-running tests whose dependencies were modified. **[snippet]** — [Tweag: Recompilation avoidance in rules_haskell](https://www.tweag.io/blog/2022-11-03-blog_recompilation/); [rules_haskell: Is Bazel right for me?](https://rules-haskell.readthedocs.io/en/latest/why-bazel.html)
- A per-test cache for Haskell exists as a third-party tasty ingredient, `tasty-cache` ("Cache tests based on their source dependency tree; only re-run when source meaningfully changed"), using fingerprints from GHC `.hie` files. Maturity unknown. **[snippet]** — [silky/tasty-cache](https://github.com/silky/tasty-cache)

**OCaml / dune**
- Test actions are attached to the `runtest` alias and are not re-executed when their dependencies are unchanged; `dune runtest --force` exists to force re-execution. **[snippet]** — [dune-runtest man page](https://manpages.debian.org/testing/ocaml-dune/dune-runtest.1.en.html)
- Dependencies are *declared* (`(deps ...)`: files, globs, aliases, `source_tree`, packages); cram tests always run sandboxed, so an undeclared dependency is simply absent rather than silently read. **[snippet]** — [dune: Cram tests](https://dune.readthedocs.io/en/stable/reference/dune/cram.html); [dune: Dependency specification](https://dune.readthedocs.io/en/stable/concepts/dependency-spec.html)
- Shared-cache default is `enabled-except-user-rules`; `--cache-check-probability` re-runs rules at random to check reproducibility against the cache. **[snippet]** — [dune-runtest man page](https://manpages.debian.org/testing/ocaml-dune/dune-runtest.1.en.html)

**Rust / Cargo**
- Cargo has no test-result caching or change-based selection. In a January 2025 internals thread proposing `cargo test --incremental`, Cargo maintainer epage said "We could track the fingerprint for a test binary since last run and re-run if the fingerprint is now different" but "Cargo has no knowledge of tests" (individual tests live inside libtest), tying finer support to stabilising libtest JSON output. No decision was reached; the thread auto-closed. **[read]** — [Rust internals thread](https://internals.rust-lang.org/t/cargo-idea-cli-option-to-only-rerun-tests-in-crates-with-changes/22108)
- Obstacles raised there: non-code inputs, `inventory`-style global registration, trait impls outside a type's module, tests using databases or `.git` history, tests spawning binaries; proposed remedy is opt-in declaration of external inputs (like build scripts' `rerun-if-changed`). **[read]** — [Rust internals thread](https://internals.rust-lang.org/t/cargo-idea-cli-option-to-only-rerun-tests-in-crates-with-changes/22108)
- cargo-nextest advertises filterset-based selection (e.g. `rdeps()` over the crate graph) and re-running failures, not change-based result caching. **[snippet]** — [nexte.st](https://nexte.st/)
- Third-party tools: `cargo-difftests` (per-test selection from LLVM coverage; latest release noted 0.6.1, Feb 2024) and package-level tools such as `cargo-tia`. **[snippet]** — [cargo-tia README](https://github.com/agentools-labs/cargo-tia)
- Crate granularity is often too coarse: in pnpm's Rust workspace a core-crate change selects 95% or more of tests via `rdeps()`; another project reported 96% or more of test-seconds still selected. **[snippet]** (project PRs/issues, anecdotal) — [pnpm PR #18407](https://github.com/pnpm/pnpm/pull/18407); [forge-ci issue #191](https://github.com/forge-ci/ci.yml/issues/191)

### Inferences
- Three distinct designs exist, in decreasing order of formal strength:
  1. *Prove hermeticity, hash code* (Unison): the type system rules out effects, so code hash alone is a complete cache key, per definition. Exact for pure tests; silent on IO tests.
  2. *Enforce hermeticity, hash declared inputs* (Bazel, dune sandbox, Nix): inputs are declared and a sandbox makes undeclared ones unavailable (to the degree the sandbox is tight). Target/package granularity.
  3. *Observe inputs at run time* (Go, Ekstazi): run the test once, log what it touched, re-run when those change. Needs no declarations, but only sees what it instruments, and assumes the next run would touch the same things.
- Go demonstrates that a mainstream, impure language can ship automatic test caching that is useful by default, by accepting package granularity and an explicitly leaky input model (mtime+size, in-module files only, no network awareness). It is "sound-ish", not sound.
- Granularity is the practical limit in compiled languages: the natural cache unit is the test *binary* (Go package, Rust crate, Bazel target). Per-test selection needs either per-definition identity (Unison) or per-test coverage tracing (Ekstazi, cargo-difftests).
- Haskell is pure but gets no Unison-style test cache out of the box: purity is necessary but the toolchain must also give definitions stable identities and know which tests are pure (most Haskell test suites run in `IO`).

### Gaps
- Elm: I found no primary source saying whether `elm-test` caches results; searches returned only examples of running elm-test inside a Nix `checkPhase`. I believe elm-test re-runs everything each time, but could not source it.
- Nix: not sourced directly here. The general model (a derivation including its `checkPhase` is rebuilt only when its input hash changes, so tests are cached at whole-package granularity) is well known but I did not retrieve a primary citation in this pass.
- Unison: I could not retrieve the `help testcache` text or documentation stating whether `io.test` results are ever cached; whether property tests using `Random` inside `test.verify` are seeded deterministically is also not stated on the pages read (it must be for caching to be valid, but that is inference).
- dune: I did not confirm from a primary page whether `(test)` stanza results participate in the *shared* cache or only in the local "action already up to date" check.
- The Bazel and dune claims are snippet-level; the report writer should treat the exact flag semantics as accurate to the linked manuals but unverified line by line.

## 5. Effect systems (Koka, Unison abilities, Haskell IO): can a tool prove a test is hermetic?

### Takeaway
Yes, in principle, and Unison does exactly this in production: a test whose type admits no IO-like ability is deterministic by construction, which is what licenses hash-keyed caching. Effect types give a one-directional guarantee (an effect absent from the type cannot happen), which is precisely the direction test caching needs. The limits are escape hatches and the fact that interesting tests often need effects.

### Cited Findings
- Unison ties cacheability to the absence of abilities: regular tests "can't access any abilities that would cause the test to give different results each time it's run"; IO tests go through a separate command. **[read]** — [Unison docs: Testing](https://www.unison-lang.org/docs/usage-topics/testing/)
- "Unison's type system won't let you do I/O inside one of these watch expressions", nor "anything else that would make the result change from one evaluation to the next". **[read]** — [Unison tour](https://www.unison-lang.org/docs/tour/)
- Koka infers effects per function without annotations; `total` is the empty effect row (mathematically total function), while `pure` is the row of `exn` and `div` (may throw or diverge), corresponding to Haskell's notion of purity. **[snippet]** — [The Koka book](https://koka-lang.github.io/koka/doc/book.html); [Leijen, "Koka: Programming with Row-polymorphic Effect Types"](https://arxiv.org/pdf/1406.2061)
- Koka can hide local mutable state: a function using a local heap is still inferred `total` when the state cannot escape (the `st<h>` effect is discharged). **[snippet]** — [Koka guide](https://github.com/koka-lang/koka/blob/master/doc/rise4fun/guide.kk.md)
- Leijen reports that in practice side effects were confined to a few driver functions, with most code inferred `total`. **[snippet]** — [Leijen, MSR 2013](https://www.microsoft.com/en-us/research/wp-content/uploads/2016/02/koka-effects-2013.pdf)
- Direction of the guarantee: a listed effect is a "may happen" upper bound; an effect not in the signature is ruled out. **[snippet]** (MSc thesis, secondary) — [arXiv 2412.19826](https://arxiv.org/pdf/2412.19826)
- Contrast, no effect tracking: Bazel cannot detect an undeclared network call; the test author must tag it, otherwise a stale `(cached) PASSED` is served. **[snippet]** — [Aspect Build: Hermeticity trade-offs](https://aspect.build/learning/bazel-201/hermeticity)

### Inferences
- An effect system turns "controlled regression testing" from an assumption into a checked property: `test : [Result]` with an empty/pure effect row means the result is a function of the code's hash alone. This is the precise sense in which the developer's hypothesis is correct: *types (of effects) prove the test hermetic; the dependency graph then says which hermetic tests to re-run.*
- For Haskell the analogous static fact is "the test's type does not mention `IO`" (e.g. a QuickCheck property over pure functions). In practice it is weaker as a tool guarantee because of `unsafePerformIO`, FFI and Template Haskell (compile-time IO), and because common test frameworks run test trees in `IO` anyway. I did not source this; treat as informed inference.
- Effect rows also suggest a middle tier that no tool surveyed implements end to end: tests whose only effects are *declared and enumerable* (e.g. "reads these fixture files", "talks to an in-memory handler for the DB ability") could be cached by code hash plus a hash of those inputs. With algebraic effects/abilities, an IO-using function can be tested purely by supplying a pure handler, bringing it back into the cacheable class.
- Divergence and exceptions (`div`, `exn`) do not harm cache validity: a deterministic failure or timeout is still a deterministic result.

### Gaps
- No source found for a Koka tool that actually uses inferred effects to cache or select tests; Koka evidence here is about the type system only.
- No primary source retrieved on Haskell-specific hermeticity proofs for tests (Safe Haskell, etc.).
- Koka citations are snippet-level.

## 6. ML-based / predictive test selection as the non-formal alternative: what precision/recall do they report?

### Takeaway
Industrial monorepos have largely given up on pure dependency-based ("safe") selection as too imprecise: almost everything transitively depends on changed code, yet about 99% of selected tests pass. Meta's learned selector runs under a third of the dependency-selected tests while catching over 95% of individual failures and over 99.9% of faulty changes; Google's data shows failures concentrate close to the change in the dependency graph. These are explicitly unsafe-by-design, with a full run kept as a backstop.

### Cited Findings
**Meta: "Predictive Test Selection" (Machalica, Samylkin, Porth, Chandra; arXiv Oct 2018, ICSE-SEIP 2019)**
- Abstract: reduces infrastructure cost of testing code changes "by a factor of two, while guaranteeing that over 95% of individual test failures and over 99.9% of faulty changes are still reported back to developers". **[read]** — [arXiv 1810.05286](https://arxiv.org/pdf/1810.05286)
- "The test selection procedure selects fewer than a third" of the tests that build-dependency-based selection would choose; i.e. the baseline is already the safe transitive-dependency set, not the whole suite. **[read]** — [arXiv 1810.05286](https://arxiv.org/pdf/1810.05286)
- Why the safe baseline is wasteful: "almost 99.9% of test targets selected by build-dependency-based selection strategy pass". **[read]** — [arXiv 1810.05286](https://arxiv.org/pdf/1810.05286)
- Metrics are defined as TestRecall (probability of catching an individual failing test) and ChangeRecall (probability of catching a faulty change with at least one selected failing test); the authors argue change recall is usually the one that matters. Flaky tests are a major complication for training and evaluation. **[read]** — [arXiv 1810.05286](https://arxiv.org/pdf/1810.05286)
- Engineering blog (21 Nov 2018): catches more than 99.9% of regressions while running a third of the tests that transitively depend on modified code; doubled testing-infrastructure efficiency. **[snippet]** — [Engineering at Meta blog](https://engineering.fb.com/2018/11/21/developer-tools/predictive-test-selection/)

**Google: "Taming Google-Scale Continuous Testing" (Memon et al., ICSE-SEIP 2017)**
- Of 5.5 million affected tests in the study period, "only 63K ever failed; the rest never failed even once". **[read]** — [Google research PDF](https://research.google.com/pubs/archive/45861.pdf)
- Only 1.23% of test executions actually found a breakage (or a fix); the pass:fail ratio per change is 99:1; 91.3% of test targets passed at least once and never failed. **[read]** — [Google research PDF](https://research.google.com/pubs/archive/45861.pdf)
- "test targets that are more than a distance of 10 (in terms of number of dependency edges) from the changed code hardly ever break"; most shortest-path distances are between 5 and 10, with values as high as about 40. **[read]** — [Google research PDF](https://research.google.com/pubs/archive/45861.pdf)
- Other predictors: frequently modified files, and particular authors/tools, correlate with breakages. **[read]** — [Google research PDF](https://research.google.com/pubs/archive/45861.pdf)
- A 2019 follow-up from Google assesses transition-based (history-based) selection algorithms and builds on the dependency-distance finding. **[snippet]** — [Assessing Transition-based Test Selection Algorithms at Google, ICSE-SEIP 2019](https://mpapad.github.io/publications/pdfs/ICSE-SEIP2019.pdf)

### Inferences
- "Precision" in the classical RTS sense is very poor for safe dependency-based selection at scale (about 1 in 100 to 1 in 1000 selected tests fails). ML selection trades a small, measured recall loss for a 2-3x cost reduction. Neither paper reports a classical precision figure for the learned selector; they report recall at a chosen selection budget.
- The two approaches compose rather than compete: Meta's model *starts from* the safe dependency set and prunes it. A safe selector defines the candidate set; a predictor (or simple heuristics such as dependency distance and recent failure history) orders or prunes within it; a periodic full run catches what was pruned.
- These results come from monorepos with millions of tests and abundant failure history for training. A solo developer has neither the scale problem nor the training data; the transferable parts are the cheap heuristics (graph distance, "tests that failed recently", "files that change often") and the architecture (fast unsafe pre-merge selection plus full post-merge run).
- Predictive selection gives a statistical guarantee over a distribution of changes, not a per-change guarantee; a pure/content-addressed language gives a per-change guarantee for the pure subset. For effectful integration tests, no formal method surveyed here does better than "declare/observe inputs and hope they are complete".

### Gaps
- No post-2019 primary numbers from Meta or Google were retrieved in this pass; the figures above are 2017-2019 and may not reflect current practice in December 2026.
- No per-change precision figure (fraction of selected tests that fail) is reported for Meta's learned selector in the sections read.
- Commercial predictive-selection products (e.g. Gradle Develocity, Launchable) were not researched; a vendor-blog figure of "84% time saved at 90% of failures found" surfaced in search but is unverified marketing and should not be attributed to Meta.
