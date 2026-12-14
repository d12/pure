# Getting started with Pure

This walks through writing Pure by hand, from a first function to a proof and a command-line program. Every snippet is in [`examples/tutorial.pure`](../examples/tutorial.pure), which `make check` runs, so the code here is known to work. The full reference is [`docs/design.md`](design.md).

Pure is written as s-expressions: every form is `(name parts...)`, and only `(` and `)` group. There is no other syntax to learn, but there are a few rules other languages do not have:

- **Every program terminates.** There is no recursion, and every loop has an explicit bound.
- **Everything is a value.** No I/O, globals, `nil`, exceptions or function values. A function's result is its body's value.
- **Every operation is total.** `(/ 7 0)` is 0, reading past the end of an array returns the default you gave, arithmetic wraps at 64 bits.

Those rules are what let Pure prove claims about your code and rerun only the tests an edit can affect.

## 1. A first file

Build once (the first `make` also builds the crypto library, about 35 s):

```bash
make
```

Put this in `hello.pure`:

```lisp
(def double (x) (* x 2))
(test double-21 (== (double 21) 42))
```

`(def NAME (PARAMS) BODY)` defines a function. `(test NAME EXPR)` passes when `EXPR` is nonzero. Run the tests, then call the function:

```bash
build/pure test hello.pure          # 1 tests, 0 failed; ...
build/pure run hello.pure double 21 # 42
```

Names are global across every file you load, so a name can be used once. Libraries use a prefix (`bytes.eq`, `json.get`); give your own definitions one too as a program grows, or start the file with `(module app)` and write `.double` for `app.double` ([`docs/modules.md`](modules.md)). A few short names are taken by primitives (`sign`, `set`, `len`...); the error says so if you pick one.

## 2. Values and types

There are four base types: `int` (64-bit, wrapping), `float`, `bytes` (strings are bytes) and `db` (the database). Then arrays `(arr T)`, records and sums.

A parameter written bare is an `int`. Give any other type as `(name T)`, and the result type after the parameters (it defaults to `int`):

```lisp
(def shout ((s bytes)) bytes (str s "!"))
(def initial ((name bytes)) (bget name 0 0))     ; the first byte, or 0 if name is empty
```

Forgetting the type is the most common slip. The error says what happened:

```
hello.pure:3: initial: bget takes bytes: expected bytes, got int (name is a parameter written without a type, so it is an int: write (name bytes))
```

`true` and `false` are 1 and 0; conditions treat any nonzero int as true. Arithmetic is the machine's: `(+ 9223372036854775807 1)` is `-9223372036854775808`, `(/ 7 0)` is 0 and `(% 7 0)` is 7. Comparing bytes is `bytes.eq` (from `lib/bytes.pure`), not `==`, which takes ints.

## 3. Choosing

`if` always has an else, because every expression has a value. For several tests use `cond`: pairs of a test and its value, then the default.

```lisp
(def signum (x) (cond (< x 0) -1 (== x 0) 0 1))
(def clamp (x lo hi) (max lo (min x hi)))
```

`+`, `*`, `and`, `or`, `min`, `max`, `band`, `bor` and `bxor` take any number of arguments: `(and (>= x 0) (< x 10) (>= y 0))`. `-` takes two; negation is `(neg x)`, logical not is `(not x)`.

`let` binds one name: `(let x VALUE BODY)`. `lets` binds several in order, each seeing the ones before:

```lisp
(def fee (age member) (lets base (if (< age 12) 500 900) off (if member 200 0) (- base off)))
```

`(chain x e0 e1 ... en)` threads one name through steps, each seeing the previous value as `x`, which is how a database or a builder is passed along.

## 4. Loops

A loop folds an accumulator over a counted range. `(for i LO HI acc INIT BODY)` runs `BODY` for `i` from `LO` up to (not including) `HI`, and `BODY`'s value is the next `acc`:

```lisp
(def sum-to (n) (for i 0 n acc 0 (+ acc i)))
```

`while` adds a condition after the start value; the loop stops early once it is 0:

```lisp
(def first-space ((s bytes)) (while i 0 (len s) at -1 (< at 0) (if (== (bget s i 0) 32) i -1)))
```

A function that calls itself, directly or through others, is refused at load (`recursion through f ...: use a bounded for/while loop`).

## 5. Arrays and bytes

`(arr N i BODY)` builds an array whose element `i` is `BODY`; `(bytes N i BODY)` builds bytes the same way. `(arr-of a b c)` is a literal. Reads take a default for an index out of range: `(get xs i DEFAULT)` for arrays, `(bget s i DEFAULT)` for bytes. `(len x)` works on both.

```lisp
(def squares (n) (arr int) (arr n i (* i i)))
(def total ((xs (arr int))) (for i 0 (len xs) acc 0 (+ acc (get xs i 0))))
(def upper ((s bytes)) bytes
  (bytes (len s) i (let c (bget s i 0) (if (and (>= c 97) (<= c 122)) (- c 32) c))))
```

`(str a b c)` joins bytes. `(flat N i PIECE)` joins `N` pieces computed from `i`, in one pass. An int becomes text with `bytes.format-int`:

```lisp
(def csv-line ((xs (arr int))) bytes
  (flat (len xs) i (str (if (> i 0) "," "") (bytes.format-int (get xs i 0)))))
```

Values never change: `(set xs i v)` is a copy of `xs` with one element replaced. Inside a loop that owns its accumulator the compiler does it in place, so building an array or a string in a loop is linear ([`docs/design.md`](design.md), "Loops that own their accumulator").

To use a library, load its file with yours: `build/pure test lib/bytes.pure hello.pure`. An example file names what it needs on its first line, `; load: lib/bytes.pure`, which `make` reads.

## 6. Records and sums

A record is a fixed set of named fields:

```lisp
(rec item (name bytes) (qty int) (cents int))
(def line-total ((it item)) (* (. qty it) (. cents it)))
(def restock ((it item) n) item (with item it (qty (+ (. qty it) n))))
```

`(new item "pen" 3 150)` builds one, with values in field order. `(. qty it)` reads a field. `(with item it (qty 5))` is `it` with the fields named replaced.

`(. field e)` works when the definition itself says which record `e` is: a typed parameter, a `let` of a `new`, `with`, field read, `get` or call of a function defined earlier, a loop accumulator, or a `case` binder. Otherwise write the record type too, `(. item qty e)`, which is also the form generated code uses. Both mean the same thing.

A sum is one of several variants, each with its own fields. `case` takes it apart and must have exactly one arm per variant, so adding a variant later points at every `case` that needs a new arm:

```lisp
(sum payment (cash) (card (last4 bytes)) (voucher (code bytes) (cents int)))
(def describe ((p payment)) bytes
  (case payment p
    (cash () "cash")
    (card (last4) (str "card ending " last4))
    (voucher (code cents) (str "voucher " code " for " (bytes.format-int cents)))))
```

`(make payment card "4242")` builds a variant. A missing arm is reported with the arm to add: `case on payment must have exactly one arm per variant; missing (voucher (code cents) ...)`.

## 7. Proofs

A test checks one input. A claim checks all of them:

```lisp
(prove clamp-in-range (x lo hi)
  (or (> lo hi) (and (>= (clamp x lo hi) lo) (<= (clamp x lo hi) hi))))
(prove restock-adds ((it item) n) (== (. qty (restock it n)) (+ (. qty it) n)))
(prove wrong-double-grows (x) (> (double x) x))
```

```
$ build/pure prove lib/bytes.pure examples/tutorial.pure
clamp-in-range               proved  (7.2 ms)
restock-adds                 proved  (3.8 ms)
wrong-double-grows           REFUTED by random sample 2 on the compiled code: x=-5 (2.7 ms)
```

`proved` means true for every 64-bit value of every parameter. `REFUTED` comes with a counterexample that was run on the compiled code: doubling a negative number makes it smaller. By convention a claim named `wrong-*` is meant to be false; `make prove` insists on it. Parameters can be ints, bytes, arrays, records, sums and databases. When the solver cannot decide, the verdict is `unknown`, never a pass ([`docs/design.md`](design.md), "Proofs").

## 8. A command-line program

A program is a function from a record of inputs to a record of outputs. The runtime fills the input fields it recognises by name (`args`, `stdin`, `env`, `files`...) and performs the outputs (`out`, `code`, file writes...). The function itself does no I/O, so a test calls it on a literal record:

```lisp
(rec hello.in (args (arr bytes)))
(rec hello.out (out bytes) (code int))
(def hello.main ((x hello.in)) hello.out
  (new hello.out (str "hello, " (get (. args x) 0 "world") "\n") 0))
(test hello-name (bytes.eq (. out (hello.main (new hello.in (arr-of "Ada")))) "hello, Ada\n"))
```

```bash
build/pure run lib/bytes.pure examples/tutorial.pure hello.main Ada   # hello, Ada
```

A program that reads files asks for them in one step and gets them in the next ([`docs/programs.md`](programs.md), [`examples/wc.pure`](../examples/wc.pure)). Web handlers work the same way, over request and response records ([`docs/web.md`](web.md)).

## 9. Tools while you write

- `build/pure fmt FILES` lays files out so indentation shows nesting. After any load error, Pure also points at a line whose indentation contradicts its parens, which is where a misplaced paren usually is.
- `build/pure watch FILES` reruns the affected tests and re-proves the affected claims on every save.
- `build/pure lsp` is a language server (go to definition, rename, diagnostics, tests on save); `editors/vscode/` is its client.
- `build/pure debug FILES --test NAME` replays a test showing every call, binding and branch.

See [`docs/tooling.md`](tooling.md).

## 10. Errors you will meet

| Message | What to do |
|---|---|
| `bget takes bytes: expected bytes, got int (s is a parameter written without a type ...)` | Annotate the parameter: `(s bytes)`. |
| `unknown variable coutn (did you mean count?)` | A typo, or a name used outside the form that binds it. |
| `call to undefined function sqare (did you mean square?)` | A typo, or the file that defines it is not loaded. |
| `call to undefined function concat: concatenate bytes with (str a b c) ...` | A name from another language; the hint gives Pure's. |
| `(if cond then else): if takes 3, given 2; every if has an else` | Add the else, or use `cond`. |
| `(let x value body): let binds one bare name, not a list` | `(let x 1 body)`, or `(lets a 1 b 2 body)`. |
| `argument 1 of == (primitives take ints; compare bytes with (bytes-same a b) or bytes.eq)` | `==` is for ints. |
| `case on S must have exactly one arm per variant; missing (v (x) ...)` | Add the arm shown. |
| `(new R ...) takes 3 values, one per field in order (a b c), given 2` | Give every field, or use `with`. |
| `(. f e): cannot tell which record e is from this definition` | Write `(. R f e)`. |
| `recursion through f` | Rewrite as a `for` or `while` loop. |
| `unclosed (`, `unexpected )`, `a form starts in column 0 inside the form opened at line N` | A paren is missing or extra; run `pure fmt` to see the nesting. |

## Where next

- [`docs/design.md`](design.md): the full language, its guarantees and its limits.
- [`lib/`](../lib/): the standard library, written in Pure, with tests and proofs.
- [`docs/programs.md`](programs.md), [`docs/web.md`](web.md), [`docs/db.md`](db.md), [`docs/frontend-wasm.md`](frontend-wasm.md): programs, the web framework, the database and front ends.
