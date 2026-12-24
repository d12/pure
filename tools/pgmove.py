#!/usr/bin/env python3
"""Moves a Postgres database into a Pure one, proves the copy complete, and catches up with writes made meanwhile
(docs/import.md, Moving over).  The SQL and the row functions are tools/railsschema.py's.

  pgmove.py export DIR --sql OUT.export.sql... [-j N]   DATABASE_URL's rows into DIR (new), one read-only snapshot over all tables.
        Refused when a table or column of the database is in no export, or an exported one is gone (--without TABLE: known, not moved).
  pgmove.py load DIR --db DB --app 'FILES' --key N=F... every row into DB (new), then the sequences (progress in DB.log)
  pgmove.py delta OLD NEW OUT                           what changed between two exports: rows to cut and rows to put (tables and counts)
  pgmove.py apply OUT NEW --db DB --app 'FILES' --key N=F...    makes DB, loaded from OLD, what NEW says
  pgmove.py check DIR --db DB --app 'FILES' --key N=F... [-j N] every line of DIR against its row in DB, every table's number of rows and sequence,
        and DIR's folds: the columns in which rows told NULL from "" (0, false), which DB does not

PURE is the binary (default build/pure).  Exit status 0 only when nothing is missing, extra or different.
"""
import argparse, concurrent.futures as cf, glob, os, re, shutil, subprocess, sys, tempfile, time

PURE = os.environ.get("PURE", "build/pure")


def die(m):
    sys.exit("pgmove: " + m)


def psql(url, script, cwd=None):
    r = subprocess.run(["psql", url, "-qAtX", "-v", "ON_ERROR_STOP=1"], input=script, capture_output=True, text=True, cwd=cwd)
    if r.returncode:
        die("psql: " + r.stderr.strip())
    return r.stdout


def export(a):
    url = os.environ.get("DATABASE_URL") or die("set DATABASE_URL")
    sets, jobs = "", []
    for f in a.sql:
        for l in open(f, encoding="utf-8").read().splitlines():
            if l.startswith("SET LOCAL"):
                sets = l
            elif l.startswith("\\copy"):
                jobs.append(l)
    have, want = {}, {}
    for l in psql(url, "SELECT c.table_name || ' ' || c.column_name FROM information_schema.columns c JOIN information_schema.tables t USING (table_schema, table_name) "
                       "WHERE c.table_schema = 'public' AND t.table_type = 'BASE TABLE';").splitlines():
        t, c = l.split(" ", 1)
        have.setdefault(t, set()).add(c)
    for l in jobs:
        m = re.match(r'\\copy \(SELECT ("[^"]+"(?:, "[^"]+")*) FROM "([^"]+)"', l)
        if m:
            want.setdefault(m.group(2), set()).update(re.findall(r'"([^"]+)"', m.group(1)))
    missing = [f"{t}.{c}" if t in want else t for t in sorted(have) if t not in a.without for c in (sorted(have[t] - want[t]) if t in want else [""])]
    gone = [f"{t}.{c}" for t in sorted(want) for c in sorted(want[t] - have.get(t, set()))]
    if missing or gone:
        die("the exports do not cover the database: " + "; ".join((["in no export: " + ", ".join(missing)] if missing else []) + (["not in the database: " + ", ".join(gone)] if gone else [])))
    os.umask(0o077)
    os.makedirs(a.dir)
    t0 = time.time()
    # one connection holds the snapshot the others read
    keep = subprocess.Popen(["psql", url, "-qAtX", "-v", "ON_ERROR_STOP=1"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    keep.stdin.write("BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY; SELECT pg_export_snapshot();\n")
    keep.stdin.flush()
    snap = keep.stdout.readline().strip() or die("no snapshot")
    size = dict(l.rsplit(" ", 1) for l in psql(url, "SELECT relname || ' ' || pg_total_relation_size(oid) FROM pg_class WHERE relkind = 'r';").splitlines())
    jobs.sort(key=lambda l: -int(size.get((re.search(r' FROM "([^"]+)"', l) or [0, ""])[1], 0)) if l.startswith('\\copy (SELECT "') else 0)
    with cf.ThreadPoolExecutor(a.jobs) as ex:
        list(ex.map(lambda l: psql(url, f"BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY; SET TRANSACTION SNAPSHOT '{snap}';\n{sets}\n{l}\nCOMMIT;\n", a.dir), jobs))
    keep.stdin.write("COMMIT;\n")
    keep.communicate()
    fs = glob.glob(a.dir + "/*.copy")
    print(f"pgmove: {len(want)} tables, {sum(map(len, want.values()))} columns, {sum(map(os.path.getsize, fs)) / 1e6:.1f} MB in {time.time() - t0:.1f} s; every table and column of the database is in the export"
          + (f" but {', '.join(a.without)}" if a.without else ""))


def tables(d):
    return sorted(os.path.basename(f)[:-5] for f in glob.glob(d + "/*.copy") if not re.match(r"(counts|sequences)(-rest)?\.copy$", os.path.basename(f)))


def whole(d, what):
    return sorted(os.path.basename(f)[:-5] for f in glob.glob(f"{d}/{what}*.copy"))


def pure_load(a, db, rows):
    """pure load, its report shown when a line was refused; returns whether none was"""
    cmd = [PURE, "load"] + a.app.split() + ["--db", db] + [x for k in a.key for x in ("--key", k)] + [x for fn, p in rows for x in ("--rows", f"{fn}={p}")]
    with open(db + ".log", "a+") as log:  # each table's lines, time and input hash, as they are done
        at = log.tell()
        r = subprocess.run(cmd, stdout=log, stderr=log)
        log.seek(at)
        r.stderr = log.read()
    bad = [l for l in r.stderr.splitlines() if "refused" in l and " 0 refused" not in l]
    if r.returncode:
        print("\n".join(bad) or r.stderr.strip()[-2000:])
        if r.returncode not in (0, 1):
            die(f"pure load ended with status {r.returncode} (killed or crashed); {db}.log says how far it came")
    return r.returncode == 0, r.stderr


def lines(err):
    return sum(int(m) for m in re.findall(r": (\d+) lines", err))


def batches(rows, n=200):
    return [rows[i:i + n] for i in range(0, len(rows), n)]


def load(a):
    if os.path.exists(a.db):
        die(f"{a.db} exists: load into a new directory")
    t0, n = time.time(), 0
    for b in batches([(f"load.{t}", f"{a.dir}/{t}.copy") for t in tables(a.dir)] + [(f"load.{s}", f"{a.dir}/{s}.copy") for s in whole(a.dir, "sequences")]):
        ok, err = pure_load(a, a.db, b)
        if not ok:
            die("lines were refused: fix the mapping and start from an empty directory")
        n += lines(err)
    print(f"pgmove: {n} lines loaded in {time.time() - t0:.1f} s")


def delta(a):
    os.umask(0o077)
    os.makedirs(a.out)
    if tables(a.dir) != tables(a.new):
        die("the two exports hold different tables")
    t0 = time.time()
    for t in tables(a.dir):
        # keys are the leading integer columns the export is ordered by: id, or every column of a join table
        old, new = open(f"{a.dir}/{t}.copy", "rb"), open(f"{a.new}/{t}.copy", "rb")
        first = (new.readline() or old.readline()).rstrip(b"\n").split(b"\t")
        old.seek(0), new.seek(0)
        nk = 1 if t not in a.join else len(first)
        key = lambda l: tuple(int(x) for x in l.rstrip(b"\n").split(b"\t", nk)[:nk])
        cut = put = 0
        with open(f"{a.out}/{t}.cut", "wb") as c, open(f"{a.out}/{t}.put", "wb") as p:
            o, n = old.readline(), new.readline()
            while o or n:
                if o == n:
                    o, n = old.readline(), new.readline()
                    continue
                ko, kn = key(o) if o else None, key(n) if n else None
                if o and (not n or ko <= kn):
                    c.write(o)
                    cut += 1
                if n and (not o or kn <= ko):
                    p.write(n)
                    put += 1
                o, n = (old.readline() if o and (not n or ko <= kn) else o), (new.readline() if n and (not o or kn <= ko) else n)
        if cut or put:
            print(f"pgmove: {t}: {cut} rows to cut, {put} to put")
        else:
            os.remove(f"{a.out}/{t}.cut"), os.remove(f"{a.out}/{t}.put")
    print(f"pgmove: compared in {time.time() - t0:.1f} s")


def apply(a):
    # every changed row goes before any comes back, so a unique value may move from one row to another
    t0 = time.time()
    ts = lambda x: sorted(f for f in glob.glob(f"{a.dir}/*.{x}") if os.path.getsize(f))
    rows = [(f"cut.{os.path.basename(f)[:-4]}", f) for f in ts("cut")] + [(f"load.{os.path.basename(f)[:-4]}", f) for f in ts("put")] + [(f"load.{s}", f"{a.new}/{s}.copy") for s in whole(a.new, "sequences")]
    n = 0
    for b in batches(rows):
        ok, err = pure_load(a, a.db, b)
        if not ok:
            die("lines were refused: this database is not the one loaded from the older export")
        n += lines(err)
    print(f"pgmove: {n} lines applied in {time.time() - t0:.1f} s")


def check(a):
    t0 = time.time()
    rows = [(f"check.{t}", f"{a.dir}/{t}.copy") for t in tables(a.dir)] + [(f"check.{s}", f"{a.dir}/{s}.copy") for w in ("counts", "sequences") for s in whole(a.dir, w)]
    # a process holds its database: each further one checks a copy of the files
    parts = [[] for _ in range(max(1, a.jobs))]
    weight = [0] * len(parts)
    for r in sorted(rows, key=lambda r: -os.path.getsize(r[1])):
        i = weight.index(min(weight))
        parts[i].append(r)
        weight[i] += os.path.getsize(r[1]) + 1
    parts = [p for p in parts if p]
    tmp = tempfile.mkdtemp(prefix="pgmove-", dir=os.path.dirname(os.path.abspath(a.db)))
    try:
        dbs = [a.db] + [f"{tmp}/{i}" for i in range(1, len(parts))]
        for d in dbs[1:]:
            subprocess.run(["cp", "-r", "--sparse=always", "--reflink=auto", a.db, d], check=True)
        with cf.ThreadPoolExecutor(len(parts)) as ex:
            res = list(ex.map(lambda x: [pure_load(a, x[0], b) for b in batches(x[1])], zip(dbs, parts)))
    finally:
        shutil.rmtree(tmp)
    res = [r for x in res for r in x]
    folds = [l.rstrip("\n").split("\t") for f in sorted(glob.glob(a.dir + "/folds*.txt")) for l in open(f)]
    for t, c, what, x, y in folds:
        if what != "microseconds":
            print(f"pgmove: {t}.{c}: {x} rows NULL, {y} {what[9:]}: Pure reads both alike")
    us = [f for f in folds if f[2] == "microseconds"]
    if us:
        print(f"pgmove: {len(us)} time columns lose digits below a millisecond")
    ok = all(r[0] for r in res)
    print(f"pgmove: {sum(lines(r[1]) for r in res)} lines compared in {time.time() - t0:.1f} s: " + ("the copy is complete" if ok else "THE COPY DIFFERS"))
    sys.exit(0 if ok else 1)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name, fn in (("export", export), ("load", load), ("delta", delta), ("apply", apply), ("check", check)):
        p = sub.add_parser(name)
        p.set_defaults(fn=fn)
        p.add_argument("dir")
        if name in ("delta", "apply"):
            p.add_argument("new")
        if name == "delta":
            p.add_argument("out")
            p.add_argument("--join", action="append", default=[], help="a table without an id: every column is its key")
        if name == "export":
            p.add_argument("--sql", action="append", required=True)
            p.add_argument("--without", action="append", default=[])
        if name in ("load", "apply", "check"):
            p.add_argument("--db", required=True)
            p.add_argument("--app", required=True)
            p.add_argument("--key", action="append", default=[])
        if name in ("export", "check"):
            p.add_argument("-j", "--jobs", type=int, default=4)
    a = ap.parse_args()
    a.fn(a)


if __name__ == "__main__":
    main()
