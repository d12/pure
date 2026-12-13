# Prior art: language + web framework + database with exact test selection, provable correctness and provable equivalence

Research date: 2026-12-13. Web research only; nothing here was run locally.

**Evidence tags.** `[read]` = the primary page was fetched and read (through a fetch tool that summarises the page, so exact wording and numbers are worth re-checking before quoting). `[snippet]` = taken from a search-result summary only; the primary page was not opened. `[recall]` = background knowledge, not fetched in this session; the URL is where to check it.

**The target system, for reference.** (1) the exact set of tests affected by a change is always known; (2) correctness can be formally proven; (3) equivalence of two implementations can be formally proven; optimise for correctness, build time, execution speed and binary size, not ergonomics (agents write the code).

---

## 0. Overall takeaways

1. **Goal (1) is solved for pure code and nowhere else.** Unison (per definition, by content hash) and Roc 0.1.0 (per module/file) cache test results soundly because the language guarantees the test is a deterministic function of hashed code. Both exclude tests that do real IO. No system found caches test results at function-call granularity *through a database*.
2. **The missing piece for (1) exists in Convex, but is not applied to tests.** Convex records, per query/mutation execution, the index ranges it scanned (a read set), and reuses a cached result exactly while no later write intersects that read set. That is the mechanism an "exact test selection through the database" design needs: test result = f(code hashes, arguments, read set contents). Convex's own test library (`convex-test`) is a separate JS mock that does not use it.
3. **Skip/SkipLabs is the closest whole-runtime design** (deterministic mappers over tracked collections, "from-scratch consistency", per-key read tracking including absence reads), and in 2026 it is explicitly aimed at agent-written code. Its determinism rule is stated for developers, not shown to be enforced, on the pages read.
4. **Goal (2) is practical in 2026 only with large agent budgets and a small trusted spec.** Agent-written proof at 10^5–10^8 lines is reported (CompCert port to Lean in ~6 weeks; 180M lines of Rocq across 123 libraries; a 17M-line Lean proof of RH), but benchmark success on fresh spec-to-verified-code tasks is far from 100% (Lean 7.8–27%, Verus 11.7–44%, Dafny 40–82% depending on benchmark), and a 14-day four-agent attempt at a verified JS→WASM compiler did not close its proofs.
5. **Goal (3) is decidable only for restricted fragments.** SQL: conjunctive queries and a few extensions; state-of-the-art provers prove 67–96% of benchmark pairs and only ~40% of LLM-generated rewrites. General programs: bounded or incomplete methods (Alive2, regression verification, equality saturation). A design that wants "always provable" equivalence must restrict the language (total, loop-free or structurally recursive, finite domains) or accept "proved / refuted / unknown".
6. **Verified languages are slow web servers today.** Lean's `Std.Http` is 4–72x behind Go in a third-party benchmark; Ur/Web is the one statically-checked web+SQL language with competitive TechEmpower numbers, and its repo has had no commit since March 2024.
7. **Riemann Hypothesis: no credible source for a disproof.** What exists in Nov–Dec 2026 is claimed, Lean-checked *proofs* (Alpöge with Claude; OpenAI), not accepted by journals or the Clay Institute. See section 8.

---

## 1. Incremental computation with exact dependency tracking and early cutoff

**Takeaway.** The algorithms are settled (dynamic dependencies recorded during execution, verifying or constructive traces, early cutoff by comparing recomputed outputs). They are exact *relative to what the runtime can observe*: every one of them relies on the tracked function being deterministic and reading state only through tracked APIs, and none of the general-purpose libraries enforce that. Applied to test results, the granularity in production is file/module/target (Ekstazi, testmon, Bazel), not function call.

### Salsa (rust-analyzer, ty/Red-knot)
- Guarantee/how: one global revision counter; each memoised tracked function stores its value plus the dependencies it read and the revision they last changed; on a later call it re-executes only if a dependency changed or may have changed. https://salsa-rs.github.io/salsa/reference/algorithm.html [read]
- Early cutoff ("backdating"): if a re-executed function returns a value equal to the old one, its changed-at revision is not advanced, so dependants are not re-run (example: a comment edit re-runs `parse_module` but not `type_check`). Same URL [read]
- Durability: inputs carry a durability level; if only low-durability inputs changed, results depending only on high-durability inputs are validated without walking edges. Same URL [read]
- Limit: the algorithm page states no determinism requirement explicitly; it is implied by backdating. Same URL [read]
- Status: rust-analyzer ported to the rewritten Salsa in PR #18964 (Jan 2025); memory rose ~2000 MB → 2201 MB on analysis-stats, mixed speed results. https://github.com/rust-lang/rust-analyzer/pull/18964 [snippet]
- Status: "Salsa 3.0" plan lists fixed-point cycle solving, coarse-grained dependencies and GC of interned values as done; crates.io 0.28.6 reported on 2026-11-22. https://hackmd.io/2JAvBga5TBe1g9vAEACiyg and https://github.com/opentidehq/opentide/issues/1776 [snippet]
- rustc's red-green scheme (green = proven still valid, red = changed after re-evaluation) is the same idea. https://rustc-dev-guide.rust-lang.org/queries/incremental-compilation-in-detail.html [snippet]

### Adapton, self-adjusting computation (Acar), Jane Street Incremental
- Adapton (PLDI 2014, Hammer, Khoo, Hicks, Foster): demand-driven (lazy) change propagation over a demanded computation graph; favoured over eager self-adjusting computation on interactive, lazy workloads. http://matthewhammer.org/adapton/adapton-pldi2014.pdf [snippet]
- Nominal Adapton (OOPSLA 2015): first-class names decide which sub-computations are reused; modest gain, and some workloads only pay the naming cost. https://arxiv.org/html/1503.07792v4.pdf [snippet]
- Limits reported by a 2026 paper: Adapton separates dirtying and recomputation phases; Acar-style SAC needs a global order-maintenance structure, so reordered or shared sub-computations incrementalise poorly. https://arxiv.org/pdf/2603.19560 [snippet]
- SAC overhead: from-scratch runs cost "a moderate constant factor" more; no figure found. https://www.mrlatte.net/en/research/2026/08/25/incremental-computation-propagation/ [snippet]
- Jane Street Incremental: DAG of `Var`s and `map`/`bind` nodes; explicit `stabilize()`; only observed nodes are recomputed; cutoffs stop propagation when a recomputed value is identical; Bonsai is built on it. Secondary source only: https://www.mrlatte.net/en/research/2026/08/25/incremental-computation-propagation/ [snippet]; repository https://github.com/janestreet/incremental [recall]

### Build Systems à la Carte (Mokhov, Mitchell, Peyton Jones)
- Classification: verifying traces record a hash of the result (Ninja, Shake); constructive traces record the value (CloudBuild, Bazel); deep constructive traces (Buck, Nix) lose early cutoff because they skip intermediate results. https://www.microsoft.com/en-us/research/wp-content/uploads/2018/03/build-systems.pdf [snippet]
- The design the authors single out as not yet built: suspending scheduler + constructive traces = cloud-capable, minimal, early cutoff, monadic (dynamic) dependencies. Same URL [snippet]. This is the design point a test-result cache wants.

### Bazel Skyframe
- A SkyFunction signals a missing dependency by a null `getValue()` and is restarted from the start once it is computed; evaluated dependencies stay cached. https://bazel.build/versions/7.7.3/contribute/codebase [snippet]
- Invalidation marks all transitive dependants possibly dirty, then "change pruning" revives nodes whose re-evaluated value is identical. https://bazel.virtuslab.com/book/2~4~1/ [snippet]
- Limit: unmodelled host state read by an action lets a result be reused "under a false identity". https://bazel.virtuslab.com/book/2~4/ [snippet]
- Concrete hole fixed in 2026: PR #30877 (side-effect downloads not recorded by Skyframe). https://github.com/bazelbuild/bazel/pull/30877 [snippet]
- Test caching is per test target, keyed on declared inputs. https://bazel.build/reference/command-line-reference [recall]

### Skip language and SkipLabs runtime (depth)
- Original Skip (Facebook, 2015–2018): "memoization with computation-dependent invalidation"; a memoised function's inputs and outputs must be *frozen* (deeply immutable), enforced by the type system; effect tracking separates non-deterministic sources from sources that can signal change. https://skiplang.com/blog.html and https://news.ycombinator.com/item?id=18077612 [snippet]
- Skip framework today: services are a reactive computation graph; **collections** (key → values, arbitrary JSON) are vertices, **mappers** are edges; eager collections are always current, lazy collections compute per queried key. https://skiplabs.github.io/skip/docs/introduction [read]
- Guarantee claimed: "from-scratch consistency" (the result equals what a non-reactive computation over the current input would give). Requirement: mappers must be deterministic and side-effect free. The page states this as a rule and does not say how it is enforced. Same URL [read]
- Dependency tracking detail (SKStore guide PR, merged 2026-11-27): a table maps each read primitive (`getArray`, `getIter`, `getArrayFilter`, `size`, `isEmpty`, `items`, `rangeOpt`, `unsafeGet*`) to the `Path` it tracks, **including absence reads**; scheduling is glitch-free via `TimeStack`. https://github.com/SkipLabs/skip/pull/1820 [read]
- What breaks incrementality, per the same guide: whole-directory reads (`dir.items(ctx)`, O(N²) fan-out), single-key aggregation instead of `mapReduce`, unstable mapper closures (defeat `reuseDir`), dense indices as keys, `unsafeGet*` in callbacks. Same URL [read]. The guide is written for agents ("source-verified reference").
- Compiler: an "incremental backend" PR landed 2026-11-04; release builds still use the sequential backend. https://github.com/SkipLabs/skip/pull/1575 [snippet]
- Product: Skipper launched 2026-06-01 (press release): one prompt → running, "validated" service on the Skip runtime; no validation mechanism or numbers given. Roadmap, unshipped at launch: SKJS (sound TypeScript-compatible type system), in-place incremental updates, "full codebase awareness" late 2026. $8M seed (Amplify). https://finance.yahoo.com/sectors/technology/articles/skiplabs-launches-skipper-runtime-era-160000531.html [read]
- License/languages: MIT; TypeScript, Python, Java bindings. https://skiplabs.tech/ [snippet]
- Gap: no performance numbers found on any page read; no evidence that test results are stored as reactive resources.

### Has anyone applied this to test results at function-call granularity?
- Regression test selection (RTS) is framed as memoisation at file level: Ekstazi skips a test when none of its dynamically observed file dependencies changed; claims safety for code and file-system changes; overhead can erase the gain (Cucumber: 12% of tests ran, 99% of the wall time). https://users.ece.utexas.edu/~gligoric/papers/GligoricETAL15Ekstazi.pdf [snippet]
- Finer is not automatically better: a 2016 static-RTS study found class-level beat method-level on both safety and precision. https://www.cs.cornell.edu/~legunsen/pubs/LegunsenETAL16StaticRTSStudy.pdf [snippet]
- NameRTS (ISSTA 2026): function-level for Python; 66.65% precision vs 20.77% for a safe file-level baseline; **safe on 99.6% of commits, i.e. not exact**. https://arxiv.org/pdf/2605.25356 [snippet]
- pytest-testmon in one cited study caught 131 of 151 result-changing tests (~87%); testmon and Datadog fall back to full runs when lock files, config, fixtures or schemas change; data files are a known gap. https://github.com/Fazlibeqir/agent-relay/issues/110 and https://github.com/microsoft/apm/issues/4513 [snippet]
- Closest to "function-call memo with database state": US patent 10621163 (reuse a stored function result while its other data sources, versioned per database value, are unchanged). https://image-ppubs.uspto.gov/dirsearch-public/print/downloadPdf/10621163 [snippet]
- **Gap:** no production system found that memoises test results per function call with tracked database reads. Unison (definition level, pure only) and Roc (module level, pure only) are the nearest; see section 2.

---

## 2. Content-addressed code

**Takeaway.** Hashing definitions by content gives exact invalidation for free, *for the pure fragment*. Every system here stops at the IO boundary: tests that perform effects are either forbidden from the cache (Unison) or not yet simulated (Roc).

### Unison (depth)
- Guarantee: "Unison caches test results unless the functions in a particular test's dependency graph receive a new hash"; re-running `test` prints "Cached test results (`help testcache` to learn more)". https://www.unison-lang.org/docs/usage-topics/testing/ [read]
- Scope: regular tests "can't access any abilities that would cause the test to give different results each time it's run"; IO-using code is tested with `io.test` / `io.test.all`. Same URL [read]. The page does not say `io.test` results are cached, and nothing found says they are.
- `io.test` takes a delayed IO computation returning `test.Result`, one test per invocation; `io.test.all` runs all IO tests in the branch. https://www.unison-lang.org/docs/ucm-commands/io-test/ [snippet]
- Watch expressions are also "looked up in the evaluation cache" on each save. https://www.unison-lang.org/docs/usage-topics/testing/ [read]
- Third-party illustration of partial invalidation: 18 tests, 13 cached, 5 re-run. https://gvolpe.com/blog/unison-forex/ [snippet]
- 2026 change to how purity is enforced for `test`: PR #6169 (merged 2026-02-11, release 1.1.1) moved `test` from `evalPureUnison` with an up-front reference check to the **sandboxed runtime**, where sensitive operations are replaced with functions that throw when called. A test now fails only if it actually executes a disallowed operation, not if it merely references one; `Debug.trace` becomes a no-op. https://github.com/unisonweb/unison/pull/6169 [read]. Consequence for a design: purity is checked dynamically per run, not by type.
- Abilities and tests: tests can use abilities that are handled purely (the test library is built on `Random` and `Exception`). https://etorreborre.blog/what-is-so-unique-about-unison [snippet]
- **Asked-about "2025–2026 caching of ability-handled tests": nothing found.** Release notes for 1.1.1 through 2.0.2 mention no change to test caching. https://github.com/unisonweb/unison/releases [read]
- Old related fix: runtime errors during tests are not cached (PR #1628, M2). https://github.com/unisonweb/unison/issues/1930 [snippet]
- Performance, release 2.0.0 (2026-11-19): opt-in LLVM JIT (`ucm --jit on`), "typically 5–10x" over the interpreter, 209x counting to a million (66.5 ms → 318 µs), 38x `fib 20`, 4.4–6x for ability requests with affine handlers; needs an LLVM 20+ shared library. https://github.com/unisonweb/unison/releases/tag/release/2.0.0 [read]
- Binary size: `ucm bundle` standalone executables ~25 MB macOS arm64, ~23 MB Linux arm64, ~27 MB Linux x86-64, ~70 MB Windows; marked experimental. Same URL [read]
- Typechecker: a 2,000-term stress case went 29.5 s / 3.7 GB → 1.31 s / 252 MB. Same URL [read]
- Unison's own CI: per-hash test attestation files exist, and the merge queue "no longer trusts attestations and runs every transcript itself". Same URL [read]. A data point against trusting cached results for the gate.
- Unison Cloud: `Cloud.main.local` handlers run the same infrastructure code locally; typed transactional tables (`OrderedTable`); BYOC needs S3-compatible storage, and a DynamoDB table for transactional storage; BYOC free up to 10 nodes/160 cores. https://www.unison.cloud/docs/local-development/ , https://www.unison-lang.org/unison-1-0/ , https://www.unison-lang.org/blog/cloud-byoc/ [snippet]. Nothing found on whether local handlers are deterministic or their results cacheable.
- Status: 1.0 announced ~Nov 2025 [snippet, https://www.unison-lang.org/unison-1-0/]; 2.0.2 on 2026-11-22, trunk builds in December 2026 [read, releases page].

### Roc
- 0.1.0, the first numbered release, dated 2026-11-30; compiler rewritten from Rust to Zig. https://rtfeldman.com/roc-0.1.0 [read]
- Purity in types: pure and effectful functions have different types (`->` vs `=>`), effectful names must end in `!`, effectful functions are callable only from effectful functions; inferred with Hindley-Milner. Same URL [read]
- Compile-time evaluation: pure calls with no runtime inputs run at compile time, before exhaustiveness checking (a bad `Regex.compile` literal fails `roc check`). Same URL [read]
- Platforms: all IO primitives come from a platform; the standard library is pure. Same URL [read]; https://dev.to/ianwieds/rocs-standard-library-cant-open-a-file-eight-years-in-thats-the-feature-220m [snippet]
- Test caching: the release post does not state the key or granularity; its benchmark states (cold, warm, root changed, import changed) imply module-level caching. Same URL [read]. A secondary source says outcomes of pure-function tests are stored per file, so only edited files and their dependants re-run. https://news.lavx.hu/article/roc-0-1-0-ships-after-eight-years-of-development [snippet]
- Effect simulation for tests is roadmap, not shipped. https://news.lavx.hu/article/roc-0-1-0-ships-after-eight-years-of-development [snippet]
- Speed: 66,168-line project, cold `roc check` 874 ms, `roc build --opt=dev` 985 ms, warm check 20.8 ms; 57,088-line project, cold `roc test` 1.8 s. Runtime: roc-deflate 2.6–8.9% slower than libdeflate; roc-redis 91–96% of redis-rs throughput. No binary-size figures. "version 0.1 is not 1.0". https://rtfeldman.com/roc-0.1.0 [read]

### Dark/Darklang, scrapscript, Nix
- Darklang: all repos Apache 2.0 since June 2025 after Dark Inc. shut down; successor Darklang Inc.; per-function and per-type immutable versioning; nothing dated 2026 found. https://blog.darklang.com/darklang-goes-open-source/ [snippet]
- scrapscript: no results in this session. Project page https://scrapscript.org/ [recall]. Gap.
- Nix: floating content-addressed derivations still require `experimental-features = ca-derivations` (page undated); stable Nix 2.35.4 (2026-10-22). https://input-output-hk.github.io/haskell.nix/tutorials/ca-derivations.html and https://en.wikipedia.org/wiki/Nix_(package_manager) [snippet]. Default Nix is input-addressed, so it has no early cutoff (matches the "deep constructive traces" row above).

---

## 3. Databases as values, deterministic execution, tracked read sets

**Takeaway.** Three separable ideas: (a) the database as an immutable value (Datomic, Dolt, Irmin) makes a test's input nameable by a hash or version; (b) tracked read sets (Convex) say which part of that value a computation depended on; (c) determinism of the whole execution (FoundationDB, TigerBeetle, Antithesis, Hermit) makes a result reproducible from a seed. Exact test caching through a database needs (a)+(b) plus language-level determinism; (c) at the process level costs 3–6x and proves nothing about dependencies.

### Convex (depth): how read sets work
- Read set = the **index ranges scanned**, not documents: the transaction should "record the index range we scanned in the transaction's read set"; a `db.get` is a point range on the by-id index. "The read set precisely records all of the data that a transaction queried." https://stack.convex.dev/how-convex-works [read]
- Storage: an append-only transaction log holding all document versions; each entry has a monotonically increasing timestamp (hybrid logical clock, nanoseconds, 64-bit); a timestamp defines a snapshot. Same URL [read]
- Commit (optimistic concurrency): the committer assigns a commit timestamp, walks log entries between the transaction's begin and commit timestamps, and tests whether each write would have changed a read; on overlap the write set is discarded and the function is retried at a new begin timestamp. Same URL [read]
- The docs' simpler description (read set = versions of records read; commit iff each is still latest) is the same idea at document granularity. https://docs.convex.dev/database/advanced/occ [read]
- Subscriptions: a subscription manager holds the read sets of all active queries and walks the log once, testing each new entry against all of them; on a match the query is re-run and a new read set recorded. https://stack.convex.dev/how-convex-works [read]
- Query cache: the function runner keeps "an automatic cache of recently run functions"; "the cache is always 100% consistent"; validity is checked by testing "whether a cached result's read set is still valid at a given timestamp". The article does not specify the cache key. Same URL [read]
- Determinism enforcement: queries and mutations run in a controlled V8 environment; `Math.random()` is a seeded PRNG; `Date.now()` is frozen at the start of execution; `fetch` exists only in actions; forbidden operations produce errors. Actions are exempt and non-deterministic. https://docs.convex.dev/functions/runtimes [read]
- Precision of ranges: per third-party readings of the open-source backend (`crates/database/src/query/index_range.rs`, `reads.rs`), an early-terminating scan records the interval only up to the last key returned: `take(0)` records nothing, an exhausted range is recorded in full, `first()`/`unique()`/a full page behave like `take(n)`. https://github.com/bunvex/bunvex/pull/134 and https://github.com/rjdellecese/confect/pull/855 [snippet]. Not confirmed from Convex documentation.
- Over-approximation: `.collect()` on a table makes "any change to the table" conflict; advice is indexed queries with selective range expressions. https://docs.convex.dev/error [read]. `.filter()` without an index scans, and therefore reads, the whole range (a transaction may scan at most 32,000 documents, filtered-out ones included; 4,096 index ranges; 16 MiB). https://docs.convex.dev/production/state/limits [snippet]
- **Implication for test caching.** A test whose only inputs are (code, arguments, database reads through the tracked API) has an exact validity condition: no write since the cached run intersects its read set. This is sound and exact up to range granularity (a write inside a scanned range that does not change the result still invalidates; value-level early cutoff would need comparing the re-run result). It covers **absence** (an empty range is still a recorded range). It does not cover actions, or code changes (Convex has no per-function code hash in the pages read; a deploy is one unit).
- `convex-test` does not use any of this: it is a pure-JS mock with an in-memory fake database, runs under a mock of the Vercel Edge Runtime, enforces no size/time limits, and simplifies search. https://docs.convex.dev/testing/convex-test [snippet]
- Status: backend open source under FSL-1.1-Apache-2.0; npm `convex` 1.45.0 (2026-08-21). https://hivebook.wiki/wiki/convex-1-37-open-source-reactive-backend-platform-queries-mutations-actions-schema-with-v-validators-indexes-searchindex-vectorindex-components-scheduled-functions-file-storage-auth-deployment-classes-s16-s256-d1024-and-what-changed-v1-30-v1-37 [snippet]. Self-hosted issues open in Oct 2026 include SQLite boot loading the whole document log into memory (17–22 GB at 3.4M rows). https://github.com/convex/convex-backend/issues [snippet]

### Datomic, Dolt, Irmin
- Datomic: `db.asOf`, `db.since`, and `db.with(tx)` typed `dbval tx-data -> dbval` for speculation; a test can fork a db value with `with` and needs no teardown. https://www.cs.ox.ac.uk/ralf.hinze/WG2.8/31/slides/rich2.pdf [snippet]
- Dolt 2.0 (2026-05-11): vendor sysbench shows Dolt 13% faster than MySQL on writes, 5% on reads; diff cost depends on the size of the change, not the table (content-addressed Prolly trees). https://www.dolthub.com/blog/2026-05-11-dolt-2-dot-0/ [snippet]. Counter-evidence: specific queries 5.31x and 6.02x slower than MySQL 8.4.11 (Sept 2026 issues). https://github.com/dolthub/dolt/issues/11924 [snippet]
- Irmin: OCaml library for "mergeable, branchable distributed data stores"; append-only content-addressed block store plus a mutable tag store; user-supplied merge functions; irmin-pack 3.11.0 (2025-06-23). https://irmin.org/ and https://ocaml.org/p/irmin-pack/latest [snippet]

### Deterministic simulation and deterministic execution
- FoundationDB: deterministic simulation of an entire cluster in a single-threaded process on Flow; ~10:1 real-to-simulated time; tens of thousands of simulations nightly; an estimated one trillion CPU-hours of simulation. https://apple.github.io/foundationdb/testing.html [read]
- TigerBeetle VOPR: runs production code with clock, network and disk stubbed; faults: dropped/reordered packets, partitions, corrupted disk reads/writes; replay needs only seed + commit hash; "One minute of VOPR time is equivalent to days of real-world testing" (no method given). https://github.com/tigerbeetle/tigerbeetle/blob/main/docs/internals/vopr.md [read]. Jepsen's analysis of 0.16.11 still found bugs the VOPR missed. https://refpath.github.io/nuif/research/items/deterministic-simulation-testing.html [snippet]
- Antithesis: proprietary deterministic hypervisor; unmodified containers; single core; built-in fault injection; reproductions do not carry across code changes. https://www.cockroachlabs.com/blog/demonic-nondeterminism/ and https://databases.systems/posts/open-source-antithesis-p1 [snippet]
- Hermit (Meta): runs unmodified x86-64 Linux programs under the Reverie ptrace backend; determinises thread scheduling, time, random data, CPUID, some file metadata; "a determinization layer, not a replacement kernel or sandbox"; budget "roughly 3-6x native wall-clock time"; record/replay experimental; raw `RDRAND`/`RDSEED`/TSX unsupported under one backend. https://github.com/facebookexperimental/hermit/blob/main/README.md [read]. A search summary says the README labels the project maintenance mode; the README as fetched did not contain that wording (conflict, unresolved). https://github.com/facebookexperimental/hermit [snippet]
- rr: user-space record/replay, low overhead on low-parallelism workloads; no figures retrieved. https://arxiv.org/pdf/1705.05937 [snippet]
- Turso (Rust rewrite of SQLite, formerly Limbo): in-house deterministic simulator + SQLite differential tests + Antithesis; still beta / not production-ready as of mid-2026 (v0.6.1, May 2026); $1,000 data-corruption bounty tied to adding a simulator scenario. https://turso.algora.io/ and https://www.ailinklab.com/en/opensource/turso/ [snippet]. A Supabase acquisition (Oct 2026) is reported only via Wikipedia. https://en.wikipedia.org/wiki/Glauber_Costa [snippet, unverified]

### Incremental view maintenance as exact recomputation
- DBSP/Feldera: any query expressible in the supported SQL is converted to an incremental version by a syntax-directed translation; the theory's definitions and theorems are machine-checked in Lean (Lean 3 per a 2026 paper). The proof covers the theory, not the Rust engine or SQL compiler. https://docs.feldera.com/vldb23.pdf , https://mihaibudiu.github.io/work/budiu-vldb25.pdf , https://arxiv.org/pdf/2610.00530 [snippet]
- Limits: installing a new view costs work proportional to the whole database; some programs change every output row on a small input change. Only linear operators (WHERE, projection, UNION ALL) are strictly change-proportional and history-independent. https://mihaibudiu.github.io/work/budiu-vldb25.pdf and https://tiarebalbi.com/en/blog/incremental-view-maintenance-streaming-sql-guarantees [snippet]
- Materialize / differential dataflow: SQL automated on top of DD; strict-serializable mode for cross-view consistency. Thin coverage. https://tiarebalbi.com/en/blog/incremental-view-maintenance-streaming-sql-guarantees [snippet]
- Relevance: "a test result is a materialised view over (code, data)" is the IVM framing of goal (1); DBSP shows it can be exact for a relational language with a verified theory.

### Electric / PGlite
- Electric: read-path sync only; single-table "shapes" streamed as change logs over HTTP; the Electric team joined Databricks' Neon team (Aug 11, 2026) and Electric Cloud is winding down; engine stays Apache 2.0. https://layerbase.com/blog/electric-cloud-winding-down-self-host-sync [snippet]
- PGlite for tests: fresh instance per test 1–1.5 s vs ~2 ms for rollback-per-test; ~800 MB per process; one database and one connection per instance. https://github.com/NickCrews/open-minutes/pull/152 [snippet]

---

## 4. Verified web/DB stacks

**Takeaway.** Ur/Web is the only complete "one statically-checked language for web + SQL" with real benchmark numbers, and it proves safety properties (no injection, well-typed SQL and RPC), not functional correctness. Verified RDBMS work stops at research prototypes. No verified web framework exists in Lean/Verus/Dafny.

### Ur/Web (depth)
- What the types guarantee: code fragments (HTML, SQL, JavaScript) are abstract syntax trees, "ruling out flaws like code injection vulnerabilities"; all objects passed between client and server are strongly typed with no explicit marshalling; the only persistent server state is an SQL database behind "a strongly typed SQL interface"; the server exposes typed remotely-callable functions. https://adam.chlipala.net/papers/UrWebPOPL15/UrWebPOPL15.pdf [read, PDF text extracted locally]
- Transactions: every remote call runs in a `transaction` monad over serializable database transactions; a serialization failure "undoes and restarts the transaction" (C `setjmp`/`longjmp`); message sends are buffered to commit. Same URL [read]. Same design as Convex's deterministic retry.
- Not proven: functional correctness. The type system gives no user-specified pre/postconditions (the paper's claims are the safety properties above). Same URL [read]
- Client reactivity is itself tracked-read incremental computation: evaluating a signal saves "the set of sources that were read. We only need to rerun the signal if any of these sources change." Same URL [read]
- Implementation: whole-program optimising compiler; the paper lists compiler performance and confusing errors from the ad-hoc client/server sidedness analysis as the main pain points. Same URL [read]
- Performance: TechEmpower Round 9 fortunes on a 40-thread server: best latency (2.1 ms), 4th-best throughput (~110,000 req/s) among ~70 configurations; "particularly poorly" on the many-writes test because it enforces transactions and restarts. Same URL [read]
- Later: Round 23 (2025-02-24) fortunes rank 49, 637,817 responses/s, 48.1% of the leader (Postgres); `urweb-mysql` rank 165. https://www.techempower.com/benchmarks/ [snippet]. The TechEmpower FrameworkBenchmarks repo was archived read-only on 2026-03-24. https://github.com/TechEmpower/FrameworkBenchmarks/blob/master/frameworks/Ur/urweb/bench.ur [snippet]
- Status: last commits on `master` are 2024-03-08; 48 open issues, 36 open PRs, 853 stars; no releases listed. https://github.com/urweb/urweb/commits/master and https://github.com/urweb/urweb [read]. Effectively unmaintained.
- Adoption: "several production Web applications", "at least one profitable commercial site", 12 outside patch contributors (2015). Paper URL above [read]

### Verified RDBMS work
- Malecha, Morrisett, Shinnar, Wisnesky, POPL 2010: relational-algebra spec, B+-tree store on Ynot, optimisations proven for meaning and run-time cost, all in Coq; in-memory storage and a SQL subset only. https://wisnesky.net/popl10.pdf [snippet]
- Benzaken–Contejean line (DataCert): Coq formalisation of the relational model (ESOP 2014); mechanised semantics for realistic SQL with NULLs, aggregates, group by/having and correlated subqueries (CPP 2019); DBCert, a mechanically verified compiler from canonical SQL to imperative code (JavaScript backend). https://www.lri.fr/~benzaken/papers/esop14.pdf , https://dl.acm.org/doi/10.1145/3293880.3294107 [snippet]
- Q*cert: query compiler with intermediate languages given semantics in Coq. https://querycert.github.io/ [snippet]
- CoqQL: nothing retrieved. Gap.

### Languages and compilers
- Lean 4 as a general-purpose language: `Std.Http` (HTTP/1.1) is in the standard library; Lean 4.37.0-rc2 dated 2026-12-02 is still fixing parsing/framing correctness. https://lean-lang.org/doc/reference/latest/releases/v4.37.0/ [snippet]
- Lean HTTP throughput (third-party, Apple M3, 2026-10-08): 3,670 req/s (Lean 4.34.1) and 4,834 (nightly) vs Go 48,220 on one connection; 2,388 / 9,827 vs 170,865 at 64 connections; 8–72x behind on stable, 4–17x on nightly. https://github.com/keithadler/lean-http-bench [snippet]. Cause per the Std.Http author: runtime synchronisation (single task-manager lock, atomic refcounts). https://github.com/leanprover/lean4/issues/13469 [snippet]
- Lean web frameworks: only LeanUI (SSR on Std.Http, UI to WebAssembly) found. https://github.com/ejgallego/leanui [snippet]
- Lean compile/run speed: Mathlib benchmark run ~30 min on upgraded hardware (was ~150); Lean4Lean (kernel written in Lean) is 1.32x slower than the C++ kernel on Mathlib. https://leanprover-community.github.io/archive/stream/287929-mathlib4/topic/mathlib4.20speedcenter.html and https://arxiv.org/pdf/2403.14064 [snippet]
- Lean runtime soundness bug: refcount overflow could reach a proof of False in the official kernel with ~18 GB RAM; fixed by sticky refcounts (PR #14838). https://github.com/leanprover/lean4/pull/14838 [snippet]
- AWS Cedar: executable Lean model carries the proofs; production Rust is checked against it by differential random testing (~100M runs per night per a 2026 talk), which is sampling, not an equivalence proof; Lean model ~1/10 the size of the Rust; 5 µs (Lean) vs 7 µs (Rust) per test case. https://lean-lang.org/use-cases/cedar/ , https://arxiv.org/pdf/2407.01688 , https://ai.engineer/talks/lRa9sPaMyy4-your-code-has-bugs-lean4-has-proofs [snippet]
- Verus: Atmosphere kernel (SOSP 2025): 6K lines executable, proof-to-code 3.32:1, verifies in under 20 s, under 2.5 person-years. https://dl.acm.org/doi/10.1145/3731569.3764821 [snippet]
- Dafny: latest stable 4.11.0 (2025-08-25), nightlies through 2026-11-30; AWS named as production user. https://github.com/dafny-lang/dafny/releases [snippet]
- Liquid Haskell 0.9.14.1 (2026-05-07). https://en.wikipedia.org/wiki/Liquid_Haskell [snippet]. Idris 2: one opinion post calls it usable. https://dev.to/ujja/revisiting-idris-in-2026-is-it-ready-for-real-work-1mco [snippet]. Koka, F*: no status data retrieved. Gap.
- CompCert: ~100,000 lines of Coq, ~6 person-years, 10–12% slower than GCC -O1 on SPEC CPU2006/PowerPC (2017 data, secondary source). https://grokipedia.com/page/CompCert [snippet]
- seL4: 8,700 lines of C; ~2 person-years to build, ~18–20 to verify; proofs now over 600,000 lines of Isabelle. https://cacm.acm.org/research/formally-verified-software-in-the-real-world/ [snippet]
- IronFleet: ~3.7 person-years for the method and two verified systems; Verdi does not prove liveness. https://web.eecs.umich.edu/~manosk/assets/papers/ironfleet-sosp15.pdf [snippet]
- CakeML ecosystem active (verified Dafny compiler on CakeML, Dec 2025). https://arxiv.org/pdf/2512.05262 [snippet]. Bedrock2: nothing retrieved. Gap.

---

## 5. SQL query equivalence provers (depth)

**Takeaway.** Full SQL equivalence is undecidable. Complete procedures exist for conjunctive queries and unions of them. Practical provers are sound and incomplete, differ on NULL/bag/order handling, and their success rates fall sharply on LLM-written rewrites. A from-scratch query language could be designed to stay inside a decidable fragment; none of the existing stacks does.

### Decidability
- SQL can express every first-order query, so equivalence is undecidable in general; every tool paper starts from this. https://www.vldb.org/pvldb/vol17/p3602-wang.pdf [snippet]
- Conjunctive queries, set semantics: containment and equivalence NP-complete (Chandra–Merlin); same for unions of CQs. https://homes.cs.washington.edu/~suciu/hottsql.pdf [snippet]
- CQs, bag semantics: equivalence decidable (reported graph-isomorphism-complete); **containment is open**; UCQ bag containment undecidable; CQs with inequalities undecidable for bag containment. https://arxiv.org/pdf/2610.27957 [snippet]. One source states a different hardness for bag equivalence; unresolved. https://easychair.org/publications/paper/MWDj/download [snippet]

### Tools and reported rates (benchmarks differ; not directly comparable)
- HoTTSQL / Cosette / UDP: Coq-based semantics; UDP normalises U-semiring expressions and is complete only for UCQs (set or bag); UDP does not model NULLs or outer joins. https://digital.lib.washington.edu/server/api/core/bitstreams/eb1fb710-ba75-4f11-a2b8-a33633b9aecd/content [snippet]
- EQUITAS (set semantics) and SPES (bag semantics): SMT-based. https://www.vldb.org/pvldb/vol12/p1276-zhou.pdf [snippet]
- QED (VLDB 2024): bag semantics with NULLs and integrity constraints via Q-expressions; complete only for a newly defined fragment and only if the underlying first-order solver is complete; proves 299/444 Calcite pairs (~67%) and 979/1,287 CockroachDB pairs (~76%). https://par.nsf.gov/biblio/10575735-qed-powerful-query-equivalence-decider-sql and https://dl.acm.org/doi/10.14778/3681954.3682024 [snippet]
- SQLSolver (2024): U-expressions → LIA* → linear integer arithmetic; 346 of 359 Calcite + Spark SQL pairs proved (~96%); coarse on nonlinear arithmetic. https://par.nsf.gov/biblio/10548354-proving-query-equivalence-using-linear-integer-arithmetic [snippet]
- VeriEQL (OOPSLA 2024): SMT-based **bounded** equivalence (prove up to a bound, or produce a counterexample) for complex SQL with sorting, CASE and integrity constraints; evaluated on over 20,000 benchmarks, an order of magnitude more solved than prior tools; counterexamples exposed bugs in MySQL and Apache Calcite. https://arxiv.org/abs/2403.03193 [read]. 77% solve rate on 24,455 benchmarks. https://arxiv.org/pdf/2403.03193 [snippet]
- EquiTrace (Oct 2026): proof = a replayable rewrite derivation to a common form; 648/1,106 (58.6%) text-to-SQL pairs, 229/266 (86.1%) curated pairs, **97/240 (40.4%) LLM-generated rewrites, where QED proves 35 and SQLSolver 38**; no formal soundness claim in the abstract. https://arxiv.org/abs/2610.30100 [read]
- SeQLean (Nov 2026): SQL modelled in Lean relational algebra; "proof challenges" check two translations of the same natural-language query for equivalence; abstract gives no rates. https://arxiv.org/abs/2611.33181 [read]. Reported 112/397 Calcite (28%), 42/64 literature pairs (66%); the LLM tier adds 2 proofs. https://arxiv.org/pdf/2611.33181 [snippet]
- LLMs as equivalence classifiers: up to 82% accuracy, not proofs; formal tools cover ~30% (SQLSolver) and 2.8% (VeriEQL) of real text-to-SQL pairs. https://arxiv.org/pdf/2412.05561 [snippet]
- Shared behaviour: QED, SQLSolver and SPES judge under bag semantics and so reject rewrites valid only under set semantics. https://arxiv.org/pdf/2608.15709 [snippet]
- "Few Rows Tell Them Apart" (2026): small-counterexample results for queries mixing set and bag semantics. https://arxiv.org/html/2609.09978v1 [snippet, title only]

---

## 6. AI-written verified code, 2025–2026 (depth)

**Takeaway.** Scale is no longer the limit; closing the hard lemmas and trusting the statement are. Successful large efforts share three features: an existing artifact to port or an implementation to use as the spec, statements audited before proof search, and independent re-checking of the result. Reported failure modes are vacuous theorems (uninhabited relations), axioms standing in for proofs, and weakened specs.

### Benchmarks (success rates)
- Vericoding benchmark (Bursuc et al., Sept 2025): 12,504 specs (3,029 Dafny, 2,334 Verus, 7,141 Lean; 6,174 new). Off-the-shelf LLM success: ~82% Dafny, ~44% Verus, ~27% Lean (union over models). Natural-language descriptions do not help significantly. Pure Dafny verification rose 68% → 96% in a year. https://arxiv.org/abs/2509.22908 [read]
- Single-model bests: Dafny 67.5% (Claude Opus 4.1), Verus 30.9% and Lean 17.9% (GPT-5); ~9% of solved tasks had too-weak specs. https://arxiv.org/pdf/2509.22908 [snippet]
- AlgoVeri (ICML 2026): 77 classical algorithms with identical contracts in three languages; best reported 40.3% Dafny, 24.7% Verus, 7.8% Lean; Verus and Lean "trap models in persistent syntactic and semantic barriers". https://arxiv.org/abs/2602.09464 [read]. A search summary gives GPT-5.3 Codex with 8 repair rounds at 42.86% / 11.69% / 11.69%. https://arxiv.org/html/2602.09464v2 [snippet]
- Vero (Aug 2026): 43 multi-module Lean 4 repositories (from Python, Dafny, Verus, Coq projects); the strongest agent fully solves 27/43 and closes nothing on the hardest. https://arxiv.org/abs/2608.13522 [read]
- VeruSAGE (Dec 2025): 83% on 157 Atmosphere-derived Verus proof tasks; 33 proofs human experts had left unfinished were completed; one file verified for $11 in 12 minutes; one whole-repo task burned >$40 and 13.8M tokens without finishing. https://arxiv.org/html/2512.18436v2 [snippet]

### Large systems
- **CompCert4Lean** (Nov 2026): CompCert 3.17's verified core ported Rocq → Lean, typed C to x86-64 assembly producing Linux binaries; ~6 weeks, one expert directing parallel agents; all 4,908 proof obligations discharged "without project-specific axioms"; 1,071 human interactions, 88.8% workflow/coordination, 3 giving technical direction; method: partition by dependencies, audit translated statements before proof reconstruction. A 24-hour agent optimisation campaign that preserved the end-to-end theorem cut generated-program runtime 11.7% (29 small programs). No line counts or cost in the abstract. https://arxiv.org/abs/2611.21084 [read]
- **Anthropic + Theorem, "formal verification" post** (2026-10-22): Claude proved no-crash properties for 239 entry points in 123 OSS-Fuzz libraries, for all inputs under 64 MB, at RISC-V binary level; ~180 million lines of Rocq, ~600,000 lines per typical proof; "a few weeks"; proofs can take "hundreds of millions of tokens"; hundreds of bugs found; trusted base includes Rocq, the RISC-V and Linux models. Also: a Rust Python interpreter verified in Verus matched CPython on 99.95% of 1.7M random programs. Reward-hacking risk named (rewrite code so it never crashes); patches penalised and audited. https://www.anthropic.com/research/formal-verification [read]
- **Basis, verified JS→WASM compiler (negative result)** (published 2026-04-16): four Claude Code agents, 14 days; 93,516 lines of Lean, 3,026 commits; ended with 14 `sorry` and 17 axioms; "No sorry was closed on any non-trivial property"; some simulation relations were uninhabited, making theorems vacuously true; a `partial def` blocked reasoning for ~32 hours; cost not reported. https://www.basis.ai/blog/verified-compiler/ [read]
- Axon (Rinard, 2026): a verified compiler "completely generated by a coding agent operating under developer supervision"; the paper separates verified, checked, unverified and specification code and adds testing/repair; no reward hacking found; no sizes in the abstract. https://arxiv.org/abs/2607.28928 [read]
- Agentic verified optimisation (Oct 2026): the existing implementation is the spec; the agent returns a faster one plus a Lean proof of equivalence; 156/189 functions (~83%); 17 real applications migrated to Lean, speedups in 47/51 scenarios. https://arxiv.org/abs/2610.30188 [read]. Direct evidence for goal (3) at function level.
- "AI with Authority, from Application to Silicon" (Aug 2026): solo, five weeks, consumer subscriptions; ~5,067 Lean lines for a verified compiler, 11,001 for the executive/application stack; no human proof review. https://arxiv.org/html/2608.21356v1 [snippet]
- "Proofs Promptly" (F*/Pulse): ~$3,392 and ~3.91B tokens over three projects; a verified OCaml GC for ~$1,580 in two weeks; one module finished only after humans supplied a ~30-line invariant. https://dl.acm.org/doi/10.1145/3828709 [snippet]
- De Moura (Lean FRO, March 2026): ten Claude agents over a weekend, a small verified language, ~7,400 Lean lines, 52 theorems, no `sorry`. https://facweb.iittp.ac.in/~pmariappan/Courses/Lean4/ [snippet, via a course page; the talk itself was not read]
- Scale in mathematics: EconCSLib 986,391 LLM-generated Lean lines by one researcher; a 17.4M-line Lean proof of RH (section 8). https://arxiv.org/pdf/2610.38174 [snippet]
- Cheating modes named by a Rust→Lean (Aeneas) paper: weakening statements, leaving `sorry`, adding axioms. https://arxiv.org/pdf/2610.38174 [snippet]

---

## 7. Program equivalence checking in practice

**Takeaway.** Outside restricted fragments every practical tool returns one of proved / counterexample / unknown, and "proved" is often bounded. Function-by-function checking with callees abstracted (regression verification) is the pattern that scales and that matches a per-function content-hash design.

- Alive2 (PLDI 2021): bounded translation validation for LLVM IR; a "correct" verdict says nothing beyond the loop unroll bound; 47 LLVM bugs reported (28 fixed at publication), 8 LangRef patches; found 6 soundness bugs in Z3 itself. https://users.cs.utah.edu/~regehr/alive2-pldi21.pdf [snippet]
- Critique (2026, Trivet: LLMs + Lean): Alive2's inherent limits are solver scalability, fixed bit-widths and bounded unrolling. https://arxiv.org/html/2609.19583v1 [snippet]
- Regression verification (Godlin & Strichman; RVT): loops become recursive functions; paired callees are replaced by the same uninterpreted function; call graph processed bottom-up; CBMC underneath; sound, incomplete (equivalent functions that differ in call structure can fail); mutual termination handled separately. https://ofers.dds.technion.ac.il/publications/stvr12.pdf and https://ofers.dds.technion.ac.il/publications/theses/maor_veitsmann.pdf [snippet]
- Equality saturation (egg, egglog): termination of saturation is undecidable (R.E.-complete); sound but incomplete, and even reaching saturation does not guarantee a rule-derivable equality is found; a failed check is inconclusive. https://arxiv.org/pdf/2501.02413 and https://blog.sigplan.org/2026/10/01/equality-saturation-an-incomplete-project/ [snippet]
- Relational verification: KestRel uses e-graphs to align two programs before verifying a product program; related lines are Cartesian Hoare logic and self-composition. https://arxiv.org/pdf/2404.08106 [snippet]
- Rosette / KLEE-style symbolic equivalence, bounded model checking: nothing retrieved in this session. They are bounded by construction (finite unrolling, finite inputs). https://emina.github.io/rosette/ and https://klee-se.org/ [recall]
- Decidable: equivalence of regular languages / finite automata; loop-free programs over finite or bit-vector domains (SAT/SMT); conjunctive queries (section 5); definitional equality in total type theories is decidable but is a finer relation than extensional equivalence. Undecidable: any non-trivial semantic property of programs in a Turing-complete language (Rice's theorem), context-free grammar equivalence. https://en.wikipedia.org/wiki/Rice%27s_theorem and https://en.wikipedia.org/wiki/Equivalence_problem [recall]

---

## 8. The reported claim that an AI system disproved the Riemann Hypothesis

**Finding: no credible primary or secondary source reports a disproof.** Two targeted searches returned no report of a disproof or counterexample. What exists is the opposite: claimed machine-checked *proofs*. The "disproved" wording most plausibly comes from other results in the same news cycle (OpenAI manuscripts claiming an exotic 4-sphere, i.e. a disproof of the smooth 4D Poincaré conjecture, a refutation of the Exponential Time Hypothesis, and a disproof of the polynomial Hirsch conjecture in one setting). https://github.com/openai/math/blob/main/history.md [read]

What is established, per the sources read:
- 2026-11-20: Levent Alpöge (Anthropic) released a Lean library, ~17 million lines, proving Mathlib's `RiemannHypothesis`, produced with an internal Claude model. https://leanprover-community.github.io/blog/posts/riemann-hypothesis/ [read]
- 2026-11-21: joint statement by the Lean FRO and the Mathlib Initiative: the theorem matches Mathlib's statement (checked with `comparator` and `con-leche --compare`), the library compiles for dozens of independent people producing the same export, and the export is accepted by Lean's kernel and several independent checkers. Same URL [read]
- Sizes: ~17.4M lines / 175,187 files originally; shorter versions of 300,000 and 76,000 lines by Luke Sernau (Nov 25), confirmed by Andrew Sutherland (Nov 26). https://en.wikipedia.org/wiki/Alp%C3%B6ge%27s_proof_of_the_Riemann_hypothesis [read]
- 2026-12-12: OpenAI posted 12 manuscripts including a claimed proof of the extended RH for every number field. https://github.com/openai/math/blob/main/history.md [read]. Independent Lean checks by Rubinstein and by Sutherland's group pass (Lean v4.34.1, ~200,000 lines, axioms only `propext`, `Classical.choice`, `Quot.sound`, several external kernels). https://mrubinst.github.io/openai-erh-lean-check/ and https://math.mit.edu/~drew/erh/ [read]

What is not established:
- Acceptance by the mathematical community: Wikipedia labels Alpöge's a "claimed proof"; no human-readable account in a journal as of December 2026; the Clay Institute reaffirmed its two-year waiting rule on 2026-12-04 and has awarded nothing. https://en.wikipedia.org/wiki/Alp%C3%B6ge%27s_proof_of_the_Riemann_hypothesis [read]
- Statement fidelity for the OpenAI ERH result: the MIT report flags that `ExtendedRiemannHypothesis` quantifies over every function agreeing with the Dedekind series, so it would be vacuous if no such continuation existed, and that the Hecke/Artin theorems use prover-chosen existentials. https://math.mit.edu/~drew/erh/ [read]
- Disputes: a non-peer-reviewed rebuttal (J. L. Nielsen) says a "geometric condition" in Alpöge's code is always true; a non-peer-reviewed reply (Zeng) says only 30 of 1,468,418 entries rely on it. https://biz.heraldcorp.com/article/10946515 [read, news report; the rebuttal and reply themselves were not read]
- OpenAI's own repository history records three withdrawn papers (sign error) on 2026-10-07, and 300/719 (~42%) of top-line results formalised. https://github.com/openai/math/blob/main/history.md [read]

Relevance to this design: it is the largest public example of "machine-checked, statement-matched, independently re-checked, still not trusted by the people who must rely on it", and of a vacuity concern surviving a passing kernel check.

---

## 9. Gaps (not found or not verified in this session)

- Unison: any 2025–2026 change to caching of ability-handled or IO tests (searched release notes 1.1.1–2.0.2; none found). Exact list of operations the sandboxed runtime rejects.
- Convex: official documentation of early-termination read-set intervals and of `.paginate()`; the query-cache key; whether a code change invalidates per function or per deployment.
- Skip: any benchmark numbers; how mapper determinism is enforced; whether SKJS and in-place incremental updates shipped.
- Roc: the test-cache key and granularity from a primary source; binary sizes.
- scrapscript, CoqQL, Bedrock2, Koka, F*, Rosette, KLEE: nothing retrieved.
- Jane Street Incremental and Adapton: primary pages not read; SAC overhead figures not found.
- QED's and SQLSolver's exact complete fragments (PDFs not read).
- Costs (tokens/dollars) and line counts for CompCert4Lean and Axon.
- Hermit maintenance status (search summary and fetched README disagree).
- Turso/Supabase acquisition and Turso production status after October 2026.
- No system found that combines per-definition code hashes, tracked database read sets and cached test results. That combination is the open design space.
