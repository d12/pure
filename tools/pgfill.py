#!/usr/bin/env python3
"""Fills a scratch Postgres database made from a Rails db/schema.rb with generated rows, to rehearse an import at size
(docs/import.md, Moving over).  Writes SQL; no value comes from anywhere but this file.

  python3 tools/pgfill.py SCHEMA.rb [--rows N] [--size TABLE=N]... [--set TABLE.COLUMN=SQL]... | psql -v ON_ERROR_STOP=1 SCRATCH

Every table gets N rows (default 200), each a function of its number n.  The values are the ones exports get wrong: NULL
beside "", tabs, newlines, backslashes, a literal \\N, other scripts, false beside NULL, microseconds, dates before 1970, negative
and long decimals, the largest integers, an id column holding 0, quoted array elements, binary bytes.  A column of each unique index holds n, so none clashes, and the ids
have gaps, with the sequence past the last (rows deleted since).  Foreign keys are not enforced while filling.
--set gives a column's own SQL, over n (a check constraint's columns, or a realistic size).  Refuses to touch a table with rows.
"""
import argparse, os, re, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import railsschema

TEXT = ["E'tab\\there ' || n", "E'back\\\\slash \\\\N ' || n", "E'two\\nlines\\r\\n' || n", "'Ünïcode 岩場 🧗 ' || n", "'\\N'", "'{\"a\":\"\\\\\"}' || n", "' ' || n || ' '", "repeat('long ', 300) || n"]


def value(c, unique):
    t, n = c["type"], c["name"]
    if n.endswith("_ciphertext"):
        return "NULL" if c["null"] else "'!'"
    if unique:
        return {"datetime": "timestamp '2024-01-01' + n * interval '1 second'", "date": "date '1900-01-01' + n::int", "uuid": "md5(n::text)::uuid"}.get(
            t, "n" if t in ("bigint", "integer", "decimal", "float") else f"'{n[:12]}-' || n")
    if c["array"]:
        e = ("ARRAY[n, -n, 0]::bigint[]" if t in ("bigint", "integer") else "ARRAY['plain', 'with, comma', 'quo\"te', E'back\\\\slash', '', 'NULL', 'n' || n]")
        v = f"CASE n % 3 WHEN 0 THEN '{{}}' ELSE {e} END"
    elif t in ("bigint", "integer"):
        top = {1: 127, 2: 32767}.get(c.get("limit") or 0) or 2 ** (63 if t == "bigint" else 31) - 1
        v = "CASE n % 13 WHEN 5 THEN 0 ELSE (n * 7919) % 30011 + 1 END" if n.endswith("_id") else f"CASE n % 5 WHEN 0 THEN 0 WHEN 1 THEN {'-(n % 100)' if top < 128 else '-(n % 30000)'} WHEN 2 THEN {top} ELSE n % 100 END"
    elif t == "boolean":
        v = "n % 2 = 0"
    elif t in ("datetime", "timestamp", "timestamptz"):
        v = "CASE n % 50 WHEN 0 THEN timestamp '1969-12-31 23:59:59.5' WHEN 1 THEN timestamp '2024-02-29 00:00:00' WHEN 2 THEN timestamp '0001-01-01 00:00:00' WHEN 3 THEN timestamp '9999-12-31 23:59:59.999999' ELSE timestamp '2023-01-01' + n * interval '61.234567 seconds' END"
    elif t == "date":
        v = "CASE n % 50 WHEN 0 THEN date '0001-01-01' WHEN 1 THEN date '9999-12-31' WHEN 2 THEN date '1969-12-31' ELSE date '2020-02-29' + (n % 3000)::int END"
    elif t == "decimal":
        s = c["scale"] or 0
        v = f"round((((n * 37) % 1999 - 999) / 100.0)::numeric, {s})"
    elif t == "float":
        v = "CASE n % 4 WHEN 0 THEN 0.1 WHEN 1 THEN -1e-7 WHEN 2 THEN 1e21 ELSE n / 3.0 END"
    elif t in ("jsonb", "json"):
        v = "jsonb_build_object('n', n, 's', E'q\"uote \\\\ tab\\t ü', 'list', jsonb_build_array(1, null, true, 'x' || n))"
    elif t == "uuid":
        v = "md5(n::text || '" + n + "')::uuid"
    elif t == "binary":
        v = "decode(md5(n::text) || '00ff5c0a09', 'hex')"
    else:
        v = "CASE n % 24 " + " ".join(f"WHEN {i} THEN {x}" for i, x in enumerate(TEXT)) + f" WHEN 8 THEN '' ELSE '{n[:20]} ' || n END"
    if c.get("limit") and t in ("string", "text"):
        v = f"left({v}, {c['limit']})"
    return f"CASE WHEN n % 11 = 3 THEN NULL ELSE {v} END" if c["null"] else v


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("schema")
    ap.add_argument("--rows", type=int, default=200)
    ap.add_argument("--size", action="append", default=[])
    ap.add_argument("--set", action="append", default=[])
    a = ap.parse_args()
    size = {k: int(v) for k, v in (x.split("=") for x in a.size)}
    given = dict(x.split("=", 1) for x in a.set)
    tables = railsschema.parse(a.schema)
    for k in list(size) + [g.split(".")[0] for g in given]:
        if k not in {t["name"] for t in tables}:
            sys.exit(f"pgfill: no table {k}")
    # indexes over expressions, which railsschema.parse leaves out: every column they name holds n
    exprs, cur = {}, None
    for line in open(a.schema, encoding="utf-8"):
        m = re.match(r'\s*create_table "([^"]+)"', line)
        cur = m.group(1) if m else cur
        if re.match(r'\s*t\.index "', line) and "unique: true" in line:
            exprs.setdefault(cur, set()).update(re.findall(r"\w+", line.split('name:')[0]))
    print("SET session_replication_role = replica;\nSET synchronous_commit = off;")
    for t in tables:
        T, one = t["name"], set()
        cols = {c["name"]: c for c in t["cols"]}
        one |= exprs.get(T, set()) & {c for c in cols if cols[c]["type"] in ("string", "text")}
        for ix in t["idx"]:
            if ix["unique"] and not one & set(ix["cols"]):
                pick = [c for c in ix["cols"] if c in cols and cols[c]["type"] != "boolean" and f"{T}.{c}" not in given]
                if not pick:
                    sys.exit(f"pgfill: {T}: nothing to make unique in {ix['cols']}")
                one.add(max(pick, key=lambda c: (cols[c]["type"] in ("bigint", "integer"), c == "user_id")))
        names = (["id"] if t["id"] else []) + list(cols)
        vals = (["n + n / 10"] if t["id"] else []) + [given.get(f"{T}.{c}") or value(cols[c], c in one) for c in cols]
        n = size.get(T, a.rows)
        print(f"DO $$ BEGIN IF EXISTS (SELECT 1 FROM \"{T}\") THEN RAISE EXCEPTION 'pgfill: {T} has rows: not a scratch database'; END IF; END $$;")
        q = ", ".join(f'"{x}"' for x in names)
        print(f"INSERT INTO \"{T}\" ({q}) SELECT {', '.join(vals)} FROM generate_series(1, {n}::bigint) n;")
        if t["id"]:
            print(f"SELECT setval(pg_get_serial_sequence('\"{T}\"', 'id'), {n + n // 10 + 5});")
    print("ANALYZE;")


if __name__ == "__main__":
    main()
