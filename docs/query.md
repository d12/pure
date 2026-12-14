# Questions to a live database: `pure query`

```
pure query FILES --db DIR [--at SEQ] [--key NAME=FILE]... [EXPR...]
```

Asks a database a new question without writing, deploying or restarting anything: the program's own files are loaded
(so every table's generated lookups, pages, counts and rollups are there to call), the store at `DIR` is opened
read-only, and each `EXPR` is evaluated with `d` bound to the database as a `db` value. The result is printed by its
type: ints, floats, strings (quoted, non-printable bytes as `\xNN`), arrays, records (`(T field=value ...)`), sum
variants and `db` values.

```
$ pure query lib/bytes.pure lib/table.pure lib/time.pure lib/pgcopy.pure examples/query.pure --db /tmp/shop \
    '(shop.customer.count d)' '(shop.customer.get d 2)' '(shop.busy d 3)'
query: /tmp/shop at seq 3
3
(shop.customer id=2 name="Bob" orders=0)
["Ada" "Cy"]
```

Without `EXPR`, standard input is a console: one form per line, a form may continue over lines until its parentheses
close, `;` starts a comment, and a `(def ...)` adds a helper that later forms can call:

```
(def big ((d db)) (arr bytes) (shop.busy d 10))
(big d)
(len (big d))
```

## What it guarantees

- **Nothing changes.** The database is a value: a form can compute a new `db` (a `T.save`, a `T.del`), but nothing
  commits it. The store is opened without its write lock, so `pure query` runs beside a running `pure serve` (or
  `pure db serve`), holding the shared `readers` lock that backups hold: the server does not punch holes in the file
  while it reads.
- **One snapshot.** Every form of one run sees the same committed state, the latest when it started (the first line
  on standard error names its sequence number). `--at SEQ` opens the state as it was after commit `SEQ` instead, as
  far back as the file still holds whole checkpoints.
- **The program's own code.** Each form is type checked like a definition (`d` is the only parameter) and compiled in
  production mode with the rest of the program, so a query runs at the same speed as a handler: the one-form run on
  the example above takes 21 ms of process time, most of it loading and compiling the files, and 200 forms from
  standard input take 0.26 s (sandbox Xeon).
- **A bad form costs only itself.** Every form runs first in a forked child: a type error, an undefined function, a
  trap (an out-of-range arena, a hostile input) prints why on standard error and the next form runs. A `(def ...)` is
  added for later forms only after its child accepted it. The exit status is 1 if any form failed.
- **Keys stay where they are.** Encrypted fields need the same `--key NAME=FILE` as `pure serve`; without it,
  `decrypt` answers as under test keys.

## Limits

- Forms are read one per line; a multi-line form is found by counting parentheses outside strings and comments.
- A form is the body of a one-parameter definition, so it may use `let`, loops and every definition in the files, but
  not `(rec ...)`, `(table ...)` or other top-level forms.
- There is no output format but the printer's; a query that wants JSON or CSV builds the text with `lib/json.pure` or
  `lib/csv.pure` and returns the bytes.
- Against a replica (`pure db replica`), query the replica's directory: it is an ordinary store.
