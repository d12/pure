# Questions to a live database: `pure query`

For a question in SQL (joins, grouping, dates, JSON), use `pure sql` (`docs/sql.md`).

```
pure query FILES --db DIR [--at SEQ] [--changes] [--key NAME=FILE]... [EXPR...]
pure query FILES --db DIR --write EXPR [--commit --why TEXT] [--primary HOST:PORT [--db-key FILE] [--db-ca FILE] [--lock-s N]]
pure query FILES --db DIR --audit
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

With `--changes`, a form of type `db` prints what it would change instead of the value: `[+KEY VALUE ... -KEY ...]`, keys
and values in hex, in key order, `+` for a key added or given a new value and `-` for one removed (`[]` when nothing
changes). The cost follows the size of the change, not of the database. `tools/shadow.py` compares a handler's writes
with another program's this way.

## What it guarantees

- **Nothing changes.** The database is a value: a form can compute a new `db` (a `T.save`, a `T.del`), but nothing
  commits it (only `--write ... --commit`, below, does). The store is opened without its write lock, so `pure query` runs beside a running `pure serve` (or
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

## Audited writes: `--write`

An operation that changes production data (Rails' admin actions, `bin/prod-admin` operations) is an ordinary
definition of the program that takes the database and returns the database after the change, such as
`shop.rename` in `examples/query.pure`:

```
(def shop.rename ((d db) id (name bytes)) db
  (if (not (shop.customer.has d id)) d (let r (shop.customer.get d id)
    (case shop.customer.saved (shop.customer.save d (new shop.customer id name (. shop.customer orders r))) (ok (d2) d2) (taken (x) d)))))
```

`--write EXPR` evaluates an expression of type `db` on the current version and lists every key it changes (`+` added,
`-` removed, `~` changed, with the value sizes). That is all it does unless `--commit --why TEXT` is given too; then
the change commits as one durable transaction together with an audit entry, so a change cannot land without its
record:

```
$ pure query $FILES --db /tmp/shop --write '(shop.rename d 2 "Bea")'
query: 1 key would change at seq 2; nothing was committed (add --commit --why TEXT)
~ "c\x00\x80\x00\x00\x00\x00\x00\x00\x02" 19 -> 19 bytes
$ PURE_AUDIT_BY=nat pure query $FILES --db /tmp/shop --write '(shop.rename d 2 "Bea")' --commit --why "support ticket 12"
query: committed as 3 (1 key and the audit entry)
$ pure query $FILES --db /tmp/shop --audit
at=1797231303060302
by=nat
why=support ticket 12
base=2
keys=1
expr=(shop.rename d 2 "Bea")
```

- The audit entry's key is `"\0audit\0"` and the time in microseconds (8 bytes, big-endian), so entries sort by
  time and sit below every table prefix (which are printable). `by` is `PURE_AUDIT_BY`, else `USER`; `base` is the
  version the expression ran on. `--audit` prints them oldest first.
- The expression runs on the latest version while nothing else can commit, and the commit is that version plus its
  changes. Locally that means the store's write lock: a running `pure serve --db` or `pure db serve` holds it, and
  `--write` says so at once. Against a primary, `--primary HOST:PORT` does what `pure migrate --primary` does
  (`docs/db-server.md`): `DIR` is a local copy (made by a snapshot the first time, caught up from the log after),
  the primary's commit lock is held for at most `--lock-s` seconds (default 10) while the expression runs, and the
  commit carries the full read log, so if the lock expired and something else committed, nothing is written.
- The generated admin screens (`docs/admin.md`) write entries of the same format (`base=admin`), so `--audit`
  lists changes made through either.
- An expression that does not type as `db`, a trap or no change at all commits nothing. A dry run (no `--commit`)
  never writes, not even the audit entry.

Checked on the sandbox: the dry run, the refusal without `--why`, a commit and its audit entry on a local store; the
refusal beside a running `pure db serve` (20 ms, with the hint); and a dry run and a commit through `--primary`
against that server, both audit entries then listed from the primary's own directory.

## What was written since: `pure changes`

```
pure changes FILES --db DIR                          # changes: 0 keys, commit SEQ
pure changes FILES --db DIR --since SEQ --with FN [--key NAME=FILE]...
```

Hands a database's writes to another system. `FN` is `((d db) (key bytes)) bytes`; it is called once, in key order, for every
key that a commit after `SEQ` wrote or deleted, with `d` the newest commit, and what it answers goes to standard output. The
last line on standard error names that commit, which is the `SEQ` of the next run. A key that is gone is one `d` no longer
has. Since `FN` sees states and not steps, handing over the same commits twice is harmless.

- The keys come from the log's own records, so a run costs what was written, not what is stored. It reads beside a running
  `pure serve`, and syncs the file first, so nothing is handed on that a crash of this machine could take back.
- `--since 0` hands over every key.
- The log is whole from the older of the last two checkpoints. A `SEQ` before that, or one the database hasn't reached
  (restored from a backup), is refused with exit status 3: start again from 0.

`tools/pgmove.py back` carries a program's writes to a Postgres this way (`docs/import.md`, Going back).

## Limits

- Forms are read one per line; a multi-line form is found by counting parentheses outside strings and comments.
- A form is the body of a one-parameter definition, so it may use `let`, loops and every definition in the files, but
  not `(rec ...)`, `(table ...)` or other top-level forms.
- There is no output format but the printer's; a query that wants JSON or CSV builds the text with `lib/json.pure` or
  `lib/csv.pure` and returns the bytes.
- Against a replica (`pure db replica`), query the replica's directory: it is an ordinary store.
