# Developer tooling

Pure's users are agents first, so the tools are built for two readers: an editor (through the language server)
and an agent reading terminal output. Everything here is in the `pure` binary; nothing needs installing.

## `pure fmt`: one layout, nesting you can see

```
pure fmt FILES...          # rewrite in place (prints each file it changed)
pure fmt --check FILES...  # exit 1 and name the files that are not formatted
pure fmt -                 # stdin to stdout (what editors call)
pure fmt --parens FILES... # only report lines whose indentation contradicts the parens
pure fmt --fix-parens FILES... # repair miscounted close parens (column-0 rule), then the --parens check
pure fmt --width N ...     # line width, default 100
```

The most common slip in Pure is a paren in the wrong place. A form that closes a little early or late usually
still reads, and the error surfaces somewhere else: an arity error in the enclosing form, a type error, an unused
binding. The formatter makes the nesting visible: its layout is a function of the tree alone, so after
`pure fmt` the indentation of every line *is* its depth.

The rules (`src/fmt.c`):

- A form that fits in the width stays on one line.
- Otherwise the head and a per-form number of leading parts stay on the first line, and every other part goes
  on its own line two columns in. The leading parts are what names the form: the name, parameters and type of
  a `def`; the name and value of a `let`; the variable, bounds, accumulator and initial value of a `for` or
  `while`; the condition of an `if`; the record and value of a `with`; a call's first argument when it is an
  atom. `(lets ...)` puts each name with its value on a line.
- Closing parens close the last line. Nothing nested starts in column 0 (the reader relies on that to find a
  missing close paren, `src/base.c`).
- Comments and blank lines are kept: a comment after code stays on that line, a comment on its own line stays
  on its own line, and runs of blank lines become one.

Before anything is written the result is read back and compared token for token with the input (parens,
atoms, strings, comments), so formatting cannot change a program; it is idempotent (`pure fmt` twice changes
nothing). All 167 `.pure` files in the repository format, and format to a fixed point, in about 1 s in total
(the 700 KB `lib/tzdata.pure` takes 7 ms).

### Misplaced parens, found by indentation

Code written by hand or by an agent is indented to show what the writer meant. When a part of a form sits on its
own line indented no deeper than the line the form opened on, the writer meant it to be outside that form; the
parens put it inside. That is the signature of a misplaced paren, and it is usually at the slip itself rather
than where the compiler later complains. The continuation of a `let`, `if`, `and`, `or`, `lets`, `chain`,
`with` or `case` is allowed to sit flush, because chains such as

```
  (let q (. cx q x) (let u (me x)
  (if (bad q) (fail ...)
  (if ...
```

are a deliberate idiom. Over the repository's 167 files the check reports nothing; on a slip such as

```
(def h ((x int))
  (let a (+ x 1
  (* a 2))))
```

the compiler says `2: (let x value body): let takes 3, given 2`, and now adds

```
3: hint: this line is indented as if it were outside the (+ form opened at line 2, but the parens put it inside: is a paren misplaced?
```

The hint is printed after any error while loading a file (`die_hint` in `src/base.c`); `pure fmt --parens`
runs only the check. For an unclosed form it points inside the form, at the first line that went wrong, not at
the end of the file.

**Miscounted closers.** Agents most often miscount the run of `)))))` that ends a form (an eval builder spent 9 of
its 32 tool calls counting them by hand). Every top-level form starts in column 0 and nothing nested does, so the
count is determined: every form still open where a `(` starts in column 0 closes at the end of the last code line
before it, and a `)` with nothing open is one too many. On such an error the compiler prints each edit
(`a.pure:4: hint: add 1 ) at the end of the line: the (def a.f form opened at line 2 is not closed before the form
at line 5`), and `pure fmt --fix-parens FILE` makes them (`fmt_fix_parens` in `src/fmt.c`), then runs the
indentation check on the result, which still catches a paren misplaced inside a form.

**Slips inside a form.** When an agent edits a form by replacing text, the slip is usually a run of `)` at the end of
some line in the middle (a branch added to a long `if` chain), and the column-0 repair would put the closer at the
form's end instead: that reads, but the `0` meant as one `if`'s else becomes another's fourth part. `fmt_locate` tries
the edit at the end of every line of a form whose count is off by 1 or 2 and keeps the lines after which the form
reads as one form with the fewest fixed-arity forms (`if` 3 parts, `let` 3, `and`/`or` 2, comparisons 2, ...) of the
wrong size. One such line: the compiler names it (`hint: add 1 ) at the end of this line: in the (def route-of form
(line 380), the only line where ...`) and `--fix-parens` makes that edit; two or three: it lists them and falls back to
the column-0 repair. Measured on 250 random slips (one `)` dropped or added at a line end in the bookings eval build,
Pure Draw, `framework/http.pure`, the feed app and `lib/json.pure`): 204 repaired exactly at the slipped line, 33
narrowed to 2-3 lines, 13 left to the column-0 repair, none repaired at a wrong line.
Among lines that tie on arity, the one after which the parens agree with the indentation wins (`fmt_indent_bad`: for
consecutive code lines, a deeper start further right, an equal depth at the same column): agents indent what they
mean. Measured with the same kind of slips (one `)` dropped or added at a random line end of Pure Draw, `framework/http.pure`,
the feed app, `lib/json.pure` and the Crux port, 250 per seed, `--fix-parens` output compared with the original):
exact repairs 211-212 -> 222-233 of 250 over four seeds (85% -> 91%). The rest are ties the column-0 repair settles,
right about half the time. Using indentation before arity was worse (193-212). When the tie is between 2-3 lines and
none is the form's last line, the column-0 repair would certainly be at a line the slip is not, so that form is left
unrepaired and the lines are listed (`not repaired: pick the line its indentation means`): code that reads but is wrong
costs more than one edit. Wrong repairs 28/21/19 -> 22/13/11 of 250 on three seeds, exact repairs unchanged.

## `pure lsp`: the language server

`pure lsp` speaks the Language Server Protocol over stdio. `editors/vscode/` is a VS Code client of about ten
lines (`npm install`, then link or package it); any other editor runs `pure lsp` for `*.pure` files. Open the
repository root as the workspace: `; load:` lines resolve from it (then from the file's own directory), and the
code cache lives there.

| Feature | How |
|---|---|
| Diagnostics while typing | 250 ms after an edit, a forked child loads the document's files (its `; load:` line, then itself) with the editor's unsaved text: the first reader, conversion or type error, with its line, in whichever file it is |
| Paren hint while typing | the `pure fmt --parens` check on the open text, as a warning at the line that went wrong |
| Diagnostics on open and save | the same load, then the document's tests (a failure carries the explanation `pure test` prints: the false subexpression and its operands' values), then in a second child the document's claims: refuted (with the counterexample), unknown, outside the fragment, by `make prove`'s rules (`wrong-*` must be refuted, `bounded-*` may be bounded) |
| Go to definition | the defining form, in any file of the workspace; a name made by an expanding form (`T.save` of a `(table T ...)`) goes to that form |
| Hover | a definition's signature with parameter and result types, the comment above it (or after it on its line), and its file and line; a local's type |
| Completion | locals in scope, every definition the compiler loaded and every one written in the workspace, the special forms; in a `(module P)` file `.x` completes P's names in short form |
| Find references | every use in every `.pure` file of the workspace |
| Rename | definitions and locals; refused for a name made by an expanding form, a primitive, a name already taken, and a new name outside the module of a `(module P)` file that defines it |
| Document symbols, formatting | the top-level forms; `pure fmt` |

Two halves (`src/lsp.c`). What the text says is computed in the server from the formatter's tree, so it works
on a file that does not load: every name with its position, resolved as the compiler resolves it (the innermost
binder, else a global; `.x` in a module file is `P.x`; a generic instance `list.map<.item>` is the names
`list.map` and `P.item`). Because names are global and every call resolves statically by name, a textual
reference *is* a reference: find-references and rename are exact, not a search. Record fields and sum variants
are a separate namespace and are never matched. What the compiler says comes from a forked child per check,
killed when a newer edit supersedes it; tests and claims reuse the code, test-result and proof caches in
`$PURE_CACHE`, so a save reruns only what changed. The server writes the protocol with `write(2)`, never stdio,
so a forked child cannot flush a copy of it.

Measured in the sandbox (x86-64): `examples/app/feed.pure` with its 20 library files loads and runs its 330
tests in 0.43 s from a cold test cache; references to `bytes.concat` across the repository's 167 files (490
uses) take 95 ms the first time (every file read and resolved) and 3 ms after; hover and definition about 1 ms.

## `pure debug`: replay with every step shown

```
pure debug FILES EXPR                 # e.g. '(far (new geo.pt 20 3))'
pure debug FILES --test NAME          # a test's body, then why it fails
pure debug FILES --replay FILE        # an input recorded by PURE_RECORD=DIR (pure serve / pure run)
  [--depth N]  calls stepped into, default 3     [--loops N]  iterations listed per loop, default 3
  [--iter K]   step into iteration K of each loop  [--max N]  lines, default 400
```

A Pure function is a function: its result depends on its arguments and the code, nothing else. So the debugger
needs no breakpoints, no live process and no reverse execution: any point of any run can be recomputed on its
own, with the same answer, as often as wanted. That is time travel for free, and it is what `pure debug` does.
It walks the expression's source the way evaluation went and prints:

- each call of a user function with its result, then (to `--depth`) the callee's parameters and its own steps;
- the value of each `let`, `lets` and `chain` binding;
- the branch each `if` took, and where an `and`/`or` stopped;
- for each `for`/`while`, the bounds, the accumulator after the first `--loops` iterations and after the last,
  and for a `while` the iteration whose condition stopped it; `--iter K` steps into iteration K with the loop
  variable and the accumulator bound;
- for a `case`, the variant taken and its fields.

```
$ pure debug examples/basics.pure '(is-prime 91)' --iter 5 --loops 6
(is-prime 91) => 0
  is-prime n=91
  (while d 2 (+ n 1) found 0 (and (== found 0) (<= (* d d) n)) (if (== (% n d) 0) 1 0)) => 1  (while d from 2 below 92)
    d=2: found = 0
    ...
    d=7: found = 1
      step d=7 from found = 0
      while (and (== found 0) (<= (* d d) n)): true
      if (== (% n d) 0): then
    d=8: (and (== found 0) (<= (* d d) n)) is false: the loop stops
```

Every value shown is computed by compiling the subexpression as a zero-parameter definition and running its
machine code, the same compiler and code as the real run, never an interpreter that could disagree with it. A
value already computed is bound by a definition whose code returns it, so a frame names its arguments by value
rather than repeating its callers' text, and the arena is not reset during a session, so those values stay valid.

**Record and replay.** With `PURE_RECORD=DIR`, `pure serve` writes the input record of every call of the entry,
and `pure run` the input of every step of a program, one file each (`DIR/PID-N.in`: the entry, the argument's
position and type, the database version the handler read, then the value). `pure debug FILES --replay
DIR/PID-N.in [--db DIR]` applies the entry to it again and walks it: a production request or a CLI step,
reproduced exactly and inspected after the fact. A replay refuses a recording whose input type no longer matches
the program.

The database is a persistent value, so a version number names the whole state a request saw. The host notes the
version each handler run read (`hst_ran_seq` in `src/host.c`: the snapshot it was pinned to, or the current
version when a conflicting write made it run again serially, the run whose answer was sent) and the recording
keeps it; `--replay FILE --db DIR` opens the store read-only at that version (as `pure query --at` does) and
passes it as the entry's database. The replay is then exact: same input, same database, same code, same answer,
even after later writes changed the data. Without `--db` the entry gets an empty database. A version that
compaction has since dropped is refused with its number (restore a backup to a scratch directory to replay
it).

```
$ PURE_RECORD=/tmp/rec pure serve lib/bytes.pure framework/http.pure framework/examples/web.pure main --frame http.framer ...
$ curl localhost:8080/hello/nat
$ pure debug lib/bytes.pure framework/http.pure framework/examples/web.pure --replay /tmp/rec/5447-000000.in --depth 1
(main <recorded>) => (http.out out="HTTP/1.1 200 OK\x0d\x0a...Hello, nat!\x0a" close=0 out-blob="")
  main x=(http.in in="GET /hello/nat HTTP/1.1\x0d\x0aHost: ..." now=1797232841813 entropy="..." ...)
  (http.parse x) => (http.request method="GET" path="/hello/nat" ...)
  (handle (http.parse x)) => (http.response status=200 headers="content-type: text/plain\x0d\x0a" body="Hello, nat!\x0a" blob="")
  ...
```

**Explaining a failing test.** `pure test` (and the language server) already prints the false subexpression of a
failing test and its operands' values; `pure debug FILES --test NAME` adds the whole evaluation above it.

Limits: an `arr`/`bytes`/`flat` element body is not stepped into (it needs its index); definitions made by
expanding forms and ones with more than six parameters show their value, not their steps.

## `pure dap`: the stepping view in an editor

`pure dap` speaks the Debug Adapter Protocol on stdin/stdout, so VS Code (and any DAP client: nvim-dap, Emacs
dap-mode, Zed) can step through the same replay. A launch names the program file and one of `expr`, `test` or
`replay` (with `db` for a recorded handler's database), plus `depth` (6), `loops` (5) and `maxSteps` (20000).

The adapter runs the whole replay at launch, exactly as `pure debug` does, and keeps every line as a step with
the call stack then live and each frame's bindings. Stepping is moving through that list, so it goes both ways:

| Request | What it does |
|---|---|
| `next` / `stepIn` / `stepOut` | The next step at the same call depth / the next step / the first step after the call returns. On the entry line (the result of the whole expression), `next` steps in. |
| `stepBack`, `reverseContinue` | The same, backwards: every value is already known, nothing is re-run. |
| breakpoints, `continue` | Stop on the next step whose innermost frame is on a breakpoint's file and line. A line no step reaches is reported unverified. |
| `stackTrace` | The calls live at the step (definition, file, line of the subexpression), innermost first. |
| `variables` | The frame's `let` bindings, parameters, loop variables and case binders, and `(step)`: the step's text. |
| `evaluate` | Any expression in the frame (watch, hover, debug console), compiled with the frame's bindings bound to their values; `.x` means `P.x` in a module's file. |

Each step is also sent as an `output` event (`[i/n] text`), so the debug console reads as the `pure debug` trace.
Loops step into every iteration shown, with the loop variable and the accumulator as it entered bound.

`editors/vscode` registers the `pure` debug type: F5 in a `.pure` file replays the test under the cursor (or
asks for an expression), "Pure: Replay Test Under Cursor" does the same from the palette, and `launch.json`
snippets cover expressions, tests and recorded inputs. Not yet run inside VS Code itself: checked with a
scripted DAP client (initialize, launch, breakpoints, all step requests both ways, stack, variables, evaluate).

## `pure calls`: one function over many inputs

`build/pure calls FILES [--db DIR] [--config FILE]... [--files NAME=DIR]... [--key NAME=FILE]... FN < FRAMES` compiles the program once and applies `FN` (bytes -> bytes; with `--db` its first parameter is that store's current version, read-only, and with `--config` its last is the settings record, as `pure serve`'s entry) to each input on
standard input, for tools that check a program against thousands of recorded cases. Frames are a little-endian u32 length and that many
bytes. Output: first a frame of `HASH NAME` lines, the definitions `FN` can reach with their shallow hashes; then per input a byte (1, or
0 when the call trapped, reason on stderr), the answer's frame, and a frame holding a bit set over those lines: the functions the call
executed and the records, sums and contracts they name. An answer holds for the same input while every definition in its set keeps its
hash, so a caller can keep answers and rerun only what an edit reaches (`tools/replay.py` does: 8,293 recorded Rails requests in 10 s
from nothing and 2 s when nothing changed, 4 sandbox cores). A trap ends its own call only. `src/calls.c`; `python3 tests/calls.py`.

## `pure map`: planning queries for agents

`build/pure map FILES` prints one line per definition of the files named (file:line, kind, parameters, result, how many definitions use it, the header comment; a table or migration on one line with what it generates, tests as one list). `build/pure map FILES NAME...` prints a name's source, every line that uses it (file:line), what it uses, the tests and claims that reach it through calls (static, so a superset of what selection reruns after an edit) and the `PURE_TEST_ONLY=... build/pure test` / `PURE_PROVE_ONLY=... build/pure prove` commands for exactly those. `REC.FIELD` lists a field's reads and `with` writes; a record lists its `(new R ...)` sites, a sum its `case` and `make` sites; `PREFIX.` lists names by prefix; an unknown name lists names containing it. `src/map.c`; measured in `docs/language.md`.

Measured (2026-12-14, fresh general-purpose agents, Opus, planning only, two tasks: `PATCH /posts/ID` with live pushes in the feed app, an Alt+I ids overlay in Pure Draw):

| Run | feed: tool calls, tokens, time | Draw: tool calls, tokens, time |
|---|---|---|
| before (no map, no docs/language.md) | 17, 128k, 187 s | 17, 132k, 121 s |
| after, docs only point to map | 17, 127k, 170 s; 17, 126k, 167 s | 15, 144k, 140 s; 18, 120k, 120 s |
| after, prompt says to use map | 21, 130k, 157 s | 24, 130k, 151 s |

Agents did not reach for `map` from the docs alone (they grepped and read ranges). Told to use it, they used it for reach and construction sites: the plans named the affected tests from `map` (84 of 90 feed tests), used `PURE_TEST_ONLY`/`PURE_PROVE_ONLY` and the bare file instead of `$(sed ...)` load lists, and found the single `(new xa.model ...)` site directly. Cost did not fall: both tasks hinge on reading the code that changes (the live cursor design, the positional settings line), which agents still read by line ranges. What remains costly is in strings (`map` cannot see key tables inside string literals) and in subsystem design (how live delivery works), not in finding names.

Second round (same day): per-app notes (`examples/app/NOTES.md`, `apps/excalidraw/NOTES.md`: wiring and a recipe per common change; `pure map` prints the path) and string search (`build/pure map FILES '"WORD'`: every string literal holding WORD, so key tables and action words are visible). Four new planning tasks, prompts unchanged between runs and not mentioning map or the notes:

| Task | before: calls, tokens, time | with notes + string search |
|---|---|---|
| feed: likes (table, counts, cascade) | 20, 162k, 181 s | 22, 145k, 183 s |
| feed: profile bio (`PATCH /me`) | 19, 119k, 125 s | 22, 131k, 165 s |
| Draw: duplicate to the right (Ctrl+Shift+D) | 22, 143k, 151 s | 17, 139k, 134 s |
| Draw: lock all / unlock all | 9, 109k, 102 s | 10, 119k, 105 s |
| total | 70, 533k, 559 s | 71, 534k, 587 s |

No cost reduction: the difference is inside run-to-run noise. Draw agents read the notes and cited them (view mode is enforced only on keys, a shortcut needs three key strings, Ctrl+Shift+D arrives as `ctrl+D`), facts earlier agents missed or got wrong; feed agents still read `docs/tables.md` to decide new table versus new field. The notes are kept as correctness aids, not as a speed-up. Planning cost is dominated by reading the regions to change.

Third round: `AGENTS.md` cut from 51 KB to 11 KB (the per-file repository map and every check command moved to `docs/repo-map.md`; what every agent needs stays: start here, the phase rules, priorities, a short map, the main commands, invariants, working rules). Same four tasks, prompts now saying "follow AGENTS.md, read it first if it is not in your context":

| Task | round 2 (notes) | AGENTS.md 11 KB |
|---|---|---|
| feed: likes | 22, 145k, 183 s | 31, 181k, 295 s (applied the plan to a copy and ran the whole suite and every claim) |
| feed: profile bio | 22, 131k, 165 s | 18, 135k, 190 s (same, plus a real database migrate check) |
| Draw: duplicate to the right | 17, 139k, 134 s | 8, 110k, 87 s |
| Draw: lock all / unlock all | 10, 119k, 105 s | 14, 110k, 111 s |

A subagent that only answers "OK" uses 57,634 tokens with the 51 KB file and 57,597 with the 11 KB one: subagents do not load `CLAUDE.md`, so these planning measurements never carried AGENTS.md as fixed context, and the cut cannot show up in them (the earlier "fixed context dominates" reading was wrong). Where it does count is a top-level Claude Code session in the repository, which imports `AGENTS.md` through `CLAUDE.md` on every start: 40 KB (about 10k tokens) less there. The Draw plans were cheaper this round and the feed plans dearer, because the feed agents chose to verify their plans by running them; with four tasks and this much variance, that is noise, not an effect of the cut.
