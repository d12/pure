#!/usr/bin/env python3
"""Holds a Pure port to what the Rails app answered on a copy of real data (docs/shadow-replay.md).

  python3 tools/shadow.py --db DIR --sql schema.sh --app replay.pure TRACES.jsonl [--json OUT]
      [--alias OLD=NEW]... [--header 'NAME: VALUE']... [--ignore-json [ROUTE_REGEX@]PATH]... [--ignore-col TABLE.COLUMN]...
      [--values] [--only REQUEST_ID]
  python3 tools/shadow.py --load COPIES --db DIR --sql schema.sh --app replay.pure        (makes DIR, once)

DIR is the database made with --load from the export of the copy the traces ran on (COPIES: one TABLE.copy each, as
schema.sh writes them); its field key is DIR.key, made with it.  TRACES are tools/railsshadow.rb's.
Every trace runs from that same state (`pure query` never writes), through the port's adapter: replay.tx, a request to an
http.tx.  Compared: status, Location, body, and the writes.  For the writes, the rows Rails changed are put into the
database by the port's own row loaders, and the keys and values that differ from DIR (`pure query --changes`) must be
the ones the port's handler changes, so a table nobody thought of cannot be missed and the cost does not grow with DIR.

The report is safe to take off the machine that holds the data: it names routes, JSON paths, tables, columns, types and
lengths, and request ids, never a value.  --values prints the values too (to look into one request, with --only).
Exit status 0 when every trace behaves the same.
"""
import argparse, collections, datetime, json, os, queue, re, secrets, shutil, struct, subprocess, sys, tempfile, time
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import replay

WORDS = set()  # the identifiers of the two programs' sources: a JSON key outside them may be data (a slug, a name) and prints as *


def words(path):
    fs = [path] if os.path.isfile(path) else [os.path.join(d, f) for d, _, fs in os.walk(path) for f in fs if f.endswith((".rb", ".ts", ".tsx", ".pure"))]
    for f in fs:
        WORDS.update(re.findall(r"[A-Za-z_]\w*", open(f, encoding="utf-8", errors="replace").read()))


def shape(v):
    """what may be said about a value outside: its type and size"""
    if v is None or isinstance(v, bool):
        return json.dumps(v)
    if isinstance(v, (int, float)):
        return "0" if v == 0 else "a number"
    if isinstance(v, str):
        return f"text of {len(v)}"
    return f"{len(v)} {'keys' if isinstance(v, dict) else 'items'}"


def when(v):
    m = re.fullmatch(r"(\d{4}-\d\d-\d\d)[T ](\d\d:\d\d:\d\d)(\.\d+)?(Z| UTC)?", v)
    try:
        return m and datetime.datetime.fromisoformat(f"{m[1]} {m[2]}") + datetime.timedelta(seconds=float(m[3] or 0))
    except ValueError:
        return None


def told(a, b, path, ign, out, values):
    """two values that differ: what, and for two texts how, when that can be said without them"""
    say = (lambda v: json.dumps(v, ensure_ascii=False)[:160]) if values else shape
    how = ""
    if isinstance(a, str) and isinstance(b, str):
        s, t = when(a), when(b)
        if s and t:
            d = abs((s - t).total_seconds())
            how = " (times under " + next((n for x, n in ((1, "a second"), (60, "a minute"), (3600, "an hour"), (86401, "a day")) if d < x), "") + " apart)" if d < 86401 else " (times days apart)"
        elif a[:1] in "{[" and b[:1] in "{[" and a and b:
            try:
                x, y = json.loads(a), json.loads(b)
            except ValueError:
                x = y = None
            if x is not None or y is not None:
                if x == y:
                    how = " (the same JSON, written differently)"
                else:
                    return jdiff(x, y, path + " as JSON $", ign, out, values)
        elif a.strip() == b.strip():
            how = " (only spaces at the ends)"
        elif a.casefold() == b.casefold():
            how = " (only case)"
        elif sorted(a) == sorted(b):
            how = " (the same characters in another order)"
    out.append((path, f"Rails {say(a)}, Pure {say(b)}{how}"))


def jdiff(a, b, path, ign, out, values):
    """like replay.jdiff, each difference as (path with indexes and data-like keys folded, what)"""
    if path in ign:
        return
    say = (lambda v: json.dumps(v, ensure_ascii=False)[:160]) if values else shape
    if isinstance(a, dict) and isinstance(b, dict):
        for k in sorted(set(a) | set(b)):
            p = f"{path}.{k if values or k in WORDS else '*'}"
            if k not in a:
                out.append((p, f"only Pure has it ({say(b[k])})")) if p not in ign else None
            elif k not in b:
                out.append((p, f"Pure leaves it out (Rails: {say(a[k])})")) if p not in ign else None
            else:
                jdiff(a[k], b[k], p, ign, out, values)
    elif isinstance(a, list) and isinstance(b, list):
        if len(a) != len(b):
            out.append((path, f"{len(a)} items in Rails, {len(b)} in Pure"))
        # items that say who they are are compared with their own counterpart: a list in another order is one difference
        x, y = ([v.get("id") if isinstance(v, dict) else v if isinstance(v, (int, str)) else None for v in l] for l in (a, b))
        if x != y and None not in x + y and len({repr(v) for v in x}) == len(x) and len({repr(v) for v in y}) == len(y):
            both = [v for v in x if v in y]
            if len(both) == len(x) == len(y):
                out.append((path, f"the same {shape(a)} in another order"))
            else:
                if len(a) == len(b):
                    out.append((path, "items that only one side has"))
                if both != [v for v in y if v in x]:
                    out.append((path, "the items both have are in another order"))
            if a and isinstance(a[0], dict):
                a, b = ([l[k.index(v)] for v in both] for l, k in ((a, x), (b, y)))
            else:
                return
        for x, y in zip(a, b):
            jdiff(x, y, path + "[]", ign, out, values)
    elif a != b or type(a) is not type(b):
        told(a, b, path, ign, out, values)


def schema_of(files):
    """table -> (key prefix, key fields), from the app's (table ...) forms"""
    out = {}
    for f in files:
        for m in re.finditer(r'^\(table ([\w-]+) "([^"]+)".*?\(key ([^)]*)\)', open(f, encoding="utf-8").read(), re.M | re.S):
            out[m.group(1)] = (m.group(2).encode(), m.group(3).split())
    return out


HELPERS = """; generated by tools/shadow.py
(def sh.res ((t http.tx)) bytes (bytes.hex (replay.out t "")))
(def sh.db ((s rp.st)) db (. rp.st d s))
"""


class Console:
    """one `pure query --changes` console"""
    def __init__(self, files, db, keys, d):
        self.d = d
        self.err = open(os.path.join(d, "stderr"), "w+")
        self.p = subprocess.Popen([replay.PURE, "query", *files, "--db", db, "--changes", *keys], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=self.err, text=True, bufsize=1)

    def ask(self, form):
        """sends a form and a sentinel (1), and reads up to the sentinel's answer: (the form's last value or None, stderr)"""
        at = self.err.tell()
        self.p.stdin.write(form + "\n1\n")
        self.p.stdin.flush()
        vals = []
        while True:
            l = self.p.stdout.readline()
            if not l:
                raise RuntimeError("pure query console exited")
            if l.strip() == "1":
                break
            vals.append(l.strip())
        self.err.seek(at)
        return (vals[-1] if vals else None), self.err.read()

    def one(self, form):
        try:
            v, err = self.ask(form)
        except BrokenPipeError:  # it never started: a key it refuses, a file it cannot load
            self.p.wait()
            self.err.seek(0)
            os.write(2, ("shadow: the port did not start: " + self.err.read().strip()[-600:] + "\n").encode())
            os._exit(2)
        if v is None:
            raise RuntimeError(err.strip().split("\n")[-1][-300:] or "no answer")
        return v


def changed(text):
    """[+KEY VALUE ... -KEY ...] -> {key: value or None}"""
    out, key = {}, None
    for w in text.strip("[]").split():
        if w[0] in "+-":
            key = bytes.fromhex(w[1:])
            out[key] = b"" if w[0] == "+" else None  # an empty value prints as nothing
        else:
            out[key] = bytes.fromhex(w)
    return out


def rows_in(ch, schema):
    """the changed row keys: (table, key values); index entries and the table's stamps follow from the rows"""
    out = set()
    for k in ch:
        p, _, rest = k.partition(b"\0")
        for t, (prefix, key) in schema.items():
            if p == prefix and len(rest) == 8 * len(key):
                out.add((t, tuple(struct.unpack(">Q", rest[i:i + 8])[0] - (1 << 63) for i in range(0, len(rest), 8))))
    return out


def run(line, a, cols, schema, pool):
    text = line
    for al in a.alias:
        old, _, new = al.partition("=")
        text = text.replace(old, new)
    tr = json.loads(text)
    res = {"id": tr["id"], "times": tr["times"], "route": tr["route"], "diffs": [],
           # production answered with a status Rails did not repeat on the copy: the state had moved on (or the log kept too little)
           "drifted": tr["response"]["status"] not in tr["statuses"], "refused_calls": tr["refused_calls"]}
    for x in a.header:
        n, _, v = x.partition(":")
        tr["request"]["headers"][n.strip().lower()] = v.strip()
    d, say = res["diffs"], (lambda x: repr(x)[:160]) if a.values else (lambda x: "NULL" if x == "\\N" else f"a cell of {len(x)}")
    w = pool.get()
    try:
        tx = f"(replay.tx d {replay.request_of(tr, a)})"
        try:
            status, hx, bx, _ = bytes.fromhex(w.one(f"(sh.res {tx})").strip('"')).decode().split("\n", 3)
            pure = changed(w.one(f"(. http.tx db {tx})"))
        except RuntimeError as e:
            d.append(("the port", "stopped" + (f": {e}" if a.values else "")))
            return res
        rs, body = tr["response"], bytes.fromhex(bx).decode("utf-8", "replace")
        if int(status) != rs["status"]:
            d.append(("status", f"Rails {rs['status']}, Pure {status}"))
        ploc = next((l.split(":", 1)[1].strip() for l in bytes.fromhex(hx).decode("utf-8", "replace").split("\r\n") if l.lower().startswith("location:")), None)
        rloc = rs["headers"].get("location")
        if rloc and ploc != rloc and not (ploc and rloc.endswith(ploc)):
            d.append(("location", f"Rails {rloc}, Pure {ploc}" if a.values else "differs"))
        ign = {j.split("@", 1)[1] if "@$" in j else j for j in a.ignore_json if "@$" not in j or re.search(j.split("@", 1)[0], res["route"])}
        try:
            jdiff(json.loads(rs["body"]), json.loads(body), "$", ign, d, a.values)
        except ValueError:
            if rs["body"].strip() != body.strip():
                d.append(("body", f"Rails {rs['body'][:200]!r}, Pure {body[:200]!r}" if a.values else f"text of {len(rs['body'])} in Rails, {len(body)} in Pure"))
        # the rows Rails left, through the port's loaders, against the rows the port left
        state = '(new rp.st d "")'
        for t, c in tr["changes"].items():
            if t not in schema or t not in cols:
                d.append((t, "Rails writes it, the port has no such table"))
                continue
            for k in c["del"]:
                state = f"(let s {state} (new rp.st ({t}.del (. rp.st d s) {' '.join(str(k[f]) for f in schema[t][1])}) (. rp.st bad s)))"
            if c["put"]:
                put = replay.project(c["put"], a.trace_cols.get(t), cols[t])
                state = f"(rl.{t} {state} {replay.pstr(put)})"
        ours = "(. http.tx db %s)" % tx
        try:
            theirs = f"(sh.db {state})"
            bad = w.one(f"(bytes.hex (. rp.st bad {state}))").strip('"') if tr["changes"] else ""
            if bad:
                d.append(("rows", "the port's loader refuses a row Rails wrote" + (": " + bytes.fromhex(bad).decode() if a.values else "")))
            rails = changed(w.one(theirs)) if tr["changes"] else {}
            differ = {k for k in set(rails) | set(pure) if (k in rails) != (k in pure) or rails.get(k) != pure.get(k)}
            for t, pk in sorted(rows_in(differ, schema))[:50]:
                has, row = f"({t}.has %s {' '.join(map(str, pk))})", f"(dump.{t} ({t}.get %s {' '.join(map(str, pk))}))"
                r, p = (bytes.fromhex(w.one(f'(let x {db} (if {has % "x"} (bytes.hex {row % "x"}) ""))').strip('"')).decode("utf-8", "replace").split("\t")
                        for db in (theirs, ours))
                if r == [""] or p == [""]:
                    d.append((t, "Rails leaves the row, Pure does not" if p == [""] else "Pure leaves a row that Rails does not"))
                    continue
                for c, x, y in zip(cols[t], r, p):
                    if x != y and f"{t}.{c}" not in a.ignore_col:
                        told(x, y, f"{t}.{c}", ign, d, a.values)
        except RuntimeError as e:
            d.append(("rows", "could not be compared" + (f": {e}" if a.values else "")))
    finally:
        pool.put(w)
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("traces", nargs="?")
    ap.add_argument("--load", metavar="COPIES", help="make --db from this directory of exported tables, and stop")
    ap.add_argument("--db", required=True)
    ap.add_argument("--sql", required=True, help="the export the port loads (railsschema.py's OUT.sh)")
    ap.add_argument("--trace-sql", help="the export railsshadow.rb ran with (SHADOW_SQL), when it holds more columns than --sql")
    ap.add_argument("--app", required=True, help="the port's adapter defining replay.tx, with a ; load: line")
    ap.add_argument("--key", action="append", default=[], metavar="NAME=FILE")
    ap.add_argument("--alias", action="append", default=[], metavar="OLD=NEW", help="read OLD in the traces, and with --load in the rows, as NEW (a setting that differs on purpose)")
    ap.add_argument("--header", action="append", default=[], metavar="NAME: VALUE", help="add a header to every request, for the adapter")
    ap.add_argument("--ignore-json", action="append", default=[])
    ap.add_argument("--ignore-col", action="append", default=[])
    ap.add_argument("--words", action="append", default=[], metavar="DIR", help="the Rails app's sources: JSON keys named there may be printed (the port's own always may)")
    ap.add_argument("--session-cookie", default="_crux_app_session")
    ap.add_argument("--values", action="store_true", help="print values: only on the machine that holds the data")
    ap.add_argument("--only", action="append", help="only the trace of this request id")
    ap.add_argument("--json", metavar="OUT", help="also write every trace's result here")
    ap.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 1)
    a = ap.parse_args()
    a.spec_header = []
    cols = replay.columns(a.sql)
    a.trace_cols = replay.columns(a.trace_sql) if a.trace_sql else {}
    files = replay.files_of(a.app)
    schema = schema_of(files)
    own = a.db.rstrip("/") + ".key"
    if a.load:
        if os.path.exists(a.db):
            sys.exit(f"shadow: {a.db} exists already")
        with os.fdopen(os.open(own, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600), "w") as f:
            f.write(secrets.token_hex(32))
        if not any(k.startswith("lockbox=") for k in a.key):  # only a row that holds a Lockbox column needs the real one (--key lockbox=FILE)
            a.key.append("lockbox=" + own)
        if a.alias:  # the rows too: a URL stored with the setting must read as the traces will
            src = a.load
            a.load = tempfile.mkdtemp(prefix="shadow-", dir=os.path.dirname(os.path.abspath(a.db)))
            for t in cols:
                with open(os.path.join(src, t + ".copy"), encoding="utf-8", newline="") as f, open(os.path.join(a.load, t + ".copy"), "w", encoding="utf-8", newline="") as g:
                    for line in f:
                        for al in a.alias:
                            line = line.replace(*al.split("=", 1))
                        g.write(line)
        r = subprocess.run([replay.PURE, "load", *files, "--db", a.db, "--key", "fields=" + own, *[x for k in a.key for x in ("--key", k)],
                            *[x for t in cols for x in ("--rows", f"load.{t}={os.path.join(a.load, t + '.copy')}")]], capture_output=True, text=True)
        if a.alias:
            shutil.rmtree(a.load, ignore_errors=True)
        if r.returncode:
            shutil.rmtree(a.db, ignore_errors=True)
            sys.exit("shadow: pure load failed: " + (r.stdout + r.stderr).strip()[-600:])
        return
    if not a.traces:
        ap.error("name the traces, or --load COPIES")
    if os.path.exists(own) and not any(k.startswith("fields=") for k in a.key):
        a.key.append("fields=" + own)
    src = "".join(open(f, encoding="utf-8").read() for f in files)
    for x in files + a.words:
        words(x)
    td = tempfile.mkdtemp(prefix="shadow-")
    try:
        gen = os.path.join(td, "sh.pure")
        open(gen, "w").write(replay.helpers([t for t in cols if f"(def load.{t} " in src]) + HELPERS)
        keys, named = [], {k.split("=", 1)[0] for k in a.key}
        for k in a.key:
            keys += ["--key", k]
        for name in {"fields", "lockbox", "session"} - named:
            p = os.path.join(td, name)
            open(p, "w").write(secrets.token_hex(32))
            keys += ["--key", f"{name}={p}"]
        lines = [l for l in open(a.traces, encoding="utf-8") if l.strip() and (not a.only or json.loads(l)["id"] in a.only)]
        pool = queue.Queue()
        t0 = time.time()
        for i in range(max(1, min(a.jobs, len(lines)))):
            os.mkdir(os.path.join(td, str(i)))
            pool.put(Console(files + [gen], a.db, keys, os.path.join(td, str(i))))
        with ThreadPoolExecutor(max(1, a.jobs)) as ex:
            results = list(ex.map(lambda l: run(l, a, cols, schema, pool), lines))
        while not pool.empty():
            w = pool.get()
            w.p.stdin.close()
            w.p.wait()
    finally:
        shutil.rmtree(td, ignore_errors=True)
    if a.json:
        json.dump(results, open(a.json, "w"), indent=1)
    by = collections.defaultdict(list)
    for r in results:
        by[r["route"]].append(r)
    for route, rs in sorted(by.items(), key=lambda kv: -sum(r["times"] for r in kv[1])):
        bad = [r for r in rs if r["diffs"]]
        print(f"{len(rs) - len(bad)}/{len(rs)} {route}  ({sum(r['times'] for r in rs)} times in production" + (f", {n} drifted" if (n := sum(r["drifted"] for r in rs)) else "") + ")")
        common = collections.defaultdict(list)
        for r in bad:
            for x in dict.fromkeys(r["diffs"]):
                common[x].append(r["id"])
        for (where, what), ids in sorted(common.items(), key=lambda kv: -len(kv[1]))[:8]:
            print(f"    {len(ids):4} {where}: {what}   e.g. {ids[0]}")
    ok = [r for r in results if not r["diffs"]]
    t, tk = sum(r["times"] for r in results), sum(r["times"] for r in ok)
    print(f"{len(ok)} of {len(results)} requests behave the same ({100 * tk / max(1, t):.1f}% of the traffic they stand for), "
          f"{sum(1 for rs in by.values() if not any(r['diffs'] for r in rs))} of {len(by)} routes on every request; {time.time() - t0:.1f} s")
    sys.exit(0 if len(ok) == len(results) else 1)


if __name__ == "__main__":
    main()
