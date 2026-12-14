# Admin screens from tables

Status: built. `tools/admingen.py` reads `(table ...)` declarations and writes the admin for them; `framework/admin.pure`
is the part that does not depend on any table's shape; `examples/admin.pure` (tables in `examples/admin/tables.pure`,
generated code in `examples/admin/admin.gen.pure`) has the tests. This is the counterpart of ActiveAdmin's
index/show/edit resources (Crux gap 9 in `docs/crux-gaps.md`), built on the framework, not the core: the core knows
tables, nothing here is in `src/`.

```
python3 tools/admingen.py [--module adm] [--only T,U] FILES... > admin.gen.pure
```

The output is ordinary Pure, checked in beside the tables and generated again whenever a table changes (the type
checker refuses a stale file: a field that is gone, a new field `new` lacks). Load it after the tables, with
`lib/text.pure`, `lib/list.pure` (for option fields), `framework/route.pure`, `framework/html.pure` and
`framework/admin.pure`.

## Mounting it

```
(def main ((d db) (x http.in)) http.dbout
  (let q (http.parse x) (let a (session.check q "s")              ; CSRF and the signed session: the app's job
    (case session.auth a (forbidden () ...) (anon () ...)
      (user (s) (http.send-tx (adm.handle d q (new admin.ctx (staff a) (csrf.token s (. http.request entropy q)) "/admin" (. http.request now q)))))))))
```

`admin.ctx` carries who is signed in as staff (`""` answers 403 on every admin page), the CSRF token its forms post
back, where the admin is mounted, and the request time. Who counts as staff, and how the token is checked, stay with
the app: `adm.handle` is a pure function from the database and the request to `http.tx`, the database after the
request and the response.

## Screens

| Path (under the base) | What |
|---|---|
| (the base) | every table and its row count |
| `/T` | rows in key order, 50 a page (`?page=N`), the first 8 fields, each row linking to its page; a filter per index (`?IX=value`: a unique index finds one row, a non-unique one pages its range, `?IX=a,b` for an index over several int fields) and per leading key field of a composite key |
| `/T/K` | one row (`K` is its key, `5` or `5,7`), every field; a reference links to the row it names; links to the rows of other tables that reference this one (`/C?NAME=id`); Edit, and Delete with a reason |
| `/T/K/edit`, `/T/new` | the form: an input per field (a textarea for multi-line or long text), key fields fixed when editing, a `none` checkbox for option fields; a new row of a single-key table starts at `T.next-id` |
| `/audit` | the audit log, newest first |

Values are shown as text, with bytes that are not text written `\xNN`. A field holding such bytes has no input on
the edit form, and a field the form does not carry keeps its stored value, so editing a row never rewrites a binary
field through a browser (change those with `pure query --write`). Browsers post a textarea's line ends as `\r\n`;
they come back as `\n`.

## Writes and the audit log

Every create, update and delete goes through the table's own `T.save` or `T.del`, so checks, unique indexes,
references and `has` rules apply as in the app: a failed check shows the edit form again with the check's name, a
held unique value names the index, a `restrict` delete says which table still names the row, and nothing is
written. A whole number field that does not parse is refused before saving.

A write must carry a reason (`why`), as `pure query --write --commit` must. The write and its audit entry are one
database value, so the handler's transaction commits both or neither. The entry uses the prefix and format of
`pure query`'s (`docs/query.md`), so `pure query --db DIR --audit` lists the two kinds together:

```
at=1700000000000000
by=nat
why=ticket 12
base=admin
expr=(admin update author 2)
change=name: bob -> bea
```

`at` is the request time in microseconds (the first free one, so two writes in the same millisecond keep both
entries), `change` lists the fields that changed (`old -> new`) or, for a create or a delete, the whole row. An
update that changes nothing writes nothing, not even an entry.

## Checked

`examples/admin.pure`: 25 tests of the generated handler (lists, filters, references both ways, show, forms, update,
create, delete, the refusals: no reason, a failed check, a held unique value, a bad number, an existing key, a
missing parent, a restricted delete; a composite key; option fields; the audit page; `T.valid` after admin writes)
and 7 of `framework/admin.pure`. On Crux's 27 generated tables (`apps/crux/schema.pure`) the generator writes 265 KB
that loads and type-checks in 0.18 s, and the index and a new-row form render.

## Limits

- No batch actions, no dashboards (those are ordinary pages), no search box (a `(search ...)` index could back one).
- Filters cover indexes over int fields or one bytes field; indexes naming option fields are not offered.
- Encrypted fields are shown and edited in plaintext (reads decrypt): keep such tables out with `--only`.
- The list shows the first 8 fields; the row page shows all.
