#!/usr/bin/env python3
"""Typed tables and row loaders for a Rails app's Postgres data (docs/import.md).

Reads a Rails db/schema.rb (read-only) and writes:
  OUT.pure   one (table ...) per create_table, and a row function load.TABLE ((d db) (line bytes)) pg.row
             that reads one line of `COPY ... TO` text output and saves it with TABLE.save
             and dump.TABLE ((r TABLE)) bytes, its inverse (the row as a COPY line again; dump.all: every table)
  OUT.sh     the export (psql \\copy of each table's columns in the generated order) and the pure load command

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
            sc = re.search(r"scale: (\d+)", rest)
            dm = re.search(r'default: ("(?:[^"\\]|\\.)*"|-?\d+|true|false|\[\])', rest)
            cur["cols"].append({"name": col, "type": ty, "null": "null: false" not in rest, "array": "array: true" in rest,
                                "scale": int(sc.group(1)) if sc else None, "default": dm.group(1) if dm else None})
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


def prefix(name, used):
    p = name if len(name) <= 32 else name[:25] + "~" + hashlib.sha256(name.encode()).hexdigest()[:6]
    if p in used:
        sys.exit(f"railsschema: two tables share the prefix {p}")
    used.add(p)
    return p


def gen(tables, a):
    out, sh, used, skipped = [], [], set(), []
    out.append("; load: lib/bytes.pure " + ("lib/list.pure " if a.options or a.opt else "") + "lib/codec.pure lib/time.pure lib/table.pure lib/pgcopy.pure lib/lockbox.pure")
    out.append(f"; Generated by tools/railsschema.py from {a.schema}: do not edit by hand, regenerate.")
    pads = dict(x.split("=") for x in a.pad)
    loads, dumps = [], []
    only = set(a.only.split(",")) if a.only else None
    for t in tables:
        T = t["name"]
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
            fields.append({"col": nm, "f": fname, "ty": ty, "rd": rd, "scale": c["scale"], "lock": lock, "null": c["null"], "default": c.get("default")})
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
                pad = int(pads.get(f"{T}.{f['col'][:-len('_ciphertext')]}", "0"))
                lets.append(f"(case lockbox.value (lockbox.open \"{a.lockbox}\" \"{T}\" \"{f['col']}\" {pad} (pg.text l {i})) "
                            f"(bad () (make pg.row bad \"{T}.{f['col']} does not decrypt\")) (ok (x{i})")
                closes += 2
                args.append(f"x{i}")
            else:
                rd = f"(pg.fixed l {i} {f['scale']})" if f["rd"] == "fixed" else f"(pg.{f['rd']} l {i})"
                args.append(f"(if (pg.null l {i}) (make {f['opt']} none) (make {f['opt']} some {rd}))" if f.get("opt") else rd)
        sv = (f"(case {T}.saved ({T}.save d (new {T} {' '.join(args)})) (ok (d2) (make pg.row put d2)) "
              f"(taken (x) (make pg.row bad \"{T}: a unique index is taken\")))")
        out.append(f"(def load.{T} ((d db) (l bytes)) pg.row\n  " + (" ".join(lets) + "\n    " if lets else "") + sv + ")" * closes + ")")
        # dump.T: the row as a COPY text line again, the inverse of load.T up to what its readers fold together
        # (lib/pgcopy.pure); dump.T.all: every row in key order.  Encrypted columns are written NULL: never compared.
        def w(f, v):
            return {"id": f"(pg.w-id {v})", "int": f"(pg.w-int {v})", "bool": f"(pg.w-bool {v})", "nbool": f"(pg.w-nbool {v})", "time": f"(pg.w-time {v})",
                    "date": f"(pg.w-date {v})", "fixed": f"(pg.w-fixed {v} {f['scale']})", "bytea": f"(pg.w-bytea {v})"}.get(f["rd"], f"(pg.w-text {v})")
        cells = []
        for f in fields:
            v = f"(. {T} {f['f']} r)"
            if f["lock"]:
                cells.append("(pg.nul)")
            elif f.get("opt"):
                cells.append(f"(case {f['opt']} {v} (none () (pg.nul)) (some (v) {w(f, 'v')}))")
            else:
                cells.append(w(f, v))
        body = cells[-1]
        for i in range(len(cells) - 2, -1, -1):
            body = f"(if (== i {i}) {cells[i]} {body})"
        out.append(f"(def dump.{T} ((r {T})) bytes (bytes.join (arr {len(cells)} i (bytes.concat {body} (if (== i {len(cells) - 1}) \"\" \"\\t\")))))")
        out.append(f"(def dump.{T}.all ((d db)) bytes (flat ({T}.count d) i (bytes.concat (dump.{T} ({T}.nth d i)) \"\\n\")))")
        dumps.append(T)
        sel = ", ".join('"' + f["col"] + '"' for f in fields)
        sh.append(f"\\copy (SELECT {sel} FROM \"{T}\" ORDER BY {', '.join(chr(34) + k + chr(34) for k in key)}) TO '{T}.copy'")
        loads.append(f"--rows load.{T}={T}.copy")
    # dump.all: every table, each after a line "== T" (tools/replay.py reads it)
    out.append("")
    out.append("(def dump.all ((d db)) bytes (bytes.join (arr " + str(len(dumps)) + " i " + "".join(
        f"(if (== i {i}) (bytes.concat \"== {T}\\n\" (dump.{T}.all d)) " for i, T in enumerate(dumps[:-1]))
        + (f"(bytes.concat \"== {dumps[-1]}\\n\" (dump.{dumps[-1]}.all d))" if dumps else '""') + ")" * (len(dumps) - 1) + ")))")
    return "\n".join(out) + "\n", sh, loads, skipped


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
    a = ap.parse_args()
    pure, sh, loads, skipped = gen(parse(a.schema), a)
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    open(a.out + ".pure", "w").write(pure)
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
