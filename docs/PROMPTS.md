# The user's prompts, verbatim, in order

## 1

> Hi I was thinking about how it's annoying that I need to run so many different tests every time I make code changes. We already only run critical tests only but it takes a while. I was thinking, it should be possible to tell exactly which tests are possibly changed by a change through typing. Especially in a pure language with no or fewer side effects, I feel like you should be able to formally define the set of implicated tests
>
> Is this viable? Does anyone do this? It's this possible in Ruby or react? If not, how would it be possible to achieve this? Is be open to rewriting in another language or framework, especially for build time and test time improvements. Do some extensive research and let me know.

## 2

> Thanks. I'd like to challenge some of what you wrote and implore you to look past the research.
>
> First, databases can be hermetic if they always hold a fixed state at the beginning of a test and behave functionally. If this is not truly possible today with the DBs we have now, how can we make this true?
>
> Second, if we achieve hermetic IO, why can't any of these languages achieve true, full "trace exactly the lines of code that are implicated by this test"? Is this possible in any modern language? How can we make this possible?
>
> Third, suppose we decided our own language, framework, and DB. How would we be able to make a system where we can always determine exactly what tests need to be run, we can formally prove correctness, we can formally prove equivalency between two implementations, and we can (hypothetically) develop a full web framework and database? I'd like some real research and experimentation into this one.
>
> A note on the research you read. Remember the Riemann Hypothesis was just disproven by AI. Nothing in these old papers should be assumed true, absolutely everything is open for debate and open for re-evaluation and reinterpretation. Also remember that AI has made the cost of writing code essentially zero, we don't need to optimize for developer ergonomics. We can optimize for the outcomes that matter:
> - correctness
> - compile/build time
> - execution time / speed
> - build size
>
> Spend a good amount of time investigating and performing experiments. I truly believe you can make good headroom here. Get to it .

## 3

> Ok, I'd like to actually focus our efforts on this prototype language. I'd actually like it designed from the VERY ground up (implemented in C or Rust, or even lower?). It should be ENTIRELY designed around these goals:
>
> * correctness
>    * Can a formal proof prove that the application behaves in an expected way? Typical unit tests have an enormous amount of variance / unknowns / side-effects.
>    * Are these formal proofs fast enough to run large numbers of them in CI or during development.
> * Traceability
>    * Can we trace the EXACT tests whose result could have possibly changed due to a code change? This allows the absolute minimum of tests run during CI. Determining the test set should be fast enough to actually be viable.
>    * This should support proof-type tests, more standard unit or integration tests, and eventually browser tests.
> * compile/build time
>    * When a change is made, can the application be recompiled in a highly-optimized fashion such that we're rebuilding exactly what needs to be rebuilt, and we don't repeat work every compile? I get so annoyed when I make a one line change in some languages and this can cause multi-minute compile times. Even compile times over 1s for such small changes feels ridiculous.
> * execution time / speed
>    * Is the language efficient enough to run at scale? It does not need C-like performance, but Ruby is a hard upper-bound for how efficient it should be. Ideally we're pushing closer to C/Rust than Ruby.
>    * Is the language and testing system efficient enough that proving correctness (or compliance with the existing test suite) given a code change is trivial? The goal here is to enable incredibly rapid iteration.
> * build size / memory size
>    * Are builds reasonable sized on the disk and in memory, relative to other languages?
>
> A big driver here is noticing the fact that all programming languages designed in the past have had to deal with two MAJOR concessions:
>
> * A human will write it, so the syntax and structure of the language must be easy for a human to read and write.
>    * This is no longer true. As long as the language is sufficiently documented, it will be written directly by AI, with no need for humans to read or write. Removing the need to cater the language to humans will let us optimize further for our actual needs. Take Ruby as an example, it's heavily catered for easy readability and writability, it's optimal developer experience, but it's GLACIAL and painful to operate.
> * Languages need to be designed to run ANYWHERE, because they're extremely time-consuming and intensive to design and create, and it's infeasible to design hyper-specific systems that are catered to a given systems need.
>    * This is no longer true, we can spin up a robust language and framework in an afternoon. We need to drop the idea of portability in favor of hyper-optimization.
>       * The specific environments I will be running code in are:
>          * Developer env: Apple Silicon: an Apple M2 Pro, using 64-bit ARM architecture (AArch64 / arm64). arm64-apple-darwin.
>          * Production is 64-bit ARM (AArch64), on an AWS Graviton4 (Neoverse V2, Armv9.0-A) CPU.
>          * Claude Code (your env: x86-64, an Intel 5th-gen Xeon (Emerald Rapids) in a KVM virtual machine)
>
> Also note, dependencies are largely not needed, writing code is cheap so we will implement most things ourselves.
>
> And lastly, the eventual "goal" we're working towards is a web framework, replacing rails. This can either work with Postgres or we could implement our own database. Again, remember, implementation is cheap. We can iterate towards this goal, it doesn't need to be the starting point.
>
> Now I'd like you to spend a good amount of time investigating what sort of routes we could take here. I really do need to encourage you to think outside of the box and think outside of the standard confines of what is possible or realistic. Agentic AI has HEAVILY changed the parameters that we write code in. We are going to build something incredible and game-changing here, and doing this requires creative thinking, intensive experimentation, rigorous work ethics, and demonstration of expertise of the low level fundamentals of how software runs.
>
> Begin your work.

## 4 (sent mid-task)

> Quick thing, I'd like you to actually dump everything you have in a directory in a branch (code, examples, tests, markdown files, etc), I'm going to continue development work in another session. Also include my prompts in there please.

## 2026-12-14 (Nat, on PR 258)

> Hi, why are we making pure easier to write by hand?? This was explicitly a project goal, we're not devoting resources to improving human experience that could have gone towards improving agentic experience. Ensure this is codified and this sort of work is not done again. And if that work was at the expense of performance or features, it must be undone.

## 2026-12-15 (Nat, on paren slips)

> No, I don't want to change how schema works. I would like some sort of an eval for how often the agent slips up on parens though. We need to figure out how to improve that since that's going to be a persistent problem. Perhaps a syntax change is in order? Try a variety of experiments and see what works.

## 2026-12-15 (Nat, on what pure handlers make possible; docs/one-codebase.md)

> 6. Love it. Just be careful not to pull excess into a frontend bundle, we should be very sensitive to increases in bundle size.

> I wonder, if the frontend is Pure, do we need to be thinking in "APIs" since it's all one codebase? I wonder if the interior between frontend and backend is something that happens for free, and you just write code that accesses the DB for example from the frontend? That might be a crazy idea and a bad idea and a impractical idea, but I'd like to at least spitball it and consider it.

> Just a note, "client sees their own posts and all public ones", this cannot mean that the client needs to have downloaded all of that content. That's completely impractical for a large app and for bandwidth sensitive users.
