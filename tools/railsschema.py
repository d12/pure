#!/usr/bin/env python3
"""Typed tables and row loaders for a Rails app's Postgres data (docs/import.md).

Reads a Rails db/schema.rb (read-only) and writes:
  OUT.pure   one (table ...) per create_table, and a row function load.TABLE ((d db) (line bytes)) pg.row
             that reads one line of `COPY ... TO` text output and saves it with TABLE.save
             and dump.TABLE ((r TABLE)) bytes, its inverse (the row as a COPY line again; dump.all: every table)
  OUT.move.pure    what moving over needs beside it (docs/import.md): check.TABLE holds a line to the row that was
             loaded, cut.TABLE deletes a line's row, load.sequences and check.counts take the export's sequences and counts
             drop.TABLE and gap.TABLE delete what a catch-up says is changed or gone; back.row writes the row behind a
             key as Postgres is to have it (pgmove.py back)
  OUT.back.tsv     what each column of back.row's lines is
  OUT.types.tsv    what each field is in SQL, for pure sql --types (docs/sql.md): table, field, column, type, how NULL is held
  OUT.sh     the export (psql \\copy of each table's columns in the generated order) and the pure load command
  OUT.export.sql   the same export for one read-only snapshot, with sequences.copy, counts.copy and folds.txt

Mapping (the conventions are lib/pgcopy.pure's):
  bigint, integer        int   (pg.id for id and *_id: NULL is 0; otherwise pg.int: NULL is pg.none)
  boolean                int   0 or 1 (NULL is 0); nullable with no default: pg.nbool, NULL is pg.none (test with pg.yes)
  datetime, timestamp    int   milliseconds since the epoch, UTC (lib/time.pure instants); NULL is pg.none
  date                   int   day number; NULL is pg.none
  decimal with scale s   int   fixed point with s places (12.50 at scale 2 is 1250)
  everything else        bytes the text Postgres writes (string, text, json, jsonb, uuid, float, arrays as {a,b},
                               binary as its bytes); NULL is ""
  NAME_ciphertext        bytes NAME, decrypted from Lockbox at load (lib/lockbox.pure) and stored in an
                               (encrypted KEY ...) field: encrypted again under the runtime's key KEY
With --options, a nullable column (other than ids, booleans, Lockbox and clause-named ones) is an
option<int> or option<bytes> field instead (docs/tables.md, Optional fields): NULL is none, not a sentinel.
--opt TABLE.COLUMN does the same for one column (where NULL and "" mean different things to the app).

Indexes: a unique index over NOT NULL (or, with --options, optional) columns becomes (unique ...); any other index (partial,
nullable, more than the table allows as unique) becomes a non-unique (index ...); expression indexes are left out.
--rest writes instead what a run with the same --only, --drop and --drop-match leaves out: the other tables whole, and
for each table with dropped columns a table NAME_rest of its key and those columns (rows where any is set).  Load both
and nothing of the source is missing, though the app's own schema names only what it uses.
Tables without an id get a composite key from a unique index over NOT NULL integer columns, or are left out.
"""
import argparse, hashlib, os, re, sys

CLAUSE = {"key", "check", "unique", "index", "search", "rollup", "encrypted"}
# names the generated definitions use as their own parameters (src/table.c): a field may not shadow them
PARAMS = {"d", "r", "k", "v", "i", "p", "n", "s", "o", "e", "f", "g", "x", "w", "lo", "hi", "limit", "before", "after",
          "had", "doc", "pk", "at", "m", "c", "a", "b", "l", "t", "q", "kind", "len", "if", "let", "for", "while", "and", "or",
          "not", "new", "case", "make", "get", "arr", "bytes", "int", "db", "flat", "max", "min"}


def ident(col):
    n = col
    if n in CLAUSE or n in PARAMS:
        n = n + "_"
    if not re.fullmatch(r"[a-z_][a-z0-9_]*", n):
        n = re.sub(r"[^a-z0-9_]", "_", n.lower())
    return n


def parse(path):
    tables, cur = [], None
    for line in open(path, encoding="utf-8"):
        s = line.strip()
        m = re.match(r'create_table "([^"]+)"(.*) do \|t\|', s)
        if m:
            cur = {"name": m.group(1), "id": "id: false" not in m.group(2), "cols": [], "idx": []}
            tables.append(cur)
            continue
        if cur is None:
            continue
        if s == "end":
            cur = None
            continue
        m = re.match(r't\.index \[([^\]]*)\](.*)', s)
        if m:
            cols = re.findall(r'"([^"]+)"', m.group(1))
            rest = m.group(2)
            cur["idx"].append({"cols": cols, "unique": "unique: true" in rest, "partial": "where:" in rest,
                               "name": (re.search(r'name: "([^"]+)"', rest) or [None, ""])[1]})
            continue
        if s.startswith("t.index ") or s.startswith("t.check_constraint"):
            continue
        m = re.match(r't\.(\w+) "([^"]+)"(.*)', s)
        if m:
            ty, col, rest = m.groups()
            sc, lim = re.search(r"scale: (\d+)", rest), re.search(r"limit: (\d+)", rest)
            dm = re.search(r'default: ("(?:[^"\\]|\\.)*"|-?\d+|true|false|\[\])', rest)
            cur["cols"].append({"name": col, "type": ty, "null": "null: false" not in rest, "array": "array: true" in rest,
                                "braces": "default: {}" in rest, "scale": int(sc.group(1)) if sc else None, "default": dm.group(1) if dm else None, "limit": int(lim.group(1)) if lim else None})
    return tables


def kind(c):
    """(pure type, reader) for a column"""
    t, n = c["type"], c["name"]
    if c["array"]:
        return "bytes", "text"
    if t in ("bigint", "integer"):
        return "int", "id" if n == "id" or n.endswith("_id") else "int"
    if t == "boolean":  # nullable with no default: NULL stays apart from false (pg.nbool)
        return "int", "nbool" if c["null"] and c.get("default") is None else "bool"
    if t in ("datetime", "timestamp", "timestamptz"):
        return "int", "time"
    if t == "date":
        return "int", "date"
    if t == "decimal" and c["scale"] is not None:
        return "int", "fixed"
    if t == "binary":
        return "bytes", "bytea"
    return "bytes", "text"


def sqltype(f, c):
    """(type, flags) of a field for pure sql --types"""
    if f["lock"]:
        return "text", ""
    t, rd = c["type"], f["rd"]
    el = {"bigint": "int8", "integer": "int4", "boolean": "bool", "datetime": "timestamp", "timestamp": "timestamp", "timestamptz": "timestamp",
          "date": "date", "decimal": "numeric", "float": "float8", "json": "json", "jsonb": "jsonb", "uuid": "uuid", "binary": "bytea"}.get(t, "text")
    if t == "decimal" and rd == "fixed":
        el += f":{c['scale']}"
    flags = []
    if c["null"] and not f.get("opt") and rd != "bool":
        flags.append("zero" if rd == "id" else "null")
    if not c["null"] and (c["array"] or t in ("json", "jsonb")):  # "" is the default the app did not write out
        flags.append("brackets" if not c["array"] and c["default"] == "[]" else "braces")
    return el + ("[]" if c["array"] else ""), ",".join(flags)


def prefix(name, used):
    p = name if len(name) <= 32 else name[:25] + "~" + hashlib.sha256(name.encode()).hexdigest()[:6]
    if p in used:
        sys.exit(f"railsschema: two tables share the prefix {p}")
    used.add(p)
    return p


def rest(tables, a):
    """what gen leaves out under a's --only, --drop and --drop-match, as tables of their own"""
    out = []
    only = set(a.only.split(",")) if a.only else {t["name"] for t in tables}
    for t in tables:
        gone = {d.split(".", 1)[1] for d in a.drop if d.split(".", 1)[0] == t["name"]}
        if a.drop_match:
            gone |= {c["name"] for c in t["cols"] if re.search(a.drop_match, c["name"], re.I)}
        if t["name"] not in only:
            out.append(t)
        elif gone:
            if not t["id"]:
                sys.exit(f"railsschema: --rest: {t['name']} has no id to keep its dropped columns by")
            cols = [c for c in t["cols"] if c["name"] in gone]
            out.append(dict(t, name=t["name"] + "_rest", source=t["name"], cols=cols, idx=[],
                            where=" OR ".join(f'"{c["name"]}" IS NOT NULL' for c in cols)))
    a.only, a.drop, a.drop_match, a.clause = None, [], None, []
    return out


def nest(xs, last):
    """(if c0 v0 c1 v1 ... last)"""
    return "(if " + " ".join(f"{c} {v}" for c, v in xs) + f" {last})" if xs else last


def gen(tables, a):
    out, sh, used, skipped = [], [], set(), []
    mv, seqs, counts, folds = [f"; Generated by tools/railsschema.py from {a.schema}, for tools/pgmove.py: load after the tables."], [], [], []
    sfx = "-rest" if a.rest else ""
    out.append("; load: lib/bytes.pure " + ("lib/list.pure " if a.options or a.opt else "") + "lib/codec.pure lib/time.pure lib/table.pure lib/pgcopy.pure lib/lockbox.pure")
    out.append(f"; Generated by tools/railsschema.py from {a.schema}: do not edit by hand, regenerate.")
    pads = dict(x.split("=") for x in a.pad)
    loads, dumps, backs, bcols, types = [], [], [], [], []
    only = set(a.only.split(",")) if a.only else None
    for t in tables:
        T, src = t["name"], t.get("source", t["name"])
        if only and T not in only:
            continue
        gone = {d.split(".", 1)[1] for d in a.drop if d.split(".", 1)[0] == T}
        if a.drop_match:
            gone |= {c["name"] for c in t["cols"] if re.search(a.drop_match, c["name"], re.I)}
        if gone:
            t = dict(t, cols=[c for c in t["cols"] if c["name"] not in gone], idx=[ix for ix in t["idx"] if not gone & set(ix["cols"])])
        cols = t["cols"]
        if not t["id"]:
            key = None
            for ix in t["idx"]:
                cs = [next((c for c in cols if c["name"] == n), None) for n in ix["cols"]]
                if ix["unique"] and not ix["partial"] and all(c and not c["null"] and kind(c)[0] == "int" for c in cs) and len(cs) <= 5:
                    key = ix["cols"]
                    break
            if not key:
                skipped.append(f"{T} (no id and no unique index of NOT NULL integer columns to key it by)")
                continue
        else:
            key = ["id"]
            cols = [{"name": "id", "type": "bigint", "null": False, "array": False, "scale": None}] + cols
        fields, enc = [], []
        for c in cols:
            ty, rd = kind(c)
            nm = c["name"]
            lock = nm.endswith("_ciphertext") and c["type"] == "text"
            fname = ident(nm[: -len("_ciphertext")] if lock else nm)
            fields.append({"col": nm, "f": fname, "ty": ty, "rd": rd, "scale": c["scale"], "lock": lock, "null": c["null"], "default": c.get("default"), "braces": c.get("braces") and not c["null"]})
            if lock:
                enc.append(fname)
        if len(fields) > 96:
            skipped.append(f"{T} ({len(fields)} columns: tables hold at most 96)")
            continue
        fnames = {f["col"]: f for f in fields}
        extra = {}
        for c in a.clause:
            t2, _, cl = c.partition("=")
            extra.setdefault(t2, []).append(cl)
        keyf = [fnames[k]["f"] for k in key]
        # --options: nullable columns become option<int>/option<bytes>, except where a clause needs a plain field.  Indexes
        # take options (none sorts first; a unique index lets many rows hold none, as Postgres does with NULL)
        if a.options or a.opt:
            used_f = {w for x in extra.get(T, []) for w in re.findall(r"[\w.-]+", x)}
            for f in fields:
                if (a.options or f"{T}.{f['col']}" in a.opt) and f["null"] and not f["lock"] and f["rd"] not in ("id", "bool", "nbool") and f["f"] not in keyf and f["f"] not in used_f:
                    f["opt"] = "option<int>" if f["ty"] == "int" else "option<bytes>"
                    f["ty"] = f["opt"]
        idx, names = [], set()
        for ix in t["idx"]:
            fs = [fnames.get(n) for n in ix["cols"]]
            if not fs or any(f is None or f["lock"] for f in fs) or [f["f"] for f in fs] == keyf:
                continue
            uniq = ix["unique"] and not ix["partial"] and all(not f["null"] or f.get("opt") for f in fs) and len(fs) <= 4
            if not uniq and len(fs) + len(key) > 6 or len(fs) > 4:
                continue
            nm = "by-" + "-".join(f["f"] for f in fs)
            nm = nm[:40] + ("-" + hashlib.sha256(nm.encode()).hexdigest()[:6] if len(nm) > 40 else "")
            if nm in names or len(idx) == 16:
                continue
            names.add(nm)
            idx.append(f"({'unique' if uniq else 'index'} {nm} {' '.join(f['f'] for f in fs)})")
        p = prefix(T, used)
        out.append("")
        out.append(f"(table {T} \"{p}\" " + " ".join(f"({f['f']} {f['ty']})" for f in fields))
        out.append(f"  (key {' '.join(keyf)})" + "".join("\n  " + x for x in idx)
                   + (f"\n  (encrypted \"{a.key}\" {' '.join(enc)})" if enc else "")
                   + "".join("\n  " + x for x in extra.get(T, [])) + ")")
        # T.blank: a new row as Postgres would make it: column defaults, NULL where there is none (pg.none, "")
        def blank(f):
            dv = f["default"]
            if f.get("opt"):
                b = blank(dict(f, opt=None, ty="int" if f["opt"] == "option<int>" else "bytes", null=False))
                return f"(make {f['opt']} some {b})" if dv is not None else f"(make {f['opt']} none)"
            if f["ty"] == "bytes":
                if dv and dv.startswith('"') and not f["lock"]:
                    return '"' + dv[1:-1].replace('\\"', '\\"') + '"'
                if dv == "[]":
                    return '"{}"'
                return '""'
            if dv in ("true", "false"):
                return "1" if dv == "true" else "0"
            if dv and re.fullmatch(r"-?\d+", dv) and f["rd"] in ("int", "id"):
                return dv
            if f["rd"] == "nbool":
                return "(pg.none)"
            if f["rd"] == "bool" or f["rd"] == "id":
                return "0"
            return "(pg.none)" if f["null"] else "0"
        out.append(f"(def {T}.blank () {T} (new {T} " + " ".join(blank(f) for f in fields) + "))")
        # the row function: Lockbox columns are decrypted first; any that does not open refuses the line
        lets, closes, args = [], 0, []
        for i, f in enumerate(fields):
            if f["lock"]:
                pad = int(pads.get(f"{src}.{f['col'][:-len('_ciphertext')]}", "0"))
                lets.append(f"(case lockbox.value (lockbox.open \"{a.lockbox}\" \"{src}\" \"{f['col']}\" {pad} (pg.text l {i})) "
                            f"(bad () (make pg.row bad \"{T}.{f['col']} does not decrypt\")) (ok (x{i})")
                closes += 2
                args.append(f"x{i}")
            else:
                rd = f"(pg.fixed l {i} {f['scale']})" if f["rd"] == "fixed" else f"(pg.{f['rd']} l {i})"
                args.append(f"(if (pg.null l {i}) (make {f['opt']} none) (make {f['opt']} some {rd}))" if f.get("opt") else rd)
        sv = (f"(case {T}.saved ({T}.save d (new {T} {' '.join(args)})) (ok (d2) (make pg.row put d2)) "
              f"(taken (x) (make pg.row bad \"{T}: a unique index is taken\")))")
        out.append(f"(def load.{T} ((d db) (l bytes)) pg.row\n  " + (" ".join(lets) + "\n    " if lets else "") + sv + ")" * closes + ")")
        # check.T: (skip) when the row is what the line says, else (bad which column).  A column may differ only as its
        # reader folds it (pg.same-*); Lockbox columns are opened and compared with what the row decrypts to.
        ks = [next(i for i, f in enumerate(fields) if f["f"] == k) for k in keyf]
        ka = " ".join(f"(pg.int l {i})" for i in ks)
        bad = lambda c: f"(make pg.row bad \"{T}.{c} differs\")"
        named = lambda ts: f"(make pg.row bad (bytes.join (arr {len(ts)} i " + nest([(f"(== i {i})", f'(if {x} "{T}.{c} differs, " "")') for i, (x, c) in enumerate(ts)], '""') + ")))"  # every column that differs
        tests, lets, closes = [], [], 0
        cols = {c["name"]: c for c in t["cols"]}
        for i, f in enumerate(fields):
            v = f"(. {T} {f['f']} r)"
            ty, fl = sqltype(f, cols[f["col"]]) if f["col"] in cols else ("int8", "")
            types.append("\t".join([T, f["f"], f["col"][:-len("_ciphertext")] if f["lock"] else f["col"], ty, fl]))
            if f["lock"]:
                pad = int(pads.get(f"{src}.{f['col'][:-len('_ciphertext')]}", "0"))
                lets.append(f"(case lockbox.value (lockbox.open \"{a.lockbox}\" \"{src}\" \"{f['col']}\" {pad} (pg.text l {i})) "
                            f"(bad () {bad(f['col'])}) (ok (x{i})")
                closes += 2
                tests.append((f"(not (bytes.eq x{i} {v}))", f["col"]))
                continue
            w = {"id": v, "bool": f"(pg.w-bool {v})", "time": f"(pg.w-time {v})"}.get(f["rd"])
            if f.get("opt"):
                o = {"int": "(pg.w-int v)", "time": "(pg.w-time v)", "date": "(pg.w-date v)", "fixed": f"(pg.w-fixed v {f['scale']})", "bytea": "(pg.w-bytea v)"}.get(f["rd"], "(pg.w-text v)")
                sm = "pg.same-time" if f["rd"] == "time" else "pg.same"
                tests.append((f"(not ({sm} l {i} (case {f['opt']} {v} (none () (pg.nul)) (some (v) {o}))))", f["col"]))
            elif f.get("braces"):  # NOT NULL with the default {}: a row the program made may hold "" for it, and back writes {}
                tests.append((f"(not (or (pg.same-text l {i} {v}) (and (== (len {v}) 0) (pg.same l {i} \"{{}}\"))))", f["col"]))
            elif f["ty"] == "bytes":
                tests.append((f"(not (pg.same-{'bytea' if f['rd'] == 'bytea' else 'text'} l {i} {v}))", f["col"]))
            else:
                w = w or {"nbool": f"(pg.w-nbool {v})", "date": f"(pg.w-date {v})", "fixed": f"(pg.w-fixed {v} {f['scale']})"}.get(f["rd"], f"(pg.w-int {v})")
                sm = {"id": "pg.same-id", "bool": "pg.same-bool", "time": "pg.same-time"}.get(f["rd"], "pg.same")
                tests.append((f"(not ({sm} l {i} {w}))", f["col"]))
        mv.append(f"(def check.{T} ((d db) (l bytes)) pg.row\n  (if (!= (pg.cols l) {len(fields)}) (make pg.row bad \"{T}: not {len(fields)} columns\") (not ({T}.has d {ka})) (make pg.row bad \"{T}: no such row\")\n    (let r ({T}.get d {ka}) "
                   + " ".join(lets) + (f"(if {tests[0][0] if len(tests) == 1 else '(or ' + ' '.join(x for x, _ in tests) + ')'} {named(tests)} (make pg.row skip))" if tests else "(make pg.row skip)") + ")" * closes + ")))")
        mv.append(f"(def cut.{T} ((d db) (l bytes)) pg.row (if ({T}.has d {ka}) (make pg.row put ({T}.del d {ka})) (make pg.row bad \"{T}: no such row\")))")
        # drop.T: a line's row deleted if it is there; gap.T: every row between two keys (exclusive, \\N: no bound) deleted
        nk = len(ks)
        mv.append(f"(def drop.{T} ((d db) (l bytes)) pg.row (if ({T}.has d {ka}) (make pg.row put ({T}.del d {ka})) (make pg.row skip)))")
        lo, hi = (" ".join(f"(pg.int l {j + o})" for j in range(nk)) for o in (0, nk))
        off = len(p) + 1
        kk = " ".join(f"(table.at-key-int k {off + 8 * j})" for j in range(nk))
        mv.append(f"(def gap.{T} ((d db) (l bytes)) pg.row (let a (if (pg.null l 0) ({T}.rows) (bytes.concat ({T}.key {lo}) \"\\x00\")) (let b (if (pg.null l {nk}) \"{p}\\x01\" ({T}.key {hi}))\n"
                  f"  (let n (table.count-in d a b) (if (<= n 0) (make pg.row skip) (make pg.row put (for i 0 n e d (let k (table.nth-from e a 0) ({T}.del e {kk})))))))))")
        backs.append((p, T, f"(let r ({T}.get d {kk}) (if ({T}.has d {kk}) {{row}} {{gone}}))", nk, off))
        # dump.T: the row as a COPY text line again, the inverse of load.T up to what its readers fold together
        # (lib/pgcopy.pure); dump.T.all: every row in key order.  Encrypted columns are written NULL: never compared.
        def w(f, v):
            return {"id": f"(pg.w-id {v})", "int": f"(pg.w-int {v})", "bool": f"(pg.w-bool {v})", "nbool": f"(pg.w-nbool {v})", "time": f"(pg.w-time {v})",
                    "date": f"(pg.w-date {v})", "fixed": f"(pg.w-fixed {v} {f['scale']})", "bytea": f"(pg.w-bytea {v})"}.get(f["rd"], f"(pg.w-text {v})")
        cells, seals = [], {}
        for i, f in enumerate(fields):
            v = f"(. {T} {f['f']} r)"
            bcols.append("\t".join([T, src, f["col"], "lock" if f["lock"] else f["rd"], "opt" if f.get("opt") else "", str(keyf.index(f["f"])) if f["f"] in keyf else ""]))
            if f["lock"]:
                pad = int(pads.get(f"{src}.{f['col'][:-len('_ciphertext')]}", "0"))
                seals[i] = f"(if (== (len {v}) 0) (pg.nul) (lockbox.seal \"{a.lockbox}\" \"{src}\" \"{f['col']}\" {pad} {v}))"
                cells.append("(pg.nul)")
            elif f.get("opt"):
                cells.append(f"(case {f['opt']} {v} (none () (pg.nul)) (some (v) {w(f, 'v')}))")
            else:
                cells.append(w(f, v))
        body = cells[-1]
        for i in range(len(cells) - 2, -1, -1):
            body = f"(if (== i {i}) {cells[i]} {body})"
        out.append(f"(def dump.{T} ((r {T})) bytes (bytes.join (arr {len(cells)} i (bytes.concat {body} (if (== i {len(cells) - 1}) \"\" \"\\t\")))))")
        if seals:  # with its Lockbox columns sealed for the Rails app
            body = seals.get(len(cells) - 1, cells[-1])
            for i in range(len(cells) - 2, -1, -1):
                body = f"(if (== i {i}) {seals.get(i, cells[i])} {body})"
            mv.append(f"(def back.{T} ((r {T})) bytes (bytes.join (arr {len(cells)} i (bytes.concat {body} (if (== i {len(cells) - 1}) \"\" \"\\t\")))))")
        gone = f"(bytes.join (arr {nk} j (bytes.concat (bytes.format-int (table.at-key-int k (+ {off} (* 8 j)))) (if (== j {nk - 1}) \"\" \"\\t\"))))"
        x = backs.pop()
        backs.append((p, T, x[2].replace("{row}", f"(bytes.cat3 \"{T}\\t+\\t\" ({'back' if seals else 'dump'}.{T} r) \"\\n\")").replace("{gone}", f"(bytes.cat3 \"{T}\\t-\\t\" {gone} \"\\n\")"), off + 8 * nk, bool(t["id"])))
        out.append(f"(def dump.{T}.all ((d db)) bytes (flat ({T}.count d) i (bytes.concat (dump.{T} ({T}.nth d i)) \"\\n\")))")
        dumps.append(T)
        sel = ", ".join('"' + f["col"] + '"' for f in fields)
        where = " WHERE " + t["where"] if t.get("where") else ""
        counts.append(f"SELECT '{T}', count(*) FROM \"{src}\"{where}")
        if t["id"]:
            seqs.append((T, f"SELECT '{T}', pg_sequence_last_value(pg_get_serial_sequence('\"{src}\"', 'id')::regclass)"))
        for f in fields:  # what a reader folds, counted at the source: NULL beside "" (or 0, or false), and time below a millisecond
            q = f'"{f["col"]}"'
            if f["lock"] or f["f"] in keyf:
                continue
            both = {"text": f"{q}::text = ''", "bytea": f"length({q}) = 0", "id": f"{q} = 0", "bool": f"{q} = false"}.get(f["rd"])
            if f["rd"] == "time":
                folds.append((src, where, f["col"], "microseconds", f"date_trunc('milliseconds', {q}) <> {q}", "true"))
            elif both and f["null"] and not f.get("opt"):
                folds.append((src, where, f["col"], "null-and-" + {"id": "zero", "bool": "false"}.get(f["rd"], "empty"), f"{q} IS NULL", both))
        sh.append(f"\\copy (SELECT {sel} FROM \"{src}\"{where} ORDER BY {', '.join(chr(34) + k + chr(34) for k in key)}) TO '{T}.copy'")
        loads.append(f"--rows load.{T}={T}.copy")
    # load.sequences: a line "T<tab>last value" of its sequence, so an id Postgres gave out and lost is not given again;
    # check.counts: a line "T<tab>rows": the table holds as many rows, and none above its sequence
    name = lambda T: f'(bytes.eq (pg.raw l 0) "{T}")'
    seqput = lambda T: (f"(let n (pg.int l 1) (if (>= n ({T}.next-id d)) (make pg.row put (db-put d ({T}.seq-key) (table.be64 n))) (make pg.row skip)))")
    mv.append(f"(def load.sequences{sfx} ((d db) (l bytes)) pg.row " + nest([(name(T), seqput(T)) for T, _ in seqs], '(make pg.row bad "no such table")') + ")")
    mv.append(f"(def check.sequences{sfx} ((d db) (l bytes)) pg.row " + nest([(name(T), f"(pg.held (or (pg.null l 1) (> ({T}.next-id d) (pg.int l 1))) \"{T}: an id its sequence gave out is free\")") for T, _ in seqs], '(make pg.row bad "no such table")') + ")")
    mv.append(f"(def check.counts{sfx} ((d db) (l bytes)) pg.row " + nest([(name(T), f"(pg.held (== ({T}.count d) (pg.int l 1)) \"{T}: another number of rows\")") for T in dumps], '(make pg.row bad "no such table")') + ")")
    # back.row: the row behind a changed key as a line "T + columns", "T - key" when it is gone, or "T # last id given out";
    # "" for the keys that hold no row (indexes, rollups, the app's own).  A key starts with its table's prefix, printable, then
    # a byte below 32: found by halving the sorted prefixes
    for p, T, x, n, _ in backs:
        mv.append(f"(def back.key.{T} ((d db) (k bytes)) bytes (if (!= (len k) {n}) \"\" {x}))")
    def half(xs):
        if len(xs) == 1:
            p, T, _, _, sq = xs[0]
            s2 = f'(and (== tag 2) (== (bget k {len(p) + 1} 0) 115)) (bytes.cat3 "{T}\\t#\\t" (bytes.format-int (- ({T}.next-id d) 1)) "\\n") ' if sq else ""
            return f'(if (not (bytes.eq p "{p}")) "" (== tag 0) (back.key.{T} d k) {s2}"")'
        m = len(xs) // 2
        return f'(if (< (bytes.compare p "{xs[m][0]}") 0)\n  {half(xs[:m])}\n  {half(xs[m:])})'
    if not a.rest:
        mv.append("(def back.at ((k bytes)) (while i 0 (len k) at -1 (< at 0) (if (< (bget k i 0) 32) i at)))")
    mv.append(f"(def back.row{sfx} ((d db) (k bytes)) bytes (let n (back.at k) (if (< n 0) \"\" (let p (bytes.slice k 0 n) (let tag (bget k n 0)\n  " + (half(sorted(backs)) if backs else '""') + ")))))")
    # dump.all: every table, each after a line "== T" (tools/replay.py reads it)
    out.append("")
    out.append(f"(def dump.all{sfx} ((d db)) bytes (bytes.join (arr " + str(len(dumps)) + " i " + "".join(
        f"(if (== i {i}) (bytes.concat \"== {T}\\n\" (dump.{T}.all d)) " for i, T in enumerate(dumps[:-1]))
        + (f"(bytes.concat \"== {dumps[-1]}\\n\" (dump.{dumps[-1]}.all d))" if dumps else '""') + ")" * (len(dumps) - 1) + ")))")
    # one snapshot: every table, its count and its sequence as of the same moment, read-only
    x = ["-- Generated by tools/railsschema.py: psql -v ON_ERROR_STOP=1 -f THIS, in an empty directory (docs/import.md, Moving over)",
         "BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;",
         "SET LOCAL DateStyle TO ISO; SET LOCAL TimeZone TO 'UTC'; SET LOCAL bytea_output TO hex; SET LOCAL extra_float_digits TO 1;"] + sh
    x.append(f"\\copy ({' UNION ALL '.join(counts)}) TO 'counts{sfx}.copy'")
    x.append(f"\\copy ({' UNION ALL '.join(q for _, q in seqs)}) TO 'sequences{sfx}.copy'")
    # every column that loses a distinction its rows really hold: TABLE COLUMN what, rows on each side
    by = {}
    for src, where, col, what, l, r2 in folds:
        by.setdefault((src, where), []).append((col, what, l, r2))
    q = []
    for (src, where), cs in by.items():
        agg = ", ".join(f"count(*) FILTER (WHERE {l}) a{i}, count(*) FILTER (WHERE {r2}) b{i}" for i, (_, _, l, r2) in enumerate(cs))
        vals = ", ".join(f"('{c}', '{w}', a{i}, b{i})" for i, (c, w, _, _) in enumerate(cs))
        q.append(f"SELECT '{src}' t, v.* FROM (SELECT {agg} FROM \"{src}\"{where}) s, LATERAL (VALUES {vals}) v(c, what, a, b) WHERE a > 0 AND b > 0")
    if q:
        x.append(f"\\copy ({' UNION ALL '.join(q)}) TO 'folds{sfx}.txt'")
    x.append("COMMIT;")
    return "\n".join(out) + "\n", sh, loads, skipped, "\n".join(x) + "\n", "\n".join(mv) + "\n", "\n".join(bcols) + "\n", "\n".join(types) + "\n"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("schema", help="the Rails app's db/schema.rb")
    ap.add_argument("-o", "--out", required=True, help="OUT: writes OUT.pure and OUT.sh")
    ap.add_argument("--key", default="fields", help="the runtime key encrypted fields go under (--key NAME=FILE)")
    ap.add_argument("--lockbox", default="lockbox", help="the key name holding LOCKBOX_MASTER_KEY at load")
    ap.add_argument("--pad", action="append", default=[], help="TABLE.ATTRIBUTE=SIZE for a Lockbox attribute with padding")
    ap.add_argument("--only", help="comma-separated tables")
    ap.add_argument("--options", action="store_true", help="nullable columns as option<int>/option<bytes> fields (load lib/list.pure)")
    ap.add_argument("--opt", action="append", default=[], help="TABLE.COLUMN: this nullable column only, as with --options")
    ap.add_argument("--drop-match", help="REGEX: leave out every column whose name matches (case ignored), with the indexes over it")
    ap.add_argument("--drop", action="append", default=[], help="TABLE.COLUMN to leave out, with the indexes over it")
    ap.add_argument("--clause", action="append", default=[], help="TABLE=(CLAUSE): add an app's clause to a table, e.g. 'gyms=(search by-name name location)'")
    ap.add_argument("--rest", action="store_true", help="write what the same --only, --drop and --drop-match leave out, instead")
    a = ap.parse_args()
    tables = parse(a.schema)
    pure, sh, loads, skipped, export, move, back, types = gen(rest(tables, a) if a.rest else tables, a)
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    open(a.out + ".pure", "w").write(pure)
    open(a.out + ".export.sql", "w").write(export)
    open(a.out + ".move.pure", "w").write(move)
    open(a.out + ".back.tsv", "w").write(back)
    open(a.out + ".types.tsv", "w").write(types)
    base = a.out.rsplit("/", 1)[-1]
    with open(a.out + ".sh", "w") as f:
        f.write("#!/bin/sh\n# Generated by tools/railsschema.py.  Export with DATABASE_URL set (a replica or a stopped app),\n"
                "# then load into a new database directory (PURE_DB; PURE_HOME: the Pure checkout).  Each table's line of output\n"
                "# names its input's sha256.\nset -e\n")
        f.write("psql \"$DATABASE_URL\" -v ON_ERROR_STOP=1 <<'SQL'\nSET DateStyle TO ISO; SET TimeZone TO 'UTC'; SET bytea_output TO hex; SET extra_float_digits TO 1;\n")
        f.write("\n".join(sh) + "\nSQL\n")
        libs = " ".join(f'"$PURE_HOME"/lib/{x}.pure' for x in ("bytes",) + (("list",) if a.options or a.opt else ()) + ("codec", "time", "table", "pgcopy", "lockbox"))
        f.write(f"pure load {libs} {base}.pure \\\n"
                f"  --db \"$PURE_DB\" --key {a.lockbox}=\"$LOCKBOX_KEY_FILE\" --key {a.key}=\"$FIELDS_KEY_FILE\" \\\n  " + " \\\n  ".join(loads) + "\n")
    for s in skipped:
        print("railsschema: left out", s, file=sys.stderr)
    print(f"railsschema: {len(sh)} tables to {a.out}.pure and {a.out}.sh", file=sys.stderr)


if __name__ == "__main__":
    main()
