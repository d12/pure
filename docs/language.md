# Pure for agents: the one-page reference

Read this before writing Pure. It is the working subset of `docs/design.md` (the full reference, 180 KB). Every snippet here is in `examples/language.pure` (section 6's in `examples/tally.pure`), so `build/pure test examples/language.pure` and `build/pure prove examples/language.pure` check it.

## 0. How to work: fewest tool calls

Every tool call is a round trip, and most of the cost of a Pure build is calls spent looking things up one at a time and checking output by hand. A new program fits in about twelve calls:

1. **Learn in one call.** Read this page (19 KB) and the template you will copy: `examples/tally.pure` for a command-line program; for a JSON server also `docs/lang-server.md` and `framework/examples/api.pure`. Read each file whole with your file-reading tool, not several in one shell command (long output is cut).
2. **Do not map whole libraries.** The library cards are the API you need: section 6 here, plus the server card in `docs/lang-server.md` for a server. Look up only a name the card lacks, all such names in one command (`build/pure map lib/X.pure NAME...`).
3. **Write the whole program in one write.** Do not grow it piece by piece.
4. **Check with one script.** For a server, copy `framework/examples/check.py` (`docs/lang-server.md`). Otherwise write `check.sh` once: it builds, then runs every worked example and every error rule in the spec and prints only mismatches (expected vs actual). Run it after each fix; do not write new ad-hoc commands.
5. **On a paren error** run `build/pure fmt --fix-parens FILE`; never count parens by hand.
6. **Finish in one call:** delivery files, notes and the commit together.

## 1. Find your way before you read files

Use `pure map` before you read whole files. Large apps are 90 to 130 KB of source, and `pure map` answers most planning questions in one call.

```
build/pure map FILE.pure                # index: file:line kind name (params) -> result  <-N users  ; header comment
build/pure map FILE.pure NAME...        # NAME's source, every use (file:line + the line), what it uses,
                                        #   the tests and claims that reach it, and the commands that run exactly those
build/pure map FILE.pure REC.FIELD      # every read (. REC FIELD e) and every (with REC e (FIELD v)) of one field
build/pure map FILE.pure PREFIX.        # index lines of every name starting with PREFIX. (e.g. bytes. json. post.)
build/pure map FILE.pure WORD           # a name that does not exist lists the names containing WORD
build/pure map FILE.pure '"WORD'        # every string literal holding WORD in the app's files (key tables, action words, labels)
```

An app's `NOTES.md` (beside its files; `pure map` prints the path) says how it is wired and the recipe for each common change: read it before planning.

The index lists only the files you name (not what their `; load:` lines pull in); `new` is positional, so adding a record field means editing every `(new R ...)` site `pure map` shows. More: `docs/tooling.md`.

## 2. Files, loading, names

- **`; load:` lines.** A file's first line `; load: lib/bytes.pure framework/http.pure` names the files it needs. Every `pure` command loads them first, transitively and each once, so `build/pure test examples/app/feed.pure` is the whole command. Paths are tried from the working directory, then from each parent of the file's directory, then from the toolchain root (the directory above `build/pure`), so a program anywhere on disk writes `; load: lib/text.pure` with no copies. `PURE_LOAD_LINES=0` turns this off.
- **One flat store.** All files load into one global namespace. Defining the same name twice is an error. This includes test and claim names, so prefix them (`app-...`, `xt-...`).
- **Library prefixes.** Library names carry a prefix: `bytes.find`, `json.obj`. A file that starts with `(module P)` may write `.x` for `P.x` (`docs/modules.md`).
- **No imports, no dynamic dispatch.** Calls resolve statically by name.
- **Layout.**
  - The language: the compiler/runtime in C (`src/`) and the standard library (`lib/`).
  - The web framework is a separate layer, written in Pure (`framework/`). Never put HTTP in `src/` (`docs/architecture.md`).
  - Apps: `examples/app/feed.pure` (a JSON+HTML social feed), `apps/excalidraw/` (Pure Draw: a Wasm front end plus a server); the Crux port lives in `d12/crux-app-pure`, with Pure as a submodule.

## 3. Syntax

One spelling per construct. There is no sugar: no `cond`, no variadic `+`, no string interpolation. A chain of conditions is one `if` with several arms, never an `if` nested in an `else`; a run of conditions is one `and` (or `or`) with several parts.

```
(def lang.add (a b) (+ a b))                ; bare params are int; result type defaults to int
(def lang.greet ((name bytes) n) bytes (bytes.concat "hi " (bytes.cat3 name "#" (bytes.format-int n))))
(def lang.seven () 7)                       ; constants are 0-param defs: (lang.seven)
(rec lang.pt (x int) (y int) (tag bytes))   ; immutable record, fields in order
(sum lang.shape (circle (r int)) (rect (w int) (h int)) (dot))
(generic (T) (def lang.pair ((a T) (b T)) (arr T) (arr 2 i (if (== i 0) a b))))   ; use: (lang.pair<bytes> "x" "y")
(test NAME expr)                            ; passes iff expr evaluates to nonzero
(prove NAME (x (s bytes)) expr)             ; claim: expr != 0 for ALL values of the parameters
(summary NAME f (params) r post)            ; claim about one call: (let r (f params) post) for all params
```

Types: `int` (64-bit), `float`, `bytes` (byte string), `db` (persistent ordered map), `(arr T)`, a record name, a sum name, a generic instance `list.option<int>`. A function takes at most 6 parameters; more are packed into a record automatically.

| Expression | Meaning |
|---|---|
| `(if c t e)`, `(if c1 e1 c2 e2 ... else)` | the first arm whose condition is nonzero (true iff nonzero), else the last part; adding an arm adds a line and no `)` |
| `(and a b ...)` `(or a b ...)` `(not a)` | and/or take 2 or more parts, evaluated left to right, stopping early |
| `(let x v body)`, `(lets a e1 b e2 body)` | binding; `lets` is flat nested lets |
| `(chain v x (+ v 1) (* v 10))` | each step sees the previous value as `v` |
| `(for i lo hi acc init body)` | fold `acc` over `i` in `[lo, hi)` |
| `(while i lo hi acc init cond body)` | the same, stopping once `cond` is 0 (tested before each step) |
| `(arr n i body)`, `(bytes n i body)` | build `n` elements; for `bytes`, each element is the low byte of `body` |
| `(flat n i piece)` | concatenate `n` byte pieces in one pass |
| `(len a)` `(get a i dflt)` `(bget s i dflt)` | length; element (or `dflt` if out of range); byte as int |
| `(set a i v)` `(bset s i v)` | a copy with one element replaced; in place inside a loop that owns the block |
| `(new R v...)` | build a record: every field, in declaration order |
| `(. R field e)` | read a field; the record name is required |
| `(with R e (f v)...)` | copy of `e` with the named fields replaced |
| `(make S variant v...)` | build a variant of sum `S` |
| `(case S e (variant (x...) body)...)` | exactly one arm per variant; fields are bound by position |
| `(zero T)` | 0, `""`, empty array, a record of zeros, or the first variant |
| `"..."` | bytes literal; escapes `\\ \" \n \t \r \0 \xHH` |

Primitives (ints only): `+ - * / % band bor bxor shl shr min max == != < <= > >= neg not clz ctz popcount`. Byte strings: `(bytes-same a b)` or `bytes.eq` for equality, never `==`. Database: `db-empty db-put db-del db-get db-has db-count db-next db-prev db-seek db-rank db-nth db-fold`, and `db-watch`/`db-seen` (the rows a read observed) (`docs/db.md`). Crypto, compression and blob primitives: `docs/design.md`, "The language".

## 4. Semantics that bite

- **Arithmetic is total and wraps.** `(/ x 0)` is 0, `(% x 0)` is x, `MIN/-1` is MIN, shift amounts are taken mod 64, and `+`/`*` wrap at 64 bits.
- **Reads are total.** `get` and `bget` return their default when the index is out of range.
- **No recursion,** direct or mutual, so every program terminates. Use `for`/`while` with explicit bounds.
- **Everything is immutable.** The way to "update" is `with` or `set`.
- **Records are positional in `new`.** Adding a field to a record means every `(new R ...)` must grow; `pure map FILE R` lists them. Prefer `(with R (zero R) ...)`, or a constructor def, when building far from the declaration.
- **Strict operators.** `+`, `*` and `==` take exactly 2 arguments. Nest them: `(+ (+ a b) c)`. `and`/`or` take 2 or more: `(and a b c)`.
- **`==` is for ints only.** Compare bytes with `bytes.eq`.
- **Parameters default to int.** A parameter without a type is an int. Give `bytes`, records and arrays an explicit type: `((s bytes) (p lang.pt))`.
- **Primitives win over definitions.** A definition named after a primitive (`get`, `len`, `set`, `max`, ...) loads, but every call still goes to the primitive. Do not reuse those names.
- **Fields starting with `_` are sealed.** Only `M.*` definitions in the record's own file may build the record or read those fields. This is how `json`, `html` and `http.response` values stay well-formed.
- **Loops update in place only when every step ends in `(new R ...)` or `set`.** `(with R acc ...)` on a loop's own accumulator binds the whole record and turns in-place updates off, so a stack or buffer in it is copied every step (`lib/rx.pure` went from out of memory to 10 ns a step by spelling its steps as `new`).
- **Errors name the fix.** Load errors give `file:line` and the likely repair: a near name, the missing `case` arm, the field list of a `new` with the wrong count, the recursion that is not allowed. Read the error before you look anything up.

## 5. Tests, claims, summaries

- **Tests.** `(test NAME expr)` must be closed: no inputs, no I/O. A failing test prints the false subexpression and its operands' values.
  - Test a handler by calling it on a literal input. Each app has helpers for this: the feed app's `call`/`world`, Pure Draw's `xt.run "MSG\nMSG"`.
- **Claims.** `(prove NAME params expr)` must hold for every input. State an implication as `(or (not pre) post)`.
  - The prover first tries random samples on the compiled code, so a false claim is refuted fast, with a counterexample.
  - A claim named `wrong-*` is meant to be false; `make prove` requires it to be REFUTED. One named `bounded-*` may be proved only for blocks up to 8 bytes.
  - `PURE_SHOW_MODEL=1` shows the model behind an `unknown` verdict.
- **Summaries.** `(summary NAME f (params) r post)` is proved once against `f`'s body. After that, every other proof sees `f` only through its summaries. That keeps whole-app claims cheap (the feed app's `app-no-5xx` is built from handler summaries), but `f`'s effects are then hidden. So:
  - do not give a status summary to a handler you want to prove claims about its writes for (`delete-post` has none, for that reason);
  - if you add a handler under a router that has a summary, add the handler's summary too, or the router's summary will read its whole body.

## 6. A command-line program, and the library

For a JSON server with storage, read `docs/lang-server.md` next (tables, the server entry, the server card); this section's library card applies there too.


A program never does I/O: it returns the effects it wants and the runtime calls it again with the results (`docs/programs.md` lists every field; you rarely need more than below). Copy `examples/tally.pure`: it reads the file named on the command line, sets exit codes, and is the whole pattern.

```
(rec ta.in (args (arr bytes)) (step int) (files (arr sys.file)))                  ; fields bound by name; add stdin, env, ...
(rec ta.out (out bytes) (err bytes) (code int) (again int) (read (arr bytes)))     ; stdout, stderr, exit code
(def ta.main ((x ta.in)) ta.out ...)
;   step 0: check args; to read files return (new ta.out "" "" 0 1 paths)          ; again 1 + read: call me back
;   step 1: (. ta.in files x) holds one (sys.file path ok data) per path, in order
```

```
build/pure build prog.pure ta.main -o prog     # a native executable (ms to build): put this in `build`, then exec ./prog
build/pure run prog.pure ta.main ARGS...       # or run from source (compiles on each start)
```

The library card for a text-processing program: every call below, with its parameters, result and edge cases, so you need not map the libraries. Module `X.` is in `lib/X.pure` (`utf8.` in `lib/utf8.pure`). For a name not here, `build/pure map lib/X.pure NAME` (one name) or `build/pure map lib/X.pure X.` (a module's index).

```
; lines, fields, words
sys.lines (s) -> (arr bytes)              ; without \n or \r\n; a lone \r stays
sys.split (s c) -> (arr bytes)            ; by byte c, empty fields kept: "a::b" -> [a "" b], "" -> [""]
text.split (s sep) -> (arr bytes)         ; by a byte string
text.split-once (s sep side) -> bytes     ; side 0: before the first sep, 1: after it ("" if none)
sys.words (s) -> (arr bytes)              ; runs of non-space bytes
; trim, find, compare
bytes.trim (s) text.trim-left (s) text.trim-right (s) -> bytes   ; ASCII space \t \n \v \f \r (bytes.is-space c)
bytes.find (s p) -> int                   ; first index of p, or -1; text.find-from (s p from)
bytes.index-of-byte (s c) -> int          ; -1 if absent; bytes.count-byte (s c); bytes.nth-byte-pos (s c k): k-th from 1 (k = 0 gives len s), len s if fewer
bytes.starts-with (s p) bytes.ends-with (s p) bytes.contains (s p) -> int
bytes.eq (a b) -> int                     ; never == on bytes; bytes.compare (a b) -> -1/0/1 bytewise
bytes.slice (s from to) -> bytes          ; [from, to), clamped; (bget s i d) is byte i or d
text.replace (s old new) bytes.to-lower (s) bytes.to-upper (s) -> bytes
; numbers and layout
bytes.is-int (s) -> int                   ; [+-]?[0-9]+ (a sign allowed); text.all-digits (s): [0-9]+ only, for ids and limits
; bytes.parse-int (s): its value, 0 if not is-int
bytes.format-int (n) -> bytes             ; text.group-digits (n ",") -> "-1,234,567"
text.pad-left (s w c) text.pad-right (s w c) -> bytes   ; to w BYTES with byte c (32 = space); never truncates
text.repeat (s n) -> bytes
; joining
bytes.join (parts) text.join (parts sep) sys.unlines (lines) -> bytes   ; unlines: each line + \n
bytes.cat3 (a b c) bytes.cat4 (a b c d) -> bytes
; arguments (args excludes the program name)
sys.option (args "--n" "default") -> bytes   ; --n V or --n=V, FIRST occurrence; walk args yourself when the last must win
sys.option-int (args "--n" d) -> int; sys.flag (args "--x") -> int
sys.positional (args (arr 1 i "--n")) -> (arr bytes)   ; non-option args; names the options that take a value
; UTF-8 (by code point)
utf8.count (s) -> int; utf8.slice (s from to) -> bytes; utf8.truncate (s n tail) -> bytes (at most n characters)
; sorting (all stable) and searching
sort.bytes (a) sort.ints (a) sort.unique-bytes (a)                    ; sorted copies
sort.order-bytes (keys) sort.order-ints (keys) sort.order-ints-desc (keys) -> (arr int)   ; the permutation
sort.then-bytes (order keys) -> (arr int)  ; re-sort an order stably by keys; apply with sort.permute-bytes (a order)
sort.group-bytes (keys) -> (arr int)       ; group id per key, ids by first appearance; sort.groups (ids) = count; sort.firsts (ids)
sort.lower-bytes (sorted x) sort.lower-int (sorted x) -> int   ; first index with element >= x, len if none
; arrays
sys.where (flags) -> (arr int)            ; indices of non-zero flags; sys.pick (a ix) -> (arr bytes)
sys.flatten (arr of arrays) -> (arr bytes); bytes.scan-sum (a) s[i] = a[0]+..+a[i]; bytes.scan-max (a)
```

`text.pad-left` and `text.pad-right` count bytes; for UTF-8 text pad by `utf8.count`. Bytes may hold any byte, `\x00` included.

**Collections without recursion.** There is no recursion and no mutable collection, so each step is a whole-array pass. These are tested in `examples/tally.pure`:

| Need | Idiom |
|---|---|
| sum by key | `(lets g (sort.group-bytes keys) (for i 0 (len keys) s (arr (sort.groups g) j 0) (let d (get g i 0) (set s d (+ (get s d 0) (get vals i 0))))))`: one total per distinct key, in order of first appearance |
| distinct keys | `(sort.permute-bytes keys (sort.firsts (sort.group-bytes keys)))` (first-appearance order); `sort.unique-bytes` (sorted) |
| filter | `(sys.pick a (sys.where (arr (len a) i KEEP)))`: `sys.where` gives the indices whose flag is non-zero |
| sort by several keys | sort by the last key first, then `sort.then-*` reorders stably: `(sort.then-bytes (sort.order-ints-desc vals) names)` is by name, then by value descending; apply with `sort.permute-bytes` |
| binary search | `(sort.lower-bytes sorted x)`: the first index whose element is `>= x` (`len` if none); `sort.lower-int` |
| running totals | `(bytes.scan-sum a)`: `s[i] = a[0] + ... + a[i]` |
| totals over a tree of names (`a:b:c`) | map `:` to `\x00` so a bytewise sort puts each subtree right after its node; sort once, `bytes.scan-sum` the amounts, and a node's total is the sum over `[lower(name), lower(name ++ "\x01"))` by two `sort.lower-bytes` |
| build a list | compute its length, then `(arr n i ...)`; or make an `(arr n i PIECES)` of arrays and `sys.flatten` it. Appending in a `for` copies the array on each step (O(n²)) |

**Loops in place of recursion.** Design the algorithm as you would with mutable variables, then translate it mechanically; do not search for a clever whole-array formulation.

| You would write | Write |
|---|---|
| a loop over items with variables `cur`, `err`, `out[]` | `(for i 0 n s (new R cur err out) BODY)`: the variables are one record `R`; every branch of BODY ends in `(new R ...)` with each field's next value |
| `out[i] = v`, `count[k] += 1` inside that loop | `(set (. R out s) i v)` as that field's next value: updated in place, O(1) per step |
| `break` / return early | `(while i 0 n s START (CONTINUE? s) BODY)`, or keep a `done` field and leave the state unchanged once it is set |
| a recursive tree walk or recursive-descent parser | an explicit stack: an `(arr int)` field plus a depth field in the state, `set` to push, depth - 1 to pop; bound the loop by the input length |
| recursion with memo (DP) | an array filled in index order: `(for i 0 n t (arr n j 0) (set t i (f (get t (- i 1) 0) ...)))` |
| a tree of `a:b:c` names | sorted keys with `:` as `\x00` (the tree-totals idiom above) |

`ta.groups` in `examples/tally.pure` is the worked example: lines `H name` start a group, indented lines add to it, and an indented line before any header is an error at its line, in one loop whose state record holds the current group, the first error, each line's owner and each group's sum. Write each step as `(new R ...)` with each array field written as `(set (. R f s) i v)` or passed on as `(. R f s)`, not `(with R s ...)` (which copies the arrays every step).

**Parens.** A miscounted run of `)))))` at the end of a line is the commonest slip. On a paren error the compiler prints the exact fix, naming the line inside the form where the run is short or long (`hint: add 1 ) at the end of this line`), and `build/pure fmt --fix-parens FILE` applies it: every form still open where a `(` starts in column 0 closes at the end of the last code line before it, and a `)` with nothing open is removed. Run it instead of counting.

## 7. Commands (from the repository root; `make` builds `build/pure`)

```
build/pure map FILE [NAME...]                              # plan (section 1)
PURE_TEST_ONLY=a-,b build/pure test FILE                   # run only tests named a-* or b (comma-separated prefixes)
PURE_PROVE_ONLY=app-gate,post. build/pure prove FILE       # prove only those claims
build/pure debug FILE '(expr)'                             # evaluate an expression with every call and binding shown
build/pure debug FILE --test NAME                          # replay one test
build/pure run FILE FN ARGS...                             # run a function, or a program entry (docs/programs.md)
build/pure fmt --check FILE                                # canonical layout; --parens finds misplaced parens
build/pure fmt --fix-parens FILE                           # repair miscounted close parens (section 6)
make app-feed | make app-draw                              # an app's whole suite, as CI runs it
```

- **Repeat runs are cheap.** Test results and proofs are cached by content in `.pure-cache`, so a rerun only does what an edit changed.
- **Interactive loops** (the edit/verify half): `build/pure watch FILE` reruns the affected tests and claims on every save, and `pure session` replays edits.
- **Entry shapes.**
  - A server's entry takes and returns records bound by field name: `(def main ((d db) (x http.in)) http.dbout)` (`framework/http.pure`, header).
  - A CLI program is `(def P.main ((x P.in)) P.out)` (`docs/programs.md`).
  - A browser front end is a step function compiled by `pure wasm --step` (`docs/frontend-wasm.md`).

## 8. Where to read more

| Subject | File |
|---|---|
| A JSON server with storage: tables, the server entry, the server card | `docs/lang-server.md` |
| Full language reference, guarantees, measurements | `docs/design.md` |
| Tables, migrations | `docs/tables.md` |
| Database primitives | `docs/db.md` |
| Generics, `option`/`result` | `docs/generics.md`, `lib/list.pure` |
| HTML, JSON, forms, sessions, CSRF | `docs/web.md` |
| The host contract, and what goes in `framework/` vs `src/` | `docs/architecture.md` |
| Outgoing calls (contracts) | `docs/effects.md` |
| Jobs | `docs/jobs.md` |
| Live updates | `docs/live.md` |
| Front ends | `docs/frontend-wasm.md` |
| Tooling | `docs/tooling.md` |
