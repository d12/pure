# SQL over a live database: `pure sql`

```
pure sql FILES --db DIR [--types FILE] [--hide FILE] [--json] [--limit N] [--timeout-ms N] [--mem-mb N] [--at SEQ] SQL|-
```

One `SELECT` in PostgreSQL's dialect over the tables the files declare, read-only, beside a running `pure serve`. It exists
for the question nobody wrote a function for: an agent writes the SQL it already knows, and gets it right the first time.
`pure query` (`docs/query.md`) stays the tool for calling the program's own functions, and for audited writes.

```
$ pure sql app.pure --db /data/db --types app.types.tsv \
    "select g.name, count(*) n from gyms g join climbs c on c.gym_id = g.id where g.created_at > now() - interval '30 days' group by g.id, g.name order by n desc limit 3"
name	n
...
```

- **Nothing can write.** There is no statement that writes; the store is opened read-only (a user with no write permission
  on `DIR` can run it) at one commit, and holds no lock the service waits for.
- **It cannot slow the service down for long.** Its own process, so a crash or a full memory is its own. Limits: rows
  answered (`--limit`, 200; the answer says when more exist), time (`--timeout-ms`, 15 s), working memory (`--mem-mb`, 512; the
  log since the last checkpoint is read into memory besides), 5 MB of answer. Run it under `nice` and a cgroup where the service matters.
- **Hidden columns.** `--hide FILE` names a `TABLE` or `TABLE.COLUMN` a line. Naming one in a query is an error that says why, `*` leaves
  it out with a note, a whole row as JSON leaves it out, and a line that matches nothing refuses to start, so a rename cannot uncover a
  column. Fields under `(encrypted ...)` are always hidden: the command takes no keys.
- **Errors come before rows.** Names, types and casts are checked first. An unknown column lists the table's columns, an unknown table
  the ones with a similar name.

## Types

Without `--types` an `int` field is `bigint`, `bytes` is `text`, and an `option`'s none is NULL. `--types FILE` says what the fields mean,
a line each: table, field, SQL name, type, flags, tab separated. Types: `int4 int8 bool timestamp date numeric:SCALE numeric float8 text
json jsonb uuid bytea`, and `TYPE[]`. Flags: `null` (the lowest int, or `""`, is NULL), `zero` (0 is), `braces` and `brackets` (`""` is `{}`
or `[]`). `tools/railsschema.py` writes it as `OUT.types.tsv`, in the conventions of `lib/pgcopy.pure`: a timestamp is milliseconds.

What the storage folds, SQL sees folded: in a `null` text column `""` reads as NULL, so `= ''` finds nothing (a note says so), and an id of 0 is NULL.

## What there is

- `SELECT [DISTINCT [ON]]`, `WITH`, `VALUES`, `UNION`/`INTERSECT`/`EXCEPT [ALL]`; inner, left, right, full, cross and lateral joins, `USING`;
  subqueries anywhere, correlated or not; `GROUP BY` (positions, aliases, a key's other columns), `HAVING`, `FILTER`, `ORDER BY ... NULLS`, `LIMIT`/`OFFSET`/`FETCH`.
- Aggregates: `count sum avg min max string_agg array_agg json(b)_agg json(b)_object_agg bool_and bool_or stddev* var* percentile_cont percentile_disc mode`, with
  `DISTINCT` and `ORDER BY`. Windows: every ranking and offset function, and aggregates over `ROWS` frames and the default one.
- About 130 functions: text, regular expressions, dates and time zones, `to_char`, jsonb operators and functions, arrays, maths, `similarity`, `unaccent`.
  Set-returning: `generate_series unnest jsonb_array_elements(_text) jsonb_object_keys jsonb_each(_text) regexp_split_to_table string_to_table regexp_matches`.
- `information_schema.tables`, `information_schema.columns`, `pg_tables`, `pg_indexes`, `pg_stat_user_tables` (exact row counts).
- `EXPLAIN SELECT ...` runs the query and says how each table was read and how many rows were looked at.

Not there, each a clear error: `WITH RECURSIVE`, `NATURAL JOIN`, `ROLLUP`/`CUBE`, `RANGE` with an offset, joins in parentheses, `SIMILAR TO`, array slices, arrays of
arrays. Differences: text sorts and compares by bytes (collation `C`), a whole row (`select t from t`) is JSON, not a composite; numerics hold 38 digits;
variance over integers is computed in double precision (15 digits).

## Output

Tab-separated with a header, values as Postgres writes them, NULL as `\N`; the row count and notes go to standard error. `--json`: `{"columns", "rows",
"row_count", "truncated", "duration_ms", "notes"}`, timestamps as `2026-01-31T10:00:00.000Z`, numerics as numbers. An error is exit 1, with `--json` `{"error"}`.

## How it runs

`src/sqlval.c` (values), `src/sqlfn.c` (functions), `src/sql.c` (parser, binder, planner, executor). Rows are read in place from the mapped file.
There are no statistics to keep: the B-tree counts its subtrees, so the exact size of an index range costs two walks (`count(*)` over one is just that).
The planner starts from the smallest exact range and joins along indexes; a join step that has read a quarter of a table's rows through its index switches to a hash table of
all of it while the query runs, so a wrong guess costs little. A program that asks for a table another release has laid out differently is refused.

`python3 tests/sql.py postgresql://...` puts the same generated rows into Postgres 16 and Pure and runs 138 queries on both, which must agree, and 32 that must be refused.
Measured in the sandbox (4 shared Xeon vCPUs), 1 million rows in the largest table and 16 typical questions: 0.6 to 1.5 s each, of which 0.6 s was replaying a log
no server had checkpointed; Postgres with a warm cache took 0.04 to 3.8 s on the same questions. Loading 197 table declarations takes 0.4 s.
