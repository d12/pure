# Admin screens from tables

Status: built. `tools/admingen.py` reads `(table ...)` declarations and writes the admin for them; `framework/admin.pure`
is the part that does not depend on any table's shape; `examples/admin.pure` (tables in `examples/admin/tables.pure`,
generated code in `examples/admin/admin.gen.pure`) has the tests. This is the counterpart of ActiveAdmin's
index/show/edit resources (Crux gap 9 in `docs/crux-gaps.md`), built on the framework, not the core: the core knows
tables, nothing here is in `src/`.

```
python3 tools/admingen.py [--module adm] [--only T,U] [--action T.NAME=FN]... [--dashboard FN] FILES... > admin.gen.pure
```

`--action T.NAME=FN` adds a batch action to table `T` (`FN : ((d db) (r T)) T`, a function of the app's) and
`--dashboard FN` the app's figures to the first page (`FN : ((d db) (c admin.ctx)) (arr admin.stat)`); both are
below.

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
| (the base) | the dashboard: the app's figures, every table and its row count, the last 5 audit entries |
| `/T` | rows in key order, 50 a page (`?page=N`, the filter kept), the first 8 fields, each row linking to its page and with a box to tick for a batch action; a filter per index (`?IX=value`: a unique index finds one row, a non-unique one pages its range, `?IX=a,b` for an index over several int fields) and per leading key field of a composite key; a search box per `(search ...)` index |
| `/T/K` | one row (`K` is its key, `5` or `5,7`), every field; a reference links to the row it names; links to the rows of other tables that reference this one (`/C?NAME=id`); Edit, a button per batch action, Reveal per encrypted field, and Delete, each with a reason |
| `/T/batch`, `/T/K/reveal` | POST only: a batch action on the ticked rows; one encrypted field shown |
| `/T/K/edit`, `/T/new` | the form: an input per field (a textarea for multi-line or long text), key fields fixed when editing, a `none` checkbox for option fields; a new row of a single-key table starts at `T.next-id` |
| `/audit` | the audit log, newest first |

Values are shown as text, with bytes that are not text written `\xNN`. A field holding such bytes has no input on
the edit form, and a field the form does not carry keeps its stored value, so editing a row never rewrites a binary
field through a browser (change those with `pure query --write`). Browsers post a textarea's line ends as `\r\n`;
they come back as `\n`.

## Search

A table with `(search IX s... f...)` (`docs/search.md`) gets a box named `IX` beside its filters, and one more,
`IX.s`, for each scope field: `/climb?by-name=smich&by-name.gym=4`. The list is every match, best first (the tiers
of `T.IX.hits`: whole text, whole words, prefix, word start, anywhere), paged like any filter. The matches are found
once per page, then the page's rows read by id.

## Encrypted fields

A field in an `(encrypted ...)` clause (`docs/encryption.md`) is read decrypted, like every read, but the admin never
puts it on a page or in the log by default: lists, the row's page and the audit entries of creates and deletes show
`[encrypted]`; an update's entry says `text: changed (encrypted)`; the edit form's input for it starts empty (leave
it empty to keep the stored value, type to replace it; so the admin cannot set it to `""`).

To see one, the row's page has a Reveal button per encrypted field, which posts the field's name and a reason to
`/T/K/reveal` (a POST, so the app's CSRF check covers it and no link can show the value). The answer is the row's
page with that field shown, and its transaction holds an audit entry, `expr=(admin reveal note 1 text)` with the
reason and `change=text`: whoever showed a value, which one, when and why. Without a reason nothing is shown or
written; the response is `no-store` like every admin page.

The cell that holds an encrypted value carries its plaintext inside the handler (`admin.cell`'s `secret` is 1);
`admin.cell-text`, the only path from a cell to a page or an entry, gives the mask unless `secret` is 2, which only
`admin.reveal` sets.

## Batch actions

Each row of a list has a box; under the list are a reason, Delete selected, and a button per action
(`--action T.NAME=FN`). The form posts `do=NAME`, `k=KEY` per ticked row and `why` to `/T/batch`; the row's page has
the same buttons for its row alone. Per row, delete is `T.del` (its `has` rules apply) and an action is
`(FN d row)` saved with `T.save` (checks, unique indexes and references apply; a result with another key is
refused). Each changed row gets its own audit entry, `expr=(admin NAME T K)` with the fields that changed; a row the
action leaves as it was gets none.

A batch is all or nothing: the first row that fails stops it, nothing is written, and the answer names the row
(`row 2: rows of post still name it`). Refused before any row: no reason, an action the table does not have, no
rows, more than a page (50) of rows.

```
(def publish ((d db) (r post)) post (with post r (rank (make option<int> some 1))))   ; --action post.publish=publish
```

## Dashboard

The first page shows, above the tables and their row counts, the app's figures and below them the last five audit
entries. `--dashboard figures` names a function returning `(arr admin.stat)`, each `(panel label value link)`; A figure may be a chart instead: `(admin.chart-of panel label (chart.bars labels values w h color))` (or `chart.line`), an SVG document shown as an image under its label (`html.svg-img`: percent-encoded into a `data:` URL, so it can neither end the attribute nor run script).
consecutive figures with the same panel share a heading, and a figure with a link is one:

```
(def figures ((d db) (c admin.ctx)) (arr admin.stat)
  (arr 2 i (if (== i 0) (admin.stat-of "Content" "posts" (post.count d) (admin.url c "post" "")) (admin.stat-of "Content" "authors" (author.count d) ""))))
```

The figures are computed from the request's database value like everything else; a figure that is costly to compute
belongs in a `(rollup ...)` (`docs/tables.md`) or a `(cached ...)` function, read here.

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

`examples/admin.pure`: 45 tests of the generated handler (lists, filters, references both ways, show, forms, update,
create, delete, the refusals: no reason, a failed check, a held unique value, a bad number, an existing key, a
missing parent, a restricted delete; a composite key; option fields; the audit page; `T.valid` after admin writes; encrypted fields masked on the list, the page, the form and in entries, revealed
only by a POST with a reason, which is logged, and kept when the form leaves them empty; search, scoped search, paging
that keeps the filter; batch actions, batch deletes, a batch refused whole when one row fails, the refusals; the
dashboard) and 7 of `framework/admin.pure`. On Crux's 27 generated tables (`crux-app-pure/schema.pure`) the generator
writes 331 KB that loads, type-checks and renders the dashboard in 0.26 s (`pure test`, sandbox Xeon).

## Limits

- Charts on the dashboard are bar and line charts of the app's own series (`admin.chart-of` over `lib/chart.pure`), drawn on the server as SVG; there is no interactive charting.
- A search box lists every match of the query before paging (`T.IX.hits`); a query matching most of a large table
  costs a read per match.
- Filters cover indexes over int fields or one bytes field; indexes naming option fields are not offered.
- An encrypted field cannot be set to `""` from the edit form (empty keeps the stored value); `pure query --write`
  can.
- Masking is about what the admin shows: a staff member who can run `pure query` or holds the key file can still
  read the values.
- The list shows the first 8 fields; the row page shows all.
