#!/usr/bin/env python3
"""Replays traces recorded from a Rails app (tools/railsrecord.rb) through a Pure port and says where they differ.

  python3 tools/replay.py --sql apps/crux/schema.sh --app apps/crux/replay.pure TRACE.json|DIR... [--json] [--keep DIR]
      [--ignore-json PATH]... [--ignore-col TABLE.COLUMN]...

For each trace:
  1. the rows before the request are loaded into a new database with `pure load` and the port's row functions;
  2. the request runs through the port (`pure query`, its adapter's replay.run: framework/replay.pure), at the trace's
     clock, as the trace's user, and the port answers its response and every table after it (dump.all);
  3. the rows Rails left are loaded too and dumped the same way, so both sides pass through the same readers;
  4. compared: the status, Location, the body (as JSON when both are JSON: key order is not compared), and every row of
     every table, by column.  Separately, the rows Rails left are compared with their own dump: a difference there is
     the row mapping losing something (fidelity), not behaviour.
A trace is replayed only when its result could have changed (on by default; --all replays everything): each run records
the definitions its queries executed and its row loaders can reach (PURE_EXEC_TRACE), and a rerun reuses the result while
the trace, the compiler, every record and contract, the options, and every one of those definitions' shallow hashes
are the same (the rule `pure test` selects by).  Results are kept in build/replay/cache.json.
Exit status 0 when every trace matches.  docs/porting-equivalence.md has the method.
"""
import argparse, base64, glob, hashlib, json, os, re, secrets, shutil, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PURE = os.path.join(ROOT, "build", "pure")


def columns(sql):
    """table -> column names, from the \\copy lines tools/railsschema.py writes"""
    out = {}
    for m in re.finditer(r'^\\copy \(SELECT (.*?) FROM "([^"]+)" ORDER BY', open(sql).read(), re.M):
        out[m.group(2)] = re.findall(r'"([^"]+)"', m.group(1))
    return out


def files_of(app):
    first = open(app).readline()
    libs = first[len("; load:"):].split() if first.startswith("; load:") else []
    return [os.path.join(ROOT, f) for f in libs] + [app]


def h(b):
    return hashlib.blake2b(b, digest_size=16).hexdigest()


def load(files, db, tables, keys, tmp, tag):
    rows = []
    for t, text in tables.items():
        if not text:
            continue
        p = os.path.join(tmp, f"{tag}.{t}.copy")
        open(p, "w", encoding="utf-8").write(text)
        rows += ["--rows", f"load.{t}={p}"]
    if not rows:  # pure load needs one file: an empty one stamps the tables
        p = os.path.join(tmp, f"{tag}.empty")
        open(p, "w").close()
        rows = ["--rows", f"load.{next(iter(tables))}={p}"]
    r = subprocess.run([PURE, "load", *files, "--db", db, *keys, *rows], capture_output=True, text=True, env=xenv(tmp))
    if r.returncode != 0:
        return (r.stdout + r.stderr).strip()
    return None


def xenv(tmp):
    return dict(os.environ, PURE_EXEC_TRACE=os.path.join(tmp, "exec"))


def query(files, db, keys, form, tmp):
    r = subprocess.run([PURE, "query", *files, "--db", db, *keys, form], capture_output=True, text=True, env=xenv(tmp))
    out = r.stdout.strip()
    if r.returncode != 0 or not out.startswith('"'):
        raise RuntimeError((r.stdout + r.stderr).strip()[-2000:])
    return bytes.fromhex(out.strip('"')).decode("utf-8", "replace")


def tables_of(text):
    out, cur = {}, None
    for line in text.split("\n"):
        if line.startswith("== "):
            cur = line[3:]
            out[cur] = []
        elif line and cur:
            out[cur].append(line)
    return out


def pstr(s):
    """a Pure bytes literal of str or bytes"""
    b = s.encode() if isinstance(s, str) else s
    return '"' + "".join(chr(c) if chr(c).isalnum() and c < 128 or chr(c) in " -_./:%=&+,;@" else f"\\x{c:02x}" for c in b) + '"'


def jdiff(a, b, path, ignore, out):
    if path in ignore:
        return
    if isinstance(a, dict) and isinstance(b, dict):
        for k in sorted(set(a) | set(b)):
            p = f"{path}.{k}"
            if k not in a:
                out.append(f"{p}: only Pure has it ({json.dumps(b[k])[:80]})") if p not in ignore else None
            elif k not in b:
                out.append(f"{p}: Pure leaves it out (Rails: {json.dumps(a[k])[:80]})") if p not in ignore else None
            else:
                jdiff(a[k], b[k], p, ignore, out)
    elif isinstance(a, list) and isinstance(b, list):
        if len(a) != len(b):
            out.append(f"{path}: {len(a)} items in Rails, {len(b)} in Pure")
        for i, (x, y) in enumerate(zip(a, b)):
            jdiff(x, y, f"{path}[{i}]", ignore, out)
    elif a != b or type(a) is not type(b):
        out.append(f"{path}: Rails {json.dumps(a)[:80]}, Pure {json.dumps(b)[:80]}")


def rowdiff(cols, want, got, ignore, label):
    out = []
    for t in sorted(set(want) | set(got)):
        cs = cols.get(t, [])
        key = (lambda l: l.split("\t", 1)[0]) if cs and cs[0] == "id" else (lambda l: l)
        w = {key(l): l for l in want.get(t, [])}
        g = {key(l): l for l in got.get(t, [])}
        for k in sorted(set(w) | set(g), key=lambda x: (len(x), x)):
            if k not in g:
                out.append(f"{t} {k}: {label[0]} has the row, {label[1]} not")
            elif k not in w:
                out.append(f"{t} {k}: {label[1]} has the row, {label[0]} not")
            elif w[k] != g[k]:
                a, b = w[k].split("\t"), g[k].split("\t")
                for i, (x, y) in enumerate(zip(a, b)):
                    c = cs[i] if i < len(cs) else str(i)
                    if x != y and f"{t}.{c}" not in ignore:
                        at = next((j for j in range(min(len(x), len(y))) if x[j] != y[j]), min(len(x), len(y)))
                        lo = max(0, at - 20)  # long cells: from just before the first difference
                        pre = "…" if lo else ""
                        out.append(f"{t} {k}.{c}: {label[0]} {pre + x[lo:lo + 60]!r}, {label[1]} {pre + y[lo:lo + 60]!r}")
    return out


def run(trace, a, cols, files, keys):
    text = open(trace, encoding="utf-8").read()
    for al in a.alias:
        old, _, new = al.partition("=")
        text = text.replace(old, new)
    res0 = {"thash": h(text.encode())}
    tr = json.loads(text)
    # a trace may hold every table of the old app (RECORD_SQL of the whole schema); the port loads the ones it has, and a
    # write to one it lacks is reported, since it is behaviour the port cannot show yet
    missing = sorted(t for t in tr["pre"] if t not in cols and tr["pre"][t] != tr["post"].get(t, ""))
    tr["pre"] = {t: v for t, v in tr["pre"].items() if t in cols}
    tr["post"] = {t: v for t, v in tr["post"].items() if t in cols}
    tmp = tempfile.mkdtemp(prefix="replay-", dir=a.keep)
    res = {"dir": tmp, "trace": trace, "spec": tr.get("spec"), "request": f"{tr['request']['method']} {tr['request']['path']}",
           "route": tr.get("route") or f"{tr['request']['method']} ?", "action": tr.get("action", ""), **res0}
    err = load(files, os.path.join(tmp, "pre"), tr["pre"], keys, tmp, "pre") or load(files, os.path.join(tmp, "post"), tr["post"], keys, tmp, "post")
    if err:
        res["error"] = "load: " + err[-600:]
        return res
    q = tr["request"]
    # the old app's own session cookie is left out (the adapter signs the user in its own way); other cookies (a
    # language preference) are passed on
    cookies = "; ".join(c.strip() for c in q["headers"].get("cookie", "").split(";") if c.strip() and not c.strip().startswith(a.session_cookie + "="))
    hdr = "".join(f"{k}: {v}\r\n" for k, v in q["headers"].items() if v and k != "cookie") + (f"cookie: {cookies}\r\n" if cookies else "")
    body = base64.b64decode(q["body_base64"]) if q.get("body_base64") else q["body"]
    form = (f"(bytes.hex (replay.run d (new replay.req {pstr(q['method'])} {pstr(q['path'])} {pstr(q['query'])} {pstr(hdr)} "
            f"{pstr(body)} {int(tr['now_ms'])} {int(tr['viewer'] or -1)})))")
    try:
        out = query(files, os.path.join(tmp, "pre"), keys, form, tmp)
        rails_post = tables_of(query(files, os.path.join(tmp, "post"), keys, "(bytes.hex (dump.all d))", tmp))
    except RuntimeError as e:
        res["error"] = "query: " + str(e)
        return res
    status, hx, bx, rest = out.split("\n", 3)
    headers = bytes.fromhex(hx).decode("utf-8", "replace")
    body = bytes.fromhex(bx).decode("utf-8", "replace")
    diffs = []
    rs = tr["response"]
    if int(status) != rs["status"]:
        diffs.append(f"status: Rails {rs['status']}, Pure {status}")
    ploc = next((l.split(":", 1)[1].strip() for l in headers.split("\r\n") if l.lower().startswith("location:")), None)
    rloc = rs["headers"].get("location")
    if rloc and ploc != rloc and not (ploc and rloc.endswith(ploc)):
        diffs.append(f"location: Rails {rloc}, Pure {ploc}")
    try:
        jdiff(json.loads(rs["body"]), json.loads(body), "$", set(a.ignore_json), diffs)
    except ValueError:
        if rs["body"].strip() != body.strip():
            diffs.append(f"body: Rails {rs['body'][:80]!r}, Pure {body[:80]!r}")
    diffs += rowdiff(cols, rails_post, tables_of(rest), set(a.ignore_col), ("Rails", "Pure"))
    diffs += [f"{t} (no table in the port): Rails writes it" for t in missing]
    raw = {t: [l for l in v.split("\n") if l] for t, v in tr["post"].items()}
    res["fidelity"] = rowdiff(cols, raw, rails_post, set(), ("Postgres", "load+dump"))
    res["diffs"] = diffs
    # why it differs, for the summary: the port does not answer the route, or it answers it differently
    res["kind"] = ("same" if not diffs else "not ported" if int(status) == 404 and rs["status"] != 404 and body.strip() in ('{"errors":["Not found"]}', '')
                   else "differs")
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("traces", nargs="+")
    ap.add_argument("--sql", required=True, help="the export tools/railsschema.py wrote (OUT.sh): table columns")
    ap.add_argument("--app", required=True, help="the port's adapter defining replay.run, with a ; load: line")
    ap.add_argument("--ignore-json", action="append", default=[], help="a body path not compared, e.g. $.gym.updated_at")
    ap.add_argument("--ignore-col", action="append", default=[], help="TABLE.COLUMN not compared")
    ap.add_argument("--alias", action="append", default=[], help="OLD=NEW: read OLD in Rails' responses and rows as NEW (a setting that differs on purpose, such as an account id kept out of the repository)")
    ap.add_argument("--keep", help="keep each trace's databases under this directory")
    ap.add_argument("--session-cookie", default="_crux_app_session", help="the old app's session cookie, not passed on")
    ap.add_argument("--json", action="store_true", help="one JSON summary on stdout")
    ap.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 1, help="traces replayed at once")
    ap.add_argument("--route", help="only traces whose recorded route (e.g. 'GET /api/climbs/:id') matches this regex")
    ap.add_argument("--lockbox", help="the recording's LOCKBOX_MASTER_KEY (hex), so encrypted columns load; a random key otherwise")
    ap.add_argument("--all", action="store_true", help="replay every trace, not only those a change can affect")
    ap.add_argument("--by-route", action="store_true", help="a table of routes instead of one line per trace: traces, same, "
                    "and the most common differences with indexes and ids folded")
    a = ap.parse_args()
    if subprocess.run(["make", "-q", "build/pure"], cwd=ROOT, capture_output=True).returncode == 1:  # a stale compiler (after a pull) replays another program
        print("build/pure is older than its sources: make", file=sys.stderr, flush=True)
        subprocess.run(["make", "all"], cwd=ROOT, stdout=sys.stderr, check=True)
    cols = columns(a.sql)
    files = files_of(a.app)
    kd = tempfile.mkdtemp(prefix="replay-keys-")
    keys = []
    for name in ("fields", "lockbox", "session"):
        p = os.path.join(kd, name)
        open(p, "w").write(a.lockbox if name == "lockbox" and a.lockbox else secrets.token_hex(32))
        keys += ["--key", f"{name}={p}"]
    traces = sorted(t for x in a.traces for t in (glob.glob(os.path.join(x, "**", "*.json"), recursive=True) if os.path.isdir(x) else [x]))
    if a.route:
        rx = re.compile(a.route)
        traces = [t for t in traces if rx.search(json.load(open(t, encoding="utf-8")).get("route", ""))]

    # what a recorded result depends on besides its own definitions: the compiler, every record and contract (the
    # traced definitions are compared by shallow hash, which names types without their layout), this tool, the
    # schema export and the options that change a comparison
    sh = [l.split(" ", 2) for l in subprocess.run([PURE, "shallow", *files], capture_output=True, text=True, check=True).stdout.split("\n") if l]
    cur = {x[2]: x[0] for x in sh}
    ctx = h(json.dumps([h(open(PURE, "rb").read()), sorted(x[2] + " " + x[0] for x in sh if x[1] == "r"),
                        h(open(__file__, "rb").read()), h(open(a.sql, "rb").read()), a.ignore_json, a.ignore_col, a.alias,
                        a.lockbox, a.session_cookie]).encode())
    cpath = os.path.join(ROOT, "build", "replay", "cache.json")
    try:
        cache = json.load(open(cpath)) if not a.all else {}
    except (OSError, ValueError):
        cache = {}
    cache = {k: v for k, v in cache.items() if v.get("ctx") == ctx}
    reused = [0]

    def one(t):
        try:
            th = h(open(t, "rb").read())
            c = cache.get(th)
            if c and all(cur.get(n) == x for n, x in c["x"].items()):
                reused[0] += 1
                return dict(c["res"], trace=t)
            r = run(t, a, cols, files, keys)
        except Exception as e:  # a malformed trace is reported, not fatal
            r = {"trace": t, "request": "?", "route": "?", "spec": "", "error": f"replay: {e}", "dir": None}
        # a result is kept when every process it ran recorded what it executed: a query that failed may have stopped
        # before writing its line, so only a load error (each load writes first) is kept beside a clean run
        if r.get("dir") and (not r.get("error") or r["error"].startswith("load:")):
            try:
                x = {l[2:].rstrip("\n").split(" ", 1)[1]: l[2:].split(" ", 1)[0] for l in open(os.path.join(r["dir"], "exec")) if l.startswith("X ")}
                cache[r["thash"]] = {"ctx": ctx, "x": x, "res": {k: v for k, v in r.items() if k not in ("dir", "trace")}}
            except OSError:
                pass
        if not a.keep and r.get("dir"):
            shutil.rmtree(r["dir"], ignore_errors=True)
        r.pop("dir", None)
        return r
    with ThreadPoolExecutor(max(1, a.jobs)) as ex:
        results = list(ex.map(one, traces))
    shutil.rmtree(kd, ignore_errors=True)
    os.makedirs(os.path.dirname(cpath), exist_ok=True)
    with open(cpath + ".tmp", "w") as f:
        json.dump(cache, f)
    os.replace(cpath + ".tmp", cpath)
    print(f"replay: {len(results) - reused[0]} traces replayed, {reused[0]} reused (nothing they ran changed)", file=sys.stderr)
    ok = [r for r in results if not r.get("error") and not r["diffs"]]
    if a.json:
        print(json.dumps({"traces": len(results), "match": len(ok), "results": results}, indent=1))
    elif a.by_route:
        by = {}
        for r in results:
            by.setdefault(r["route"], []).append(r)
        def fold(d):
            head, _, rest = d.partition(": ")
            head = re.sub(r"\[\d+\]", "[]", re.sub(r"^(\w+) \d+([.:]|$)", r"\1 ID\2", head))
            return head + (" (only Pure)" if rest.startswith("only Pure") else " (only Rails)" if rest.startswith("Pure leaves") else "")
        for route, rs in sorted(by.items(), key=lambda kv: (-len(kv[1]), kv[0])):
            same = sum(1 for r in rs if not r.get("error") and not r["diffs"])
            kinds = {}
            for r in rs:
                k = "error" if r.get("error") else r["kind"]
                kinds[k] = kinds.get(k, 0) + 1
            print(f"{same}/{len(rs)} {route}  ({', '.join(f'{k} {v}' for k, v in sorted(kinds.items()))})")
            if kinds.get("not ported") == len(rs):
                continue
            common = {}
            for r in rs:
                for d in {fold(d) for d in ([r["error"][:120]] if r.get("error") else r["diffs"])}:
                    common[d] = common.get(d, 0) + 1
            for d, n in sorted(common.items(), key=lambda kv: -kv[1])[:8]:
                print(f"    {n:4} {d}")
        print(f"{len(ok)} of {len(results)} traces behave the same over {len(by)} routes; "
              f"{sum(1 for rs in by.values() if all(not r.get('error') and not r['diffs'] for r in rs))} routes same on every trace")
    else:
        for r in results:
            mark = "error" if r.get("error") else r["kind"]
            print(f"{os.path.relpath(r["trace"], os.path.dirname(os.path.dirname(r["trace"])))} {r['request']}: {mark}   ({r['spec']})")
            for d in ([r["error"]] if r.get("error") else r["diffs"] if r["kind"] == "differs" else []):
                print("   ", d)
        lossy = sorted({f"{d.split(' ')[0]}.{d.split(':')[0].rsplit('.', 1)[-1]}" for r in results for d in r.get("fidelity", []) if "." in d.split(":")[0]})
        if lossy:
            print("row mapping folds (Postgres vs load+dump):", ", ".join(lossy))
        kinds = {}
        for r in results:
            k = "error" if r.get("error") else r["kind"]
            kinds[k] = kinds.get(k, 0) + 1
        print(f"{len(ok)} of {len(results)} traces behave the same; " + ", ".join(f"{k} {v}" for k, v in sorted(kinds.items())))
    sys.exit(0 if len(ok) == len(results) else 1)


if __name__ == "__main__":
    main()
