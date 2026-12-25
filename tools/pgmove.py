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
  pgmove.py follow OLD NEW --sql OUT.export.sql... --db DB --app 'FILES' --key N=F...    the last catch-up, in seconds: reads from DATABASE_URL only
        the rows written since the export or follow OLD (NEW, a new directory, is the next one's OLD), makes DB hold them, finds what was
        deleted by the tables' counts, and checks every row it wrote, every count and every sequence
  pgmove.py back DIR --db DB --app 'FILES' --key N=F... --cols OUT.back.tsv --start      once, when DB and the Postgres at DATABASE_URL hold the same
  pgmove.py back DIR --db DB --app 'FILES' --key N=F... --cols OUT.back.tsv [--all]      what the program wrote to DB since the last run, into that
        Postgres, in one transaction with the commit it reached (schema pure_back); beside a running server.  --all: every row (after exit 3)
  --go-on (load, follow): a rehearsal's, to hear of everything at once: what is refused is reported and left out, the rest is done,
        and the exit status is still 1.  Never for the database that will serve.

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
    hz = horizon(url, snap)
    size = dict(l.rsplit(" ", 1) for l in psql(url, "SELECT relname || ' ' || pg_total_relation_size(oid) FROM pg_class WHERE relkind = 'r';").splitlines())
    jobs.sort(key=lambda l: -int(size.get((re.search(r' FROM "([^"]+)"', l) or [0, ""])[1], 0)) if l.startswith('\\copy (SELECT "') else 0)
    with cf.ThreadPoolExecutor(a.jobs) as ex:
        list(ex.map(lambda l: psql(url, f"BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY; SET TRANSACTION SNAPSHOT '{snap}';\n{sets}\n{l}\nCOMMIT;\n", a.dir), jobs))
    keep.stdin.write("COMMIT;\n")
    keep.communicate()
    open(a.dir + "/horizon", "w").write(hz + "\n")
    fs = glob.glob(a.dir + "/*.copy")
    print(f"pgmove: {len(want)} tables, {sum(map(len, want.values()))} columns, {sum(map(os.path.getsize, fs)) / 1e6:.1f} MB in {time.time() - t0:.1f} s; every table and column of the database is in the export"
          + (f" but {', '.join(a.without)}" if a.without else ""))


def horizon(url, snap):
    """The oldest transaction still running at the snapshot: a row whose xmin is older was already as it is."""
    return psql(url, f"BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY; SET TRANSACTION SNAPSHOT '{snap}'; SELECT pg_snapshot_xmin(pg_current_snapshot()); COMMIT;").strip()


def follow(a):
    """Postgres stamps each row version with the transaction that wrote it (xmin).  A version older than OLD's horizon was
    committed and visible when OLD was read, so DB has it; every other version visible now is read here.  Those rows are first
    dropped from DB; what it then holds is the unchanged rows and the deleted ones, so a table whose count is what
    Postgres's leaves without the written rows has none deleted, and only another's ids are read.  Then the rows go in."""
    url = os.environ.get("DATABASE_URL") or die("set DATABASE_URL")
    try:
        h = int(open(a.dir + "/horizon").read())
    except OSError:
        die(f"{a.dir} has no horizon: make it with export or follow")
    os.umask(0o077)
    os.makedirs(a.new)
    t0, sets, jobs, sel = time.time(), "", [], {}
    for f in a.sql:
        for l in open(f, encoding="utf-8").read().splitlines():
            m = re.match(r"\\copy \((SELECT .*? FROM \"[^\"]+\")(?: WHERE (.*))? ORDER BY (.*)\) TO '(.*)\.copy'$", l)
            if l.startswith("SET LOCAL"):
                sets = l
            elif m:
                q, w, k, t = m.groups()
                sel[t] = (q, w, k)
                jobs.append(f"\\copy ({q} WHERE {f'({w}) AND ' if w else ''}age(xmin) <= age('{h % 2**32}'::xid) ORDER BY {k}) TO '{t}.put'")
            elif l.startswith("\\copy") and ".copy'" in l:  # counts and sequences
                jobs.insert(0, l)
    keep = subprocess.Popen(["psql", url, "-qAtX", "-v", "ON_ERROR_STOP=1"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    keep.stdin.write("BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY; SELECT pg_export_snapshot();\n")
    keep.stdin.flush()
    snap = keep.stdout.readline().strip() or die("no snapshot")
    hz = horizon(url, snap)
    if int(psql(url, "SELECT pg_snapshot_xmax(pg_current_snapshot());")) - h > 2**31 or int(hz) < h:
        die(f"{a.dir} was not read from this database, or too long ago")
    read = lambda ls: psql(url, f"BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY; SET TRANSACTION SNAPSHOT '{snap}';\n{sets}\n" + "\n".join(ls) + "\nCOMMIT;\n", a.new)
    size = dict(l.rsplit(" ", 1) for l in psql(url, "SELECT relname || ' ' || pg_total_relation_size(oid) FROM pg_class WHERE relkind = 'r';").splitlines())
    work = lambda l: int(size.get((re.search(r' FROM "([^"]+)"', l) or [0, ""])[1], 0)) if ".put'" in l else 1 << 40
    parts, weight = [[] for _ in range(a.jobs)], [0] * a.jobs
    for l in sorted(jobs, key=work, reverse=True):
        i = weight.index(min(weight))
        parts[i].append(l)
        weight[i] += work(l) % (1 << 40) + 65536
    with cf.ThreadPoolExecutor(a.jobs) as ex:
        list(ex.map(read, [p for p in parts if p]))
    puts = [(t, f"{a.new}/{t}.put") for t in sorted(sel) if os.path.getsize(f"{a.new}/{t}.put")]
    n = {t: sum(1 for _ in open(f, "rb")) for t, f in puts}
    t1, bad = time.time(), []

    def go(rows, what):
        out = []
        for b in batches(rows):
            ok, err = pure_load(a, a.db, b, quiet=True)
            if not ok:
                print("\n".join(l for l in err.splitlines() if "refused:" in l))
                bad.append(what)
                a.go_on or die(f"{what}: lines were refused: DB is not what {a.dir} left")
            out.append(err)
        return "\n".join(out)

    if puts:
        go([(f"drop.{t}", f) for t, f in puts], "dropping changed rows")
    # the counts without the rows to come
    gone, seen = 0, set()
    for f in whole(a.new, "counts"):
        with open(f"{a.new}/{f}.left", "w") as o:
            for l in open(f"{a.new}/{f}.copy"):
                t, c = l.split("\t")
                o.write(f"{t}\t{int(c) - n.get(t, 0)}\n")
        while True:
            ok, err = pure_load(a, a.db, [(f"check.{f}", f"{a.new}/{f}.left")], quiet=True)
            ts = re.findall(r"refused: (\S+): another number of rows", err)  # at most 256 at a time
            if ok:
                break
            if not ts or seen & set(ts):
                bad.append("counting")
                print("\n".join(l for l in err.splitlines() if "refused:" in l))
                a.go_on or die("rows are missing from DB, or it was written to since: " + ", ".join(ts))
                break
            seen |= set(ts)
            gap = []
            for t in ts:
                q, w, k = sel[t]
                ks = k.split(", ")
                lag = lambda fn: ", ".join(f"{fn}({x}) OVER w" for x in ks)
                fr = q[q.index(" FROM "):] + (f" WHERE {w}" if w else "")
                dense = f" WHERE b0 IS NULL OR b0 <> a0 + 1" if len(ks) == 1 else ""
                al = ", ".join(f"a{i}" for i in range(len(ks))) + ", " + ", ".join(f"b{i}" for i in range(len(ks)))
                gap.append(f"\\copy (SELECT * FROM (SELECT {', '.join(ks)}, {lag('lead')}{fr} WINDOW w AS (ORDER BY {k})) g({al}){dense} UNION ALL (SELECT {', '.join('NULL' for _ in ks)}, {k}{fr} ORDER BY {k} LIMIT 1)) TO '{t}.gap'")
            read(gap)
            for t in ts:
                if not os.path.getsize(f"{a.new}/{t}.gap"):  # the table is empty now
                    open(f"{a.new}/{t}.gap", "w").write("\t".join(["\\N"] * 2 * len(sel[t][2].split(", "))) + "\n")
            go([(f"gap.{t}", f"{a.new}/{t}.gap") for t in ts], "deleting")
    keep.stdin.write("COMMIT;\n")
    keep.communicate()
    seqs = [(f"load.{s}", f"{a.new}/{s}.copy") for s in whole(a.new, "sequences")]
    go([(f"load.{t}", f) for t, f in puts] + seqs, "writing")
    t2 = time.time()
    go([(f"check.{t}", f) for t, f in puts] + [(f"check.{s}", f"{a.new}/{s}.copy") for w in ("counts", "sequences") for s in whole(a.new, w)], "checking")
    open(a.new + "/horizon", "w").write(hz + "\n")
    if bad:
        print(f"pgmove: {sum(n.values())} rows written since {a.dir} in {len(n)} tables (read {t1 - t0:.1f} s, applied {t2 - t1:.1f} s, checked {time.time() - t2:.1f} s)")
        die("lines were refused while " + ", ".join(dict.fromkeys(bad)))
    print(f"pgmove: {sum(n.values())} rows written since {a.dir} in {len(n)} tables, rows deleted in {len(seen)}; every one, every table's count and every sequence is as in Postgres "
          f"(read {t1 - t0:.1f} s, applied {t2 - t1:.1f} s, checked {time.time() - t2:.1f} s)")


BACK = """CREATE SCHEMA IF NOT EXISTS pure_back; CREATE TABLE IF NOT EXISTS pure_back.state (one int PRIMARY KEY CHECK (one = 1), seq bigint NOT NULL, at timestamptz NOT NULL);"""


def quote_empty(ty):
    return f"'{{}}'::{ty}"


def back_sql(cols, cat, t, at, rows, cuts, everything):
    """The statements that make Postgres's table hold rows (a file of back.row's columns) and lose cuts (a file of keys).  A column is
    written only where it holds something else than the row says as Pure reads it: microseconds, and NULL beside "", 0 or
    false, stay as Rails wrote them."""
    q = lambda c: '"' + c + '"'
    src, cs = cols[t][0][1], cols[t]
    ks = [c for c in sorted((c for c in cs if c[5]), key=lambda c: int(c[5]))]
    have = cat[src]
    fold, val = [], {}
    for _, _, c, rd, opt, _ in cs:
        ty, null, dflt = have[c]
        o, n = f"o.{q(c)}", f"n.{q(c)}"
        v = same = ""
        if opt or rd not in ("text", "bytea", "bool", "id", "time", "lock"):
            v, same = f"{n}::{ty}", (f"{o}::text IS NOT DISTINCT FROM {n}" if rd == "text" else f"{o} IS NOT DISTINCT FROM {n}::{ty}")
        if rd == "time":
            v, same = f"{n}::{ty}", f"date_trunc('milliseconds', {o}) IS NOT DISTINCT FROM {n}::{ty}"
        elif v:
            pass
        elif rd == "text":
            v = f"coalesce(NULLIF({n}, '')::{ty}, {dflt or quote_empty(ty)})" if not null and re.match(r"jsonb?$|.*\[\]$", ty) else f"NULLIF({n}, '')::{ty}" if null and not (dflt or "").startswith("''") else f"{n}::{ty}"
            same = f"coalesce({o}::text, '') = {n}"
        elif rd == "bytea":
            v, same = (f"NULLIF({n}, '\\x')::bytea" if null else f"{n}::bytea"), f"coalesce({o}, '') = {n}::bytea"
        elif rd == "bool":
            v, same = f"{n}::boolean", f"coalesce({o}, false) = {n}::boolean"
        elif rd == "id":
            v = f"{n}::{ty}" if null else f"coalesce({n}, '0')::{ty}"
            same = f"coalesce({o}, 0) = coalesce({n}, '0')::bigint"
        elif rd == "lock":
            v, same = f"{n}::{ty}", f"{o} IS NOT DISTINCT FROM {n}"
        val[c] = v
        fold.append((c, same, v))
    T = f'public.{q(src)}'
    names = [c[2] for c in cs]
    on = " AND ".join(f"o.{q(k[2])} = n.{q(k[2])}::bigint" for k in ks)
    N, K, M = f"n_{at}", f"k_{at}", f"m_{at}"
    L = [f"CREATE TEMP TABLE {N} ({', '.join(q(c) + ' text' for c in names)}); CREATE TEMP TABLE {K} ({', '.join(q(k[2]) + ' text' for k in ks)});"]
    if rows:
        L.append(f"\\copy {N} FROM '{rows}'")
        L += [f"UPDATE {N} SET {q(k[2])} = '0' WHERE {q(k[2])} IS NULL;" for k in ks]  # an id of 0 is written as NULL (pg.w-id)
    if cuts:
        L.append(f"\\copy {K} FROM '{cuts}'")
    L.append(f"ANALYZE {N}; ANALYZE {K};")
    if everything:
        L.append(f"INSERT INTO {K} SELECT {', '.join('o.' + q(k[2]) for k in ks)} FROM {T} o WHERE NOT EXISTS (SELECT 1 FROM {N} n WHERE {on});")
    allc = list(have)
    merged = ", ".join((f"CASE WHEN {dict((f[0], f[1]) for f in fold)[c]} THEN o.{q(c)} ELSE {val[c]} END AS {q(c)}" if c in val and c not in {k[2] for k in ks} else f"o.{q(c)}") for c in allc)
    differ = " OR ".join(f"NOT ({same})" for c, same, _ in fold if c not in {k[2] for k in ks}) or "false"
    ins, fresh = ", ".join(q(c) for c in names), ", ".join(val[c] for c in names)
    one = " AND ".join(f"n.{q(k[2])} = r.k{i}" for i, k in enumerate(ks))
    upd = ", ".join(f"{q(c)} = CASE WHEN {same} THEN o.{q(c)} ELSE {v} END" for c, same, v in fold if c not in {k[2] for k in ks})
    L.append(f"""DO $back$ DECLARE r record; d bigint := 0; u bigint := 0; i bigint := 0; x bigint; BEGIN
 BEGIN
  DELETE FROM {T} o USING {K} n WHERE {on}; GET DIAGNOSTICS d = ROW_COUNT;
  CREATE TEMP TABLE {M} AS SELECT {merged} FROM {T} o JOIN {N} n ON {on} WHERE {differ}; GET DIAGNOSTICS u = ROW_COUNT;
  DELETE FROM {T} o USING {M} n WHERE {on};
  INSERT INTO {T} ({ins}) SELECT {fresh} FROM {N} n WHERE NOT EXISTS (SELECT 1 FROM {T} o WHERE {on}) AND NOT EXISTS (SELECT 1 FROM {M} o WHERE {on}); GET DIAGNOSTICS i = ROW_COUNT;
  INSERT INTO {T} ({', '.join(q(c) for c in allc)}) SELECT {', '.join(q(c) for c in allc)} FROM {M};
 EXCEPTION WHEN OTHERS THEN -- some row is refused: row by row, so only that one is left as it was
  d := 0; u := 0; i := 0;
  DELETE FROM {T} o USING {K} n WHERE {on}; GET DIAGNOSTICS d = ROW_COUNT;
  FOR r IN SELECT {', '.join(f'{q(k[2])} AS k{j}' for j, k in enumerate(ks))} FROM {N} LOOP BEGIN
   {f'UPDATE {T} o SET {upd} FROM {N} n WHERE {on} AND {one};' if upd else f'PERFORM 1 FROM {T} o, {N} n WHERE {on} AND {one};'} GET DIAGNOSTICS x = ROW_COUNT; u := u + x;
   IF x = 0 THEN INSERT INTO {T} ({ins}) SELECT {fresh} FROM {N} n WHERE {one}; i := i + 1; END IF;
  EXCEPTION WHEN OTHERS THEN INSERT INTO refused VALUES ('{t}', concat_ws(' ', {', '.join(f'r.k{j}' for j in range(len(ks)))}), SQLERRM); END; END LOOP;
 END;
 INSERT INTO did VALUES ('{t}', d, u, i);
END $back$;""")
    return L


def back(a):
    url = os.environ.get("DATABASE_URL") or die("set DATABASE_URL")
    os.umask(0o077)
    cmd = lambda *x: [PURE, "changes"] + a.app.split() + ["--db", a.db] + [y for k in a.key for y in ("--key", k)] + list(x)
    rw = "SET default_transaction_read_only = off; SET session_replication_role = replica; SET DateStyle TO ISO; SET TimeZone TO 'UTC'; SET extra_float_digits TO 1; SET client_min_messages = warning;\n"

    def commit(err):
        return int((re.search(r"changes: \d+ keys, commit (\d+)", err) or die("pure changes: " + err.strip()[-2000:]))[1])
    t0 = time.time()
    if a.start:
        r = subprocess.run(cmd(), capture_output=True, text=True)
        n = commit(r.stderr)
        psql(url, rw + BACK + f"INSERT INTO pure_back.state VALUES (1, {n}, now()) ON CONFLICT (one) DO UPDATE SET seq = excluded.seq, at = excluded.at;")
        print(f"pgmove: writes to {a.db} after commit {n} will be carried back")
        return
    since = psql(url, "SELECT seq FROM pure_back.state;").strip() or die("nothing to go on from: run back --start when both hold the same")
    cols = {}
    for l in open(a.cols, encoding="utf-8").read().splitlines():
        c = l.split("\t")
        cols.setdefault(c[0], []).append(c)
    shutil.rmtree(a.dir, ignore_errors=True)
    os.makedirs(a.dir)
    files, seqs, n = {}, {}, 0
    p = subprocess.Popen(cmd("--since", "0" if a.all else since, "--with", "back.row"), stdout=subprocess.PIPE, stderr=open(a.dir + "/log", "w"))
    for l in p.stdout:
        t, op, rest = l.split(b"\t", 2)
        t, op = t.decode(), op.decode()
        if op == "#":
            seqs[t] = int(rest)
            continue
        if (t, op) not in files:
            files[t, op] = open(f"{a.dir}/{t}.{'row' if op == '+' else 'cut'}", "wb")
        files[t, op].write(rest)
        n += 1
    for f in files.values():
        f.close()
    code = p.wait()
    err = open(a.dir + "/log").read()
    if code:
        print(err.strip()[-2000:], file=sys.stderr)
        sys.exit(code)
    now = commit(err)
    t1 = time.time()
    cat = {}
    for l in psql(url, "SELECT c.relname, a.attname, format_type(a.atttypid, a.atttypmod), NOT a.attnotnull, coalesce(pg_get_expr(d.adbin, d.adrelid), '') FROM pg_class c JOIN pg_attribute a ON a.attrelid = c.oid "
                       "LEFT JOIN pg_attrdef d ON d.adrelid = c.oid AND d.adnum = a.attnum WHERE c.relnamespace = 'public'::regnamespace AND c.relkind = 'r' AND a.attnum > 0 AND NOT a.attisdropped AND a.attgenerated = '' ORDER BY 1, a.attnum;").splitlines():
        t, c, ty, null, d = l.split("|", 4)
        cat.setdefault(t, {})[c] = (ty, null == "t", d)
    L = [rw + "BEGIN;", "SELECT pg_advisory_xact_lock(7305); CREATE TEMP TABLE refused (t text, k text, why text); CREATE TEMP TABLE did (t text, d bigint, u bigint, i bigint);"]
    at = {cols[t][0][1]: (i, t) for i, t in enumerate(sorted(cols if a.all else {t for t, _ in files}))}
    for src, (i, t) in at.items():
        f = lambda op, x: f"{a.dir}/{t}.{x}" if (t, op) in files else None
        L += back_sql(cols, cat, t, i, f("+", "row"), f("-", "cut"), a.all)
    # the foreign keys are not enforced meanwhile: a row written here whose parent is missing, or left behind by a parent deleted here, is named
    L.append("CREATE TEMP TABLE lost (t text, n bigint);")
    for l in psql(url, "SELECT conname, c.relname, a.attname, p.relname, b.attname FROM pg_constraint JOIN pg_class c ON c.oid = conrelid JOIN pg_class p ON p.oid = confrelid JOIN pg_attribute a ON a.attrelid = conrelid AND a.attnum = conkey[1] "
                       "JOIN pg_attribute b ON b.attrelid = confrelid AND b.attnum = confkey[1] WHERE contype = 'f' AND c.relnamespace = 'public'::regnamespace AND array_length(conkey, 1) = 1;").splitlines():
        name, ct, cc, pt, pc = l.split("|")
        no = f'"{cc}" IS NOT NULL AND NOT EXISTS (SELECT 1 FROM public."{pt}" p WHERE p."{pc}" = o."{cc}")'
        if ct in at:
            ks = [c[2] for c in cols[at[ct][1]] if c[5]]
            L.append(f"""INSERT INTO lost SELECT '{ct}.{cc}: no such {pt}', count(*) FROM public."{ct}" o JOIN n_{at[ct][0]} n ON {' AND '.join(f'o."{k}" = n."{k}"::bigint' for k in ks)} WHERE o.{no};""")
        if pt in at and pc == "id":
            L.append(f"""INSERT INTO lost SELECT '{ct}.{cc}: a deleted {pt}', count(*) FROM public."{ct}" o JOIN k_{at[pt][0]} n ON o."{cc}" = n.id::bigint WHERE o.{no};""")
    for t, v in seqs.items():
        s = f"pg_get_serial_sequence('public.\"{cols[t][0][1]}\"', 'id')"
        if v > 0:
            L.append(f"SELECT setval({s}, greatest({v}, coalesce(pg_sequence_last_value({s}::regclass), 1)));")
    # a refused row stays with the commits before it: the next run takes them all again
    L.append(f"UPDATE pure_back.state SET seq = CASE WHEN EXISTS (SELECT 1 FROM refused) THEN seq ELSE {now} END, at = now(); COMMIT;")
    L.append("\\echo ==\nSELECT 'did', * FROM did WHERE d + u + i > 0 ORDER BY 2; SELECT 'refused', * FROM refused ORDER BY 2, 3; SELECT 'lost', * FROM lost WHERE n > 0 ORDER BY 2;")
    out = psql(url, "\n".join(L), a.dir).split("==\n", 1)[1].splitlines()
    did = [l.split("|") for l in out if l.startswith("did|")]
    bad = [l.split("|", 3) for l in out if l.startswith("refused|")]
    if a.verbose:
        for _, t, d, u, i in did:
            print(f"pgmove: {t}: {d} deleted, {u} changed, {i} new")
    for _, t, k, why in bad:
        print(f"pgmove: {t} {k} refused: {why}")
    for l in out:
        if l.startswith("lost|"):
            print("pgmove: note: {1} ({2} rows)".format(*l.split("|")))
    tot = [sum(int(x[i]) for x in did) for i in (2, 3, 4)]
    print(f"pgmove: commits {since} to {now}: {tot[2]} rows new, {tot[1]} changed, {tot[0]} deleted in Postgres (read {t1 - t0:.1f} s, wrote {time.time() - t1:.1f} s)")
    shutil.rmtree(a.dir)
    if bad:
        die(f"{len(bad)} rows were refused and stay as Postgres had them; the next run tries them again")


def tables(d):
    return sorted(os.path.basename(f)[:-5] for f in glob.glob(d + "/*.copy") if not re.match(r"(counts|sequences)(-rest)?\.copy$", os.path.basename(f)))


def whole(d, what):
    return sorted(os.path.basename(f)[:-5] for f in glob.glob(f"{d}/{what}*.copy"))


def pure_load(a, db, rows, quiet=False):
    """pure load, its report shown when a line was refused; returns whether none was.  quiet: a catch-up's few rows, checked by the
    caller: not shown, and without T.valid over the whole database"""
    cmd = [PURE, "load"] + a.app.split() + ["--db", db] + ["--no-valid"] * quiet + [x for k in a.key for x in ("--key", k)] + [x for fn, p in rows for x in ("--rows", f"{fn}={p}")]
    with open(db + ".log", "a+") as log:  # each table's lines, time and input hash, as they are done
        at = log.tell()
        r = subprocess.run(cmd, stdout=log, stderr=log)
        log.seek(at)
        r.stderr = log.read()
    bad = [l for l in r.stderr.splitlines() if "refused" in l and " 0 refused" not in l]
    if r.returncode and not (quiet and bad):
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
    t0, n, bad = time.time(), 0, False
    for b in batches([(f"load.{t}", f"{a.dir}/{t}.copy") for t in tables(a.dir)] + [(f"load.{s}", f"{a.dir}/{s}.copy") for s in whole(a.dir, "sequences")]):
        ok, err = pure_load(a, a.db, b)
        if not ok:
            bad = True
            a.go_on or die("lines were refused: fix the mapping and start from an empty directory")
        n += lines(err)
    print(f"pgmove: {n} lines loaded in {time.time() - t0:.1f} s")
    if bad:
        die("lines were refused: fix the mapping and start from an empty directory")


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
    only = {l.split("\t")[0] for l in open(a.only)} if a.only else None
    rows = [(f"check.{t}", f"{a.dir}/{t}.copy") for t in tables(a.dir) if only is None or t in only] + [
        (f"check.{s}", f"{a.dir}/{s}.copy") for w in ("counts", "sequences") for s in whole(a.dir, w) if only is None or not s.endswith("-rest")]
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
    for name, fn in (("export", export), ("load", load), ("delta", delta), ("apply", apply), ("check", check), ("follow", follow), ("back", back)):
        p = sub.add_parser(name)
        p.set_defaults(fn=fn)
        p.add_argument("dir")
        if name in ("delta", "apply", "follow"):
            p.add_argument("new")
        if name == "delta":
            p.add_argument("out")
            p.add_argument("--join", action="append", default=[], help="a table without an id: every column is its key")
        if name in ("export", "follow"):
            p.add_argument("--sql", action="append", required=True)
        if name in ("load", "follow"):
            p.add_argument("--go-on", action="store_true")
        if name == "back":
            p.add_argument("--cols", required=True)
            p.add_argument("--start", action="store_true")
            p.add_argument("--all", action="store_true")
            p.add_argument("-v", "--verbose", action="store_true")
        if name == "check":
            p.add_argument("--only", help="OUT.back.tsv: only its tables (Postgres after back, which has no say over the others)")
        if name == "export":
            p.add_argument("--without", action="append", default=[])
        if name in ("load", "apply", "check", "follow", "back"):
            p.add_argument("--db", required=True)
            p.add_argument("--app", required=True)
            p.add_argument("--key", action="append", default=[])
        if name in ("export", "check", "follow"):
            p.add_argument("-j", "--jobs", type=int, default=4)
    a = ap.parse_args()
    a.fn(a)


if __name__ == "__main__":
    main()
