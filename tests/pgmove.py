#!/usr/bin/env python3
"""A generated Postgres database moved into Pure and proved complete; every planted loss is reported; writes made meanwhile are
caught up with (docs/import.md, Moving over):  python3 tests/pgmove.py postgresql://USER:PASSWORD@localhost/postgres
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
        APP = ("--db", d + "/db", "--app", libs + "".join(f" {d}/{x}.pure" for x in ("app", "app.move", "rest", "rest.move")))
        out = run(*M, "export", d + "/no", "--sql", d + "/app.export.sql", ok=False)
        assert "in no export: gyms.secret_plan, notes" in out, out
        both = ("--sql", d + "/app.export.sql", "--sql", d + "/rest.export.sql")
        run(*M, "export", d + "/e1", *both)
        run(*M, "load", d + "/e1", *APP)
        out = run(*M, "check", d + "/e1", *APP)
        assert "the copy is complete" in out and re.search(r"notes\.body: \d+ rows NULL, \d+ empty", out), out
        assert "gyms.owner_id" not in out, out
        # changes of every kind, a unique value moved between rows among them
        sql("""update gyms set name = 'new' where id = 5; update gyms set secret_plan = 'x' where id = 6; update notes set body = '' where id = 14; delete from notes where id = 20;
               update gyms set created_at = created_at + interval '1 millisecond' where id = 7; update gyms set "public" = not "public" where id = 8; insert into tags_gyms values (999999, 1);
               update gyms set slug = 't' where id = 1; update gyms set slug = 'slug-1' where id = 2; update gyms set slug = 'slug-2' where id = 1; select nextval('gyms_id_seq');""")
        run(*M, "export", d + "/e2", *both)
        out = run(*M, "check", d + "/e2", *APP, ok=False)
        for want in ("line 5 refused: gyms.name differs", "gyms.slug differs", "gyms_rest.secret_plan differs", "line 7 refused: gyms.created_at differs", "line 8 refused: gyms.public differs",
                     "tags_gyms: no such row", "notes: another number of rows", "gyms: an id its sequence gave out is free", "THE COPY DIFFERS"):
            assert want in out, (want, out)
        run(*M, "delta", d + "/e1", d + "/e2", d + "/x", "--join", "tags_gyms")
        run(*M, "apply", d + "/x", d + "/e2", *APP)
        assert "the copy is complete" in run(*M, "check", d + "/e2", *APP)
    finally:
        sql(f"drop database {NAME};", ADMIN)
print("pgmove: moved, proved complete, every planted difference found, caught up")
