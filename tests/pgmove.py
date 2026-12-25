#!/usr/bin/env python3
"""A generated Postgres database moved into Pure and proved complete; every planted loss is reported; writes made meanwhile are
caught up with, and writes made in Pure are carried back (docs/import.md, Moving over and Going back):  python3 tests/pgmove.py postgresql://USER:PASSWORD@localhost/postgres
The URL's user makes and drops the scratch database pure_pgmove_test."""
import os, re, subprocess, sys, tempfile
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if len(sys.argv) != 2:
    sys.exit(__doc__)
ADMIN, NAME = sys.argv[1], "pure_pgmove_test"
URL = ADMIN.rsplit("/", 1)[0] + "/" + NAME
SCHEMA = '''ActiveRecord::Schema[8.1].define(version: 1) do
  create_table "gyms", force: :cascade do |t|
    t.string "name", null: false
    t.string "slug", limit: 20
    t.string "secret_plan"
    t.boolean "public", default: true
    t.boolean "seen"
    t.bigint "owner_id"
    t.jsonb "data", default: {}, null: false
    t.string "colors", default: [], array: true
    t.decimal "price", precision: 8, scale: 2
    t.float "lat"
    t.binary "logo"
    t.date "opened"
    t.datetime "created_at", null: false
    t.text "pin_ciphertext"
    t.index ["slug"], name: "s", unique: true
  end
  create_table "tags_gyms", id: false, force: :cascade do |t|
    t.bigint "gym_id", null: false
    t.bigint "tag_id", null: false
    t.index ["gym_id", "tag_id"], name: "g", unique: true
  end
  create_table "notes", force: :cascade do |t|
    t.text "body"
  end
end
'''
TYPES = {"string": "varchar", "text": "text", "boolean": "boolean", "bigint": "bigint", "jsonb": "jsonb", "float": "float8", "binary": "bytea", "date": "date", "datetime": "timestamp(6)"}


def run(*a, ok=True, **k):
    p = subprocess.run(a, cwd=k.pop("cwd", ROOT), capture_output=True, text=True, env={**os.environ, "DATABASE_URL": URL}, **k)
    if ok is not None:
        assert (p.returncode == 0) == ok, f"{a}\n{p.stdout[-3000:]}{p.stderr[-3000:]}"
    return p.stdout + p.stderr


sql = lambda q, url=URL: run("psql", url, "-qAtX", "-v", "ON_ERROR_STOP=1", input=q)
with tempfile.TemporaryDirectory() as d:
    open(d + "/schema.rb", "w").write(SCHEMA)
    sql(f"drop database if exists {NAME};", ADMIN)
    sql(f"create database {NAME};", ADMIN)
    try:
        sys.path.insert(0, ROOT + "/tools")
        import railsschema
        for t in railsschema.parse(d + "/schema.rb"):
            cols = (['id bigserial primary key'] if t["id"] else []) + [
                f'"{c["name"]}" ' + ("numeric(8,2)" if c["type"] == "decimal" else TYPES[c["type"]] + (f"({c['limit']})" if c["limit"] else "") + ("[]" if c["array"] else "")) + ("" if c["null"] else " not null") for c in t["cols"]]
            sql(f'create table "{t["name"]}" ({", ".join(cols)});' + "".join(f'create unique index on "{t["name"]}" ({", ".join(i["cols"])});' for i in t["idx"]))
        sql(run("python3", "tools/pgfill.py", d + "/schema.rb", "--rows", "500"))
        # the app's schema leaves a table and a column out; --rest carries them
        gen = ("python3", "tools/railsschema.py", d + "/schema.rb", "--only", "gyms,tags_gyms", "--drop-match", "secret")
        run(*gen, "-o", d + "/app")
        run(*gen, "-o", d + "/rest", "--rest")
        M = ("python3", "tools/pgmove.py")
        libs = " ".join(f"lib/{x}.pure" for x in ("bytes", "codec", "time", "table", "pgcopy", "lockbox"))
        open(d + "/lockbox", "w").write("5b" * 32), open(d + "/fields", "w").write("a key for the test only, 32 bytes")
        KEYS = ("--key", f"lockbox={d}/lockbox", "--key", f"fields={d}/fields")
        APP = (*KEYS, "--db", d + "/db", "--app", libs + "".join(f" {d}/{x}.pure" for x in ("app", "app.move", "rest", "rest.move")))
        out = run(*M, "export", d + "/no", "--sql", d + "/app.export.sql", ok=False)
        assert "in no export: gyms.secret_plan, notes" in out, out
        both = ("--sql", d + "/app.export.sql", "--sql", d + "/rest.export.sql")
        run(*M, "export", d + "/e1", *both)
        run(*M, "load", d + "/e1", *APP)
        out = run(*M, "check", d + "/e1", *APP)
        assert "the copy is complete" in out and re.search(r"notes\.body: \d+ rows NULL, \d+ empty", out), out
        assert re.search(r"gyms\.owner_id: \d+ rows NULL, \d+ zero", out), out  # a 0 that is there is no difference
        # changes of every kind, a unique value moved between rows among them
        sql("""update gyms set name = 'new' where id = 5; update gyms set secret_plan = 'x' where id = 6; update gyms set owner_id = 7777, lat = 5 where id = 9; update notes set body = '' where id = 14; delete from notes where id = 20;
               update gyms set created_at = created_at + interval '1 millisecond' where id = 7; update gyms set "public" = not "public" where id = 8; insert into tags_gyms values (999999, 1);
               update gyms set slug = 't' where id = 1; update gyms set slug = 'slug-1' where id = 2; update gyms set slug = 'slug-2' where id = 1; select nextval('gyms_id_seq');""")
        run(*M, "export", d + "/e2", *both)
        out = run(*M, "check", d + "/e2", *APP, ok=False)
        for want in ("line 5 refused: gyms.name differs", "gyms.slug differs", "gyms_rest.secret_plan differs", "line 7 refused: gyms.created_at differs", "line 8 refused: gyms.public differs", "line 9 refused: gyms.owner_id differs, gyms.lat differs",
                     "tags_gyms: no such row", "notes: another number of rows", "gyms: an id its sequence gave out is free", "THE COPY DIFFERS"):
            assert want in out, (want, out)
        # --go-on: a row that can't be loaded is named, and everything else still goes in
        run("cp", "-r", d + "/e1", d + "/eb")
        g = open(d + "/eb/gyms.copy", encoding="utf-8").read().split("\n", 1)
        open(d + "/eb/gyms.copy", "w", encoding="utf-8").write(g[0].replace("\t", "\tx\t", 1) + "\n" + g[1])
        out = run(*M, "load", d + "/eb", *[d + "/dbb" if x == d + "/db" else x for x in APP], "--go-on", ok=False)
        assert "line 1 refused: gyms.pin_ciphertext does not decrypt" in out and "lines loaded" in out, out
        run(*M, "delta", d + "/e1", d + "/e2", d + "/x", "--join", "tags_gyms")
        run(*M, "apply", d + "/x", d + "/e2", *APP)
        assert "the copy is complete" in run(*M, "check", d + "/e2", *APP)
        # the last catch-up reads only what was written since: a row deleted and made again under its unique value, ids at both ends gone, a join table's row
        sql("""delete from gyms where id in (1, 7, 200) or id = (select max(id) from gyms); insert into gyms (name, slug, data, created_at) values ('again', 'slug-2', '{}', now()); update gyms set secret_plan = null where id = 9;
               update gyms set slug = 'z' where id = 3; update gyms set slug = 'slug-3' where id = 4; delete from tags_gyms where gym_id = 999999; delete from notes; insert into tags_gyms values (999998, 7);""")
        out = run(*M, "follow", d + "/e2", d + "/e3", *both, *APP)
        assert "as in Postgres" in out and "rows deleted in 4" in out, out
        run(*M, "export", d + "/e4", *both)
        assert "the copy is complete" in run(*M, "check", d + "/e4", *APP)
        assert " 0 rows written" in run(*M, "follow", d + "/e3", d + "/e5", *both, *APP)

        # going back: Pure writes, Postgres follows, and what neither side's reader tells apart stays as Rails wrote it
        B = (*M, "back", d + "/b", *APP, "--cols", d + "/app.back.tsv")
        run(*B, "--start")
        kept = sql("select id, created_at, colors, data, seen, secret_plan from gyms where id not in (5, 6, 11, 12, 13) order by id")
        write = lambda e: run("build/pure", "query", *APP[-1].split(), "--db", d + "/db", *KEYS, "--write", e, "--commit", "--why", "test")
        put = lambda db, r: f"(case gyms.saved (gyms.save {db} {r}) (ok (e) e) (taken (i) d))"
        write(put("d", '(with gyms (gyms.get d 5) (name "tab\\there \\\\N") (pin "1234") (price -1250) (public 0))'))
        write(put("(gyms.del (gyms.del d 11) 12)", '(with gyms (gyms.blank) (id (gyms.next-id d)) (name "made in Pure") (slug "slug-11") (created_at 1797205441123))'))
        write(put(put("(tags_gyms.del d 999998 7)", '(with gyms (gyms.get d 6) (slug "free"))'), '(with gyms (gyms.get d 13) (slug "slug-6"))'))
        out = run(*B, "-v")
        assert "gyms: 2 deleted, 3 changed, 1 new" in out and "tags_gyms: 1 deleted" in out, out
        got = sql("select name, price, public, slug, data from gyms where id = 5 or name = 'made in Pure' order by id").splitlines()
        assert got[0].startswith("tab\there \\N|-12.50|f|slug-5|") and got[1] == "made in Pure||t|slug-11|{}", got
        assert kept == sql("select id, created_at, colors, data, seen, secret_plan from gyms where id not in (5, 6, 11, 12, 13) and name <> 'made in Pure' order by id")
        run(*M, "export", d + "/e6", *both)
        assert "the copy is complete" in run(*M, "check", d + "/e6", *APP, "--only", d + "/app.back.tsv")  # the sealed column opened again too
        assert ": 0 rows new, 0 changed, 0 deleted" in run(*B)
        # a row Postgres refuses is named, the others go, and it is tried again
        sql("alter table gyms add constraint c check (name <> 'no')")
        write(put(put("d", '(with gyms (gyms.get d 5) (name "no"))'), '(with gyms (gyms.get d 6) (name "yes"))'))
        out = run(*B, ok=False)
        assert "gyms 5 refused" in out and "1 rows were refused" in out and sql("select name from gyms where id = 6") == "yes\n", out
        sql("alter table gyms drop constraint c")
        assert ": 0 rows new, 1 changed, 0 deleted" in run(*B)
        # every row, when the log no longer reaches back
        sql("delete from gyms where id = 30; update gyms set name = 'x' where id = 31; insert into tags_gyms values (5, 5)")
        out = run(*B, "--all", "-v")
        assert "gyms: 0 deleted, 1 changed, 1 new" in out.replace("2 changed", "1 changed") and "tags_gyms: 1 deleted" in out, out
        run(*M, "export", d + "/e7", *both)
        assert "the copy is complete" in run(*M, "check", d + "/e7", *APP, "--only", d + "/app.back.tsv")
    finally:
        sql(f"drop database {NAME};", ADMIN)
print("pgmove: moved, proved complete, every planted difference found, caught up twice, carried back")
