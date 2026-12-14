# Developer tooling

Pure's users are agents first, so the tools are built for two readers: an editor (through the language server)
and an agent reading terminal output. Everything here is in the `pure` binary; nothing needs installing.

## `pure fmt`: one layout, nesting you can see

```
pure fmt FILES...          # rewrite in place (prints each file it changed)
pure fmt --check FILES...  # exit 1 and name the files that are not formatted
pure fmt -                 # stdin to stdout (what editors call)
pure fmt --parens FILES... # only report lines whose indentation contradicts the parens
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
